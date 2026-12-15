#include "previews.h"
#include "src/webp/decode.h"

#include <io.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <shobjidl.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

namespace {
struct RawBitmap {
    int width = 0;
    int height = 0;
    std::vector<uint32_t> pixels;
};

// Reads an HBITMAP into premultiplied BGRA. Shell thumbnail providers return
// straight ARGB on some systems and premultiplied on others, so detect which one
// this is instead of assuming.
bool ReadRawBitmap(HBITMAP bitmap, RawBitmap& out) {
    BITMAP info{};
    if (!GetObjectW(bitmap, sizeof(info), &info)) {
        return false;
    }
    const int width = std::abs(info.bmWidth);
    const int height = std::abs(info.bmHeight);
    if (width <= 0 || height <= 0) {
        return false;
    }
    BITMAPINFO dib{};
    dib.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    dib.bmiHeader.biWidth = width;
    dib.bmiHeader.biHeight = -height;
    dib.bmiHeader.biPlanes = 1;
    dib.bmiHeader.biBitCount = 32;
    dib.bmiHeader.biCompression = BI_RGB;
    out.width = width;
    out.height = height;
    out.pixels.assign(static_cast<size_t>(width) * height, 0xFF000000u);
    HDC dc = GetDC(nullptr);
    const int lines =
        GetDIBits(dc, bitmap, 0, static_cast<UINT>(height), out.pixels.data(), &dib,
                  DIB_RGB_COLORS);
    ReleaseDC(nullptr, dc);
    if (lines != height) {
        return false;
    }

    bool anyTransparent = false;
    bool anyVisible = false;
    bool straightAlpha = false;
    for (uint32_t pixel : out.pixels) {
        const uint32_t alpha = pixel >> 24;
        if (alpha == 0) {
            anyTransparent = true;
            continue;
        }
        anyVisible = true;
        if (alpha != 255) {
            anyTransparent = true;
            const uint32_t r = (pixel >> 16) & 0xFF;
            const uint32_t g = (pixel >> 8) & 0xFF;
            const uint32_t b = pixel & 0xFF;
            if (r > alpha || g > alpha || b > alpha) {
                straightAlpha = true;
            }
        }
    }
    if (!anyTransparent || !anyVisible) {
        for (auto& pixel : out.pixels) {
            pixel |= 0xFF000000u;
        }
        return true;
    }
    if (straightAlpha) {
        for (auto& pixel : out.pixels) {
            const uint32_t alpha = pixel >> 24;
            if (alpha == 0) {
                pixel = 0;
                continue;
            }
            if (alpha == 255) {
                continue;
            }
            const uint32_t r = ((pixel >> 16) & 0xFF) * alpha / 255;
            const uint32_t g = ((pixel >> 8) & 0xFF) * alpha / 255;
            const uint32_t b = (pixel & 0xFF) * alpha / 255;
            pixel = (alpha << 24) | (r << 16) | (g << 8) | b;
        }
    }
    return true;
}

uint32_t BlendSample(uint32_t a, uint32_t b, double weight) {
    const double inverse = 1.0 - weight;
    const auto channel = [&](int shift) {
        const double value = ((a >> shift) & 0xFF) * inverse + ((b >> shift) & 0xFF) * weight;
        return static_cast<uint32_t>(std::lround(std::clamp(value, 0.0, 255.0)));
    };
    return (channel(24) << 24) | (channel(16) << 16) | (channel(8) << 8) | channel(0);
}

uint32_t BilinearSample(const RawBitmap& source, double x, double y) {
    x = std::clamp(x, 0.0, static_cast<double>(source.width - 1));
    y = std::clamp(y, 0.0, static_cast<double>(source.height - 1));
    const int x0 = static_cast<int>(std::floor(x));
    const int y0 = static_cast<int>(std::floor(y));
    const int x1 = std::min(x0 + 1, source.width - 1);
    const int y1 = std::min(y0 + 1, source.height - 1);
    const double tx = x - x0;
    const double ty = y - y0;
    const uint32_t top = BlendSample(source.pixels[static_cast<size_t>(y0) * source.width + x0],
                                     source.pixels[static_cast<size_t>(y0) * source.width + x1],
                                     tx);
    const uint32_t bottom =
        BlendSample(source.pixels[static_cast<size_t>(y1) * source.width + x0],
                    source.pixels[static_cast<size_t>(y1) * source.width + x1], tx);
    return BlendSample(top, bottom, ty);
}

SIZE FitPreview(int width, int height, int size) {
    const double scale = static_cast<double>(size) / std::max(width, height);
    return {std::max(1L, std::lround(width * scale)), std::max(1L, std::lround(height * scale))};
}

HBITMAP CreatePreviewBitmap(int width, int height, void** bits) {
    BITMAPINFO dib{};
    dib.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    dib.bmiHeader.biWidth = width;
    dib.bmiHeader.biHeight = -height;
    dib.bmiHeader.biPlanes = 1;
    dib.bmiHeader.biBitCount = 32;
    dib.bmiHeader.biCompression = BI_RGB;
    return CreateDIBSection(nullptr, &dib, DIB_RGB_COLORS, bits, nullptr, 0);
}

// Scales with bilinear filtering when enlarging and area averaging when
// shrinking, so thumbnails are not blocky and do not alias.
HBITMAP ScaleBitmap(const RawBitmap& source, int width, int height) {
    void* bits = nullptr;
    HBITMAP bitmap = CreatePreviewBitmap(width, height, &bits);
    if (!bitmap) return nullptr;
    auto* target = static_cast<uint32_t*>(bits);
    const double scaleX = static_cast<double>(source.width) / width;
    const double scaleY = static_cast<double>(source.height) / height;

    for (int y = 0; y < height; ++y) {
        const double top = y * scaleY;
        const double bottom = (y + 1) * scaleY;
        const int firstY = std::max(0, static_cast<int>(std::floor(top)));
        const int lastY = std::min(source.height, static_cast<int>(std::ceil(bottom)));
        for (int x = 0; x < width; ++x) {
            const double left = x * scaleX;
            const double right = (x + 1) * scaleX;
            const int firstX = std::max(0, static_cast<int>(std::floor(left)));
            const int lastX = std::min(source.width, static_cast<int>(std::ceil(right)));
            uint32_t color = 0;
            if (scaleX < 1.0 || scaleY < 1.0) {
                color = BilinearSample(source, (left + right) * 0.5 - 0.5,
                                       (top + bottom) * 0.5 - 0.5);
            } else {
                double r = 0, g = 0, b = 0, a = 0, total = 0;
                for (int sy = firstY; sy < lastY; ++sy) {
                    const double weightY =
                        std::min(bottom, sy + 1.0) - std::max(top, static_cast<double>(sy));
                    if (weightY <= 0) {
                        continue;
                    }
                    for (int sx = firstX; sx < lastX; ++sx) {
                        const double weightX =
                            std::min(right, sx + 1.0) - std::max(left, static_cast<double>(sx));
                        if (weightX <= 0) {
                            continue;
                        }
                        const double weight = weightX * weightY;
                        const uint32_t pixel =
                            source.pixels[static_cast<size_t>(sy) * source.width + sx];
                        a += (pixel >> 24) * weight;
                        r += ((pixel >> 16) & 0xFF) * weight;
                        g += ((pixel >> 8) & 0xFF) * weight;
                        b += (pixel & 0xFF) * weight;
                        total += weight;
                    }
                }
                if (total > 0) {
                    const auto clampChannel = [](double value) {
                        return static_cast<uint32_t>(std::lround(std::clamp(value, 0.0, 255.0)));
                    };
                    color = (clampChannel(a / total) << 24) | (clampChannel(r / total) << 16) |
                            (clampChannel(g / total) << 8) | clampChannel(b / total);
                }
            }
            target[static_cast<size_t>(y) * width + x] = color;
        }
    }
    return bitmap;
}

// Browser downloads can contain WebP even when their suggested name ends in
// .png or .jpg. Probe the bytes only when the shell couldn't supply an image.
HBITMAP LoadWebP(const std::wstring& path, int size) {
    std::unique_ptr<FILE, decltype(&fclose)> file(_wfopen(path.c_str(), L"rb"), fclose);
    if (!file) return nullptr;
    uint8_t header[12];
    if (fread(header, 1, sizeof(header), file.get()) != sizeof(header) ||
        memcmp(header, "RIFF", 4) || memcmp(header + 8, "WEBP", 4)) return nullptr;

    // Bound both the compressed input and the decoder's full-resolution work.
    const auto length = _filelengthi64(_fileno(file.get()));
    if (length <= 12 || length > 64 * 1024 * 1024) return nullptr;
    std::vector<uint8_t> data(static_cast<size_t>(length));
    memcpy(data.data(), header, sizeof(header));
    const size_t remaining = data.size() - sizeof(header);
    if (fread(data.data() + sizeof(header), 1, remaining, file.get()) != remaining) return nullptr;
    file.reset();

    WebPDecoderConfig config{};
    if (!WebPInitDecoderConfig(&config) ||
        WebPGetFeatures(data.data(), data.size(), &config.input) != VP8_STATUS_OK ||
        config.input.has_animation || config.input.width * config.input.height > 64 * 1024 * 1024)
        return nullptr;

    const SIZE fit = FitPreview(config.input.width, config.input.height, size);
    void* bits = nullptr;
    HBITMAP bitmap = CreatePreviewBitmap(fit.cx, fit.cy, &bits);
    if (!bitmap) return nullptr;
    config.options.use_scaling = 1;
    config.options.scaled_width = fit.cx;
    config.options.scaled_height = fit.cy;
    config.output.colorspace = MODE_bgrA; // Premultiplied BGRA for AlphaBlend.
    config.output.is_external_memory = 1;
    config.output.u.RGBA.rgba = static_cast<uint8_t*>(bits);
    config.output.u.RGBA.stride = fit.cx * 4;
    config.output.u.RGBA.size = static_cast<size_t>(fit.cx) * fit.cy * 4;
    const auto status = WebPDecode(data.data(), data.size(), &config);
    WebPFreeDecBuffer(&config.output);
    if (status == VP8_STATUS_OK) return bitmap;
    DeleteObject(bitmap);
    return nullptr;
}

HBITMAP LoadThumbnail(const std::wstring& path, int size) {
    HBITMAP source = nullptr;
    IShellItemImageFactory* factory = nullptr;
    if (SUCCEEDED(SHCreateItemFromParsingName(path.c_str(), nullptr,
                                              IID_PPV_ARGS(&factory))) &&
        factory) {
        // Ask for more than the display box so the shell supplies enough detail;
        // the result is resampled down below.
        const int requested = std::min(512, std::max(48, size * 2));
        SIZE box{requested, requested};
        factory->GetImage(box, SIIGBF_THUMBNAILONLY | SIIGBF_BIGGERSIZEOK, &source);
        factory->Release();
    }
    RawBitmap raw;
    const bool loaded = source && ReadRawBitmap(source, raw);
    if (source) DeleteObject(source);
    if (!loaded) return LoadWebP(path, size);
    const SIZE fit = FitPreview(raw.width, raw.height, size);
    return ScaleBitmap(raw, fit.cx, fit.cy);
}

}  // namespace

struct PreviewCache::State {
    struct Job { int index; std::wstring path; int size; unsigned long long generation; };
    struct Result { int index; HBITMAP bitmap; };
    std::mutex mutex;
    std::condition_variable wake;
    std::deque<Job> jobs;
    std::vector<Result> results;
    Loader loader;
    unsigned long long generation = 0;
    unsigned long long activeGeneration = 0;
    int active = -1;
    bool started = false;
    bool stop = false;
    ~State() { for (auto& result : results) DeleteObject(result.bitmap); }
};

PreviewCache::PreviewCache(Loader loader) : state_(std::make_shared<State>()) {
    state_->loader = loader ? loader : LoadThumbnail;
}

PreviewCache::~PreviewCache() {
    reset();
    std::lock_guard lock(state_->mutex);
    state_->stop = true;
    state_->wake.notify_one();
    // A shell extension can hang. Shared state outlives the UI until it returns.
}

bool PreviewCache::supports(const std::wstring& path) {
    const wchar_t* extension = PathFindExtensionW(path.c_str());
    for (const wchar_t* media : {L".png", L".jpg", L".jpeg", L".jfif", L".bmp",
                                 L".gif", L".webp", L".tif", L".tiff", L".ico",
                                 L".avif", L".heic", L".heif",
                                 L".mp4", L".m4v", L".mov", L".mkv", L".avi",
                                 L".wmv", L".webm", L".mpg", L".mpeg", L".m2v",
                                 L".m2ts", L".3gp", L".3g2", L".flv", L".vob",
                                 L".ogv"}) {
        if (_wcsicmp(extension, media) == 0) return true;
    }
    return false;
}

void PreviewCache::reset() {
    for (auto& item : cache_) DeleteObject(item.second.bitmap);
    cache_.clear();
    std::lock_guard lock(state_->mutex);
    ++state_->generation;
    state_->jobs.clear();
    for (auto& result : state_->results) DeleteObject(result.bitmap);
    state_->results.clear();
}

void PreviewCache::beginFrame() {
    collect();
    std::lock_guard lock(state_->mutex);
    state_->jobs.clear(); // Replace offscreen requests with this frame's visible images.
}

HBITMAP PreviewCache::get(int index, const std::wstring& path, int size) {
    auto found = cache_.find(index);
    if (found != cache_.end()) {
        found->second.used = ++tick_;
        return found->second.bitmap;
    }
    std::lock_guard lock(state_->mutex);
    if (state_->active == index && state_->activeGeneration == state_->generation) return nullptr;
    for (const auto& result : state_->results) if (result.index == index) return nullptr;
    for (const auto& job : state_->jobs) if (job.index == index) return nullptr;
    if (!state_->started) {
        std::thread([state = state_] {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            std::unique_lock lock(state->mutex);
            for (;;) {
                state->wake.wait(lock, [&] { return state->stop || !state->jobs.empty(); });
                if (state->stop) break;
                auto job = std::move(state->jobs.front());
                state->jobs.pop_front();
                state->active = job.index;
                state->activeGeneration = job.generation;
                lock.unlock();
                HBITMAP bitmap = SUCCEEDED(com) ? state->loader(job.path, job.size) : nullptr;
                lock.lock();
                state->active = -1;
                if (!state->stop && job.generation == state->generation)
                    state->results.push_back({job.index, bitmap});
                else
                    DeleteObject(bitmap);
            }
            lock.unlock();
            if (SUCCEEDED(com)) CoUninitialize();
        }).detach();
        state_->started = true;
    }
    state_->jobs.push_back({index, path, size, state_->generation});
    state_->wake.notify_one();
    return nullptr;
}

bool PreviewCache::collect() {
    std::vector<State::Result> results;
    {
        std::lock_guard lock(state_->mutex);
        results.swap(state_->results);
    }
    for (const auto& result : results) {
        if (cache_.size() >= 512) {
            auto oldest = std::min_element(cache_.begin(), cache_.end(),
                [](const auto& a, const auto& b) { return a.second.used < b.second.used; });
            DeleteObject(oldest->second.bitmap);
            cache_.erase(oldest);
        }
        cache_.emplace(result.index, Cached{result.bitmap, ++tick_});
    }
    return !results.empty();
}

bool PreviewCache::pending() const {
    std::lock_guard lock(state_->mutex);
    return !state_->jobs.empty() || !state_->results.empty() ||
           (state_->active >= 0 && state_->activeGeneration == state_->generation);
}

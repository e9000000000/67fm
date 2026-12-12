#include "drives.h"

#include <algorithm>
#include <cmath>
#include <iterator>
#include <mutex>

#include "util.h"

namespace {

class QuietDriveErrors {
public:
    QuietDriveErrors() : changed_(SetThreadErrorMode(GetThreadErrorMode() | SEM_FAILCRITICALERRORS,
                                                     &previous_)) {}
    ~QuietDriveErrors() { if (changed_) SetThreadErrorMode(previous_, nullptr); }
private:
    DWORD previous_ = 0;
    BOOL changed_;
};

std::wstring DriveBytes(unsigned long long bytes) {
    constexpr const wchar_t* units[] = {L"B", L"KB", L"MB", L"GB", L"TB", L"PB", L"EB"};
    double value = static_cast<double>(bytes);
    size_t unit = 0;
    while (value >= 1024 && unit + 1 < std::size(units)) {
        value /= 1024;
        ++unit;
    }
    const int decimals = !unit || value >= 100 ? 0 : value >= 10 ? 1 : 2;
    wchar_t text[32]{};
    swprintf_s(text, L"%.*f %s", decimals, value, units[unit]);
    return text;
}

const wchar_t* DriveKind(UINT type) {
    switch (type) {
    case DRIVE_FIXED: return L"Local Disk";
    case DRIVE_REMOVABLE: return L"Removable Disk";
    case DRIVE_REMOTE: return L"Network Drive";
    case DRIVE_CDROM: return L"CD/DVD Drive";
    case DRIVE_RAMDISK: return L"RAM Disk";
    default: return L"Drive";
    }
}

void ReadVolume(FileEntry& entry) {
    QuietDriveErrors quiet;
    const wchar_t* root = entry.path.c_str();
    const UINT type = GetDriveTypeW(root);
    wchar_t label[MAX_PATH + 1]{};
    ULARGE_INTEGER available{}, total{};
    const wchar_t* fallback = L"Space unavailable";
    // A mapped drive may be disconnected. Never wake a network share to draw a tile.
    if (type == DRIVE_FIXED || type == DRIVE_REMOVABLE || type == DRIVE_CDROM ||
        type == DRIVE_RAMDISK) {
        if (!GetVolumeInformationW(root, label, static_cast<DWORD>(std::size(label)),
                                   nullptr, nullptr, nullptr, nullptr, 0)) {
            label[0] = L'\0';
        }
        if (!GetDiskFreeSpaceExW(root, &available, &total, nullptr)) {
            if (GetLastError() == ERROR_NOT_READY) fallback = L"Not ready";
            total.QuadPart = 0;
        }
    }
    entry.name = label[0] ? label : DriveKind(type);
    entry.name += L" (" + entry.path.substr(0, 2) + L")";
    entry.drive = std::make_shared<DriveSpace>(available.QuadPart, total.QuadPart, fallback);
}

}  // namespace

bool CheckDriveRoot(const std::wstring& root, std::wstring& error) {
    QuietDriveErrors quiet;
    if (GetFileAttributesW(root.c_str()) != INVALID_FILE_ATTRIBUTES) return true;
    const DWORD code = GetLastError();
    error = GetErrorText(L"Cannot open " + root, code);
    return false;
}

DriveSpace::DriveSpace(unsigned long long freeBytes, unsigned long long totalBytes,
                       const wchar_t* fallback)
    : available(std::min(freeBytes, totalBytes)), total(totalBytes),
      text(total ? DriveBytes(available) + L" free of " + DriveBytes(total) : fallback) {}

int DriveSpace::usedWidth(int width) const {
    if (!total || width <= 0) return 0;
    return static_cast<int>(std::lround(static_cast<double>(total - available) /
                                        static_cast<double>(total) * width));
}

struct DriveList::Scan {
    std::mutex mutex;
    std::vector<FileEntry> ready;
    size_t remaining = 0;

    struct Job {
        std::weak_ptr<Scan> scan;
        FileEntry entry;
    };

    static void CALLBACK probe(PTP_CALLBACK_INSTANCE, void* context) {
        std::unique_ptr<Job> job(static_cast<Job*>(context));
        if (job->scan.expired()) return;
        ReadVolume(job->entry);
        if (auto scan = job->scan.lock()) {
            std::lock_guard lock(scan->mutex);
            scan->ready.push_back(std::move(job->entry));
        }
    }
};

void DriveList::start(std::vector<FileEntry>& entries, std::wstring& error) {
    cancel();
    entries.clear();
    error.clear();
    const DWORD mask = GetLogicalDrives();
    if (!mask) {
        error = GetErrorText(L"Cannot list drives in This PC", GetLastError());
        return;
    }
    scan_ = std::make_shared<Scan>();
    for (int i = 0; i < 26; ++i) {
        if (!(mask & (1u << i))) continue;
        FileEntry entry;
        entry.path = L"A:\\";
        entry.path[0] = static_cast<wchar_t>(L'A' + i);
        entry.directory = true;
        entry.name = L"Drive (" + entry.path.substr(0, 2) + L")";
        auto job = std::make_unique<Scan::Job>(Scan::Job{scan_, entry});
        if (TrySubmitThreadpoolCallback(Scan::probe, job.get(), nullptr)) {
            job.release();
            ++scan_->remaining;
            entry.drive = std::make_shared<DriveSpace>(0, 0, L"Checking space\u2026");
        } else {
            entry.drive = std::make_shared<DriveSpace>(0, 0);
        }
        entries.push_back(std::move(entry));
    }
    if (!scan_->remaining) cancel();
}

bool DriveList::collect(std::vector<FileEntry>& entries) {
    if (!scan_) return false;
    std::vector<FileEntry> ready;
    {
        std::lock_guard lock(scan_->mutex);
        ready.swap(scan_->ready);
    }
    for (auto& result : ready) {
        auto target = std::find_if(entries.begin(), entries.end(), [&](const FileEntry& entry) {
            return entry.path == result.path;
        });
        if (target != entries.end()) *target = std::move(result);
    }
    scan_->remaining -= ready.size();
    if (!scan_->remaining) cancel();
    return !ready.empty();
}

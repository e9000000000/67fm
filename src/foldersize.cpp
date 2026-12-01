#include "foldersize.h"
#include "util.h"

namespace {
// One metadata enumeration per directory; no per-file opens or attribute queries.
bool ReadFolderSize(const std::wstring& path, const std::atomic<bool>& cancel,
                    unsigned long long& size, bool& partial,
                    std::vector<std::wstring>& children) {
    if (cancel.load(std::memory_order_relaxed)) return false;
    WIN32_FIND_DATAW data{};
    HANDLE find = FindFirstFileExW(JoinPath(path, L"*").c_str(), FindExInfoBasic,
        &data, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (find == INVALID_HANDLE_VALUE) {
        if (GetLastError() != ERROR_FILE_NOT_FOUND) partial = true;
        return !cancel.load(std::memory_order_relaxed);
    }
    do {
        if (cancel.load(std::memory_order_relaxed)) {
            FindClose(find);
            return false;
        }
        if (wcscmp(data.cFileName, L".") == 0 || wcscmp(data.cFileName, L"..") == 0) continue;
        if (data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
            partial = true;
        } else if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            children.push_back(JoinPath(path, data.cFileName));
        } else {
            size += (static_cast<unsigned long long>(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
        }
    } while (FindNextFileW(find, &data));
    if (GetLastError() != ERROR_NO_MORE_FILES) partial = true;
    FindClose(find);
    return !cancel.load(std::memory_order_relaxed);
}
}  // namespace

bool CalculateFolderSize(const std::wstring& path, const std::atomic<bool>& cancel,
                         unsigned long long& size, bool& partial) {
    size = 0;
    partial = false;
    if (cancel.load()) return false;
    const DWORD attributes = GetFileAttributesW(path.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
        partial = true;
        return true;
    }
    std::vector<std::wstring> stack{path};
    while (!stack.empty()) {
        std::wstring current = std::move(stack.back());
        stack.pop_back();
        if (!ReadFolderSize(current, cancel, size, partial, stack)) return false;
    }
    return !cancel.load();
}

FolderSizes::~FolderSizes() {
    {
        std::lock_guard lock(mutex_);
        stop_ = true;
        if (scan_) scan_->cancel.store(true);
    }
    wake_.notify_all();
    for (auto& worker : workers_) worker.join();
}

void FolderSizes::cancel() {
    std::lock_guard lock(mutex_);
    if (scan_) scan_->cancel.store(true);
    pending_.clear();
    results_.clear();
    error_.clear();
    unfinished_ = 0;
}

void FolderSizes::start(const std::vector<FileEntry>& entries, const std::wstring& ntfsRoot, HWND owner) {
    cancel();
    std::lock_guard lock(mutex_);
    scan_ = std::make_shared<Scan>();
    scan_->totals.resize(entries.size());
    scan_->remaining.resize(entries.size());
    for (size_t i = 0; i < entries.size(); ++i) {
        const auto& entry = entries[i];
        if (entry.directory && !entry.folderSizeKnown &&
            !(entry.attributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
            pending_.push_back({i, entry.path});
            scan_->totals[i].index = i;
            scan_->remaining[i] = 1;
            ++unfinished_;
        }
    }
    if (pending_.empty()) return;
    if (!ntfsRoot.empty()) {
        pending_.clear();
        pending_.push_back({SIZE_MAX, ntfsRoot});
        unfinished_ = 1;
        scan_->entries = entries;
        scan_->owner = owner;
    }
    if (workers_.empty()) {
        for (int i = 0; i < 2; ++i) workers_.emplace_back(&FolderSizes::run, this);
    }
    wake_.notify_all();
}

std::vector<FolderSizeResult> FolderSizes::take(bool& busy) {
    std::lock_guard lock(mutex_);
    busy = unfinished_ != 0;
    std::vector<FolderSizeResult> results;
    results.swap(results_);
    return results;
}

std::wstring FolderSizes::takeError() {
    std::lock_guard lock(mutex_);
    std::wstring error;
    error.swap(error_);
    return error;
}

void FolderSizes::run() {
    // Keep the UI ahead of us without starving metadata I/O during other disk activity.
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    std::unique_lock lock(mutex_);
    for (;;) {
        wake_.wait(lock, [this] { return stop_ || !pending_.empty(); });
        if (stop_) return;
        Job job = std::move(pending_.front());
        pending_.pop_front();
        auto scan = scan_;
        lock.unlock();
        if (job.index == SIZE_MAX) {
            std::vector<NtfsFolderSize> sizes;
            std::wstring error;
            bool ok = false;
            {
                std::lock_guard ntfsLock(ntfsMutex_);
                if (!scan->cancel.load()) ok = ntfs_.scan(job.path, scan->owner, scan->cancel, sizes, error);
            }
            lock.lock();
            if (scan->cancel.load()) continue;
            if (ok) {
                for (size_t i = 0; i < scan->entries.size(); ++i) {
                    const auto& entry = scan->entries[i];
                    if (!entry.directory || (entry.attributes & FILE_ATTRIBUTE_REPARSE_POINT)) continue;
                    FolderSizeResult result{i, 0, true};
                    for (const auto& size : sizes) {
                        if (entry.name == size.name) {
                            result.size = size.bytes;
                            result.partial = size.partial;
                            break;
                        }
                    }
                    results_.push_back(result);
                }
            } else error_ = error.empty() ? L"NTFS scan failed: " + job.path : error;
            unfinished_ = 0;
            continue;
        }
        unsigned long long bytes = 0;
        bool partial = false;
        std::vector<std::wstring> children;
        const bool complete = ReadFolderSize(job.path, scan->cancel, bytes, partial, children);
        lock.lock();
        if (!complete || scan->cancel.load()) continue;
        auto& total = scan->totals[job.index];
        total.size += bytes;
        total.partial = total.partial || partial;
        scan->remaining[job.index] += children.size();
        for (auto& child : children) pending_.push_back({job.index, std::move(child)});
        if (--scan->remaining[job.index] == 0) {
            results_.push_back(total);
            --unfinished_;
        }
        if (!children.empty()) wake_.notify_all();
    }
}

#pragma once
#include "fs.h"
#include "ntfshelper.h"
#include <condition_variable>
#include <mutex>
#include <memory>
#include <thread>
#include <deque>

struct FolderSizeResult {
    size_t index = 0;
    unsigned long long size = 0;
    bool partial = false;
};

// Reads directory metadata only; excludes reparse points and includes hidden files.
bool CalculateFolderSize(const std::wstring& path, const std::atomic<bool>& cancel,
                         unsigned long long& size, bool& partial);

class FolderSizes {
public:
    ~FolderSizes();
    void start(const std::vector<FileEntry>& entries, const std::wstring& ntfsRoot = {}, HWND owner = nullptr);
    std::wstring takeError();
    void cancel();
    std::vector<FolderSizeResult> take(bool& busy);
private:
    void run();
    struct Scan {
        std::atomic<bool> cancel{false};
        std::vector<FolderSizeResult> totals;
        std::vector<size_t> remaining;
        std::vector<FileEntry> entries;
        HWND owner = nullptr;
    };
    struct Job {
        size_t index;
        std::wstring path;
    };
    std::mutex mutex_;
    std::condition_variable wake_;
    std::vector<std::thread> workers_;
    std::shared_ptr<Scan> scan_;
    std::deque<Job> pending_;
    std::vector<FolderSizeResult> results_;
    size_t unfinished_ = 0;
    bool stop_ = false;
    std::wstring error_;
    std::mutex ntfsMutex_;
    NtfsClient ntfs_;
};

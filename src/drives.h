#pragma once

#include "fs.h"

struct DriveSpace {
    unsigned long long available = 0;
    unsigned long long total = 0; // Zero means no capacity reading.
    std::wstring text;

    DriveSpace(unsigned long long freeBytes, unsigned long long totalBytes,
               const wchar_t* fallback = L"Space unavailable");
    int usedWidth(int width) const;
    bool low() const { return total && available <= total / 10; }
};

// On activation, keep the picker open if a drive is empty, locked or gone.
bool CheckDriveRoot(const std::wstring& root, std::wstring& error);

// Enumerate letters immediately, then fetch volume details off the UI thread.
class DriveList {
public:
    void start(std::vector<FileEntry>& entries, std::wstring& error);
    void cancel() { scan_.reset(); }
    bool collect(std::vector<FileEntry>& entries);
    bool pending() const { return scan_ != nullptr; }

private:
    struct Scan;
    std::shared_ptr<Scan> scan_;
};

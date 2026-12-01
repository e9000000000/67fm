#pragma once
#include "ntfssize.h"

// Owned by the folder-size worker; never runs the file-manager UI elevated.
class NtfsClient {
public:
    ~NtfsClient();
    bool scan(const std::wstring& folder, HWND owner, const std::atomic<bool>& cancel,
              std::vector<NtfsFolderSize>& out, std::wstring& error);
private:
    bool connect(HWND owner, std::wstring& error);
    void close();
    HANDLE pipe_ = INVALID_HANDLE_VALUE;
    HANDLE process_ = nullptr;
};

int RunNtfsHelper(const std::wstring& pipeName, DWORD parentPid);

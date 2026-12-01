#pragma once

#include <windows.h>

#include <string>
#include <map>
#include <vector>

struct TabSession {
    std::wstring path;
    int scrollRow = 0;
    int sortColumn = 0;
    bool sortAscending = true;
};

struct SessionState {
    std::vector<TabSession> tabs;
    std::map<std::wstring, int> folderScrollRows;
    int active = -1;
    RECT window{};
    bool hasWindow = false;
    bool maximized = false;
};

std::wstring FolderScrollKey(std::wstring path);

bool LoadSession(SessionState& session);
bool SaveSession(const SessionState& session);
bool LoadSessionFile(const std::wstring& path, SessionState& session);
bool SaveSessionFile(const std::wstring& path, const SessionState& session);

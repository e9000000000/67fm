#pragma once
#include "fs.h"

bool ListRecycleBin(std::vector<FileEntry>& entries, std::wstring& error);
bool RestoreRecycleItems(HWND owner, const std::vector<FileEntry>& entries, std::wstring& error);
bool DeleteRecycleItems(HWND owner, const std::vector<FileEntry>& entries, std::wstring& error);

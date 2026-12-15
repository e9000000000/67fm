#pragma once

#include <windows.h>
#include <string>
#include <vector>

enum class ShellMenuResult { Unavailable, Cancelled, Invoked, Delete };

// An empty selection requests the folder background menu.
ShellMenuResult ShowShellMenu(HWND owner, POINT point, const std::wstring& folder,
                              const std::vector<std::wstring>& paths, std::wstring& error);

#pragma once

#include "menubar.h"

struct IContextMenu;

struct ProgramMenu {
    std::vector<MenuItem> items;
    // Keeps the original selection, shell handlers and menu bitmaps alive.
    std::function<HRESULT(UINT)> invoke;
};

// An empty selection requests the folder background actions.
ProgramMenu GetProgramMenu(HWND owner, POINT point, const std::wstring& folder,
                           const std::vector<std::wstring>& paths, std::wstring& error);
ProgramMenu ReadProgramMenu(HWND owner, POINT point, const std::wstring& directory,
                            IContextMenu* menu, HRESULT& status);

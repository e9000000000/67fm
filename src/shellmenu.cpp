#define STRICT_TYPED_ITEMIDS
#include "shellmenu.h"
#include "util.h"

#include <commctrl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <wrl/client.h>
#include <memory>

namespace {
using Microsoft::WRL::ComPtr;
using Pidl = std::unique_ptr<ITEMIDLIST_ABSOLUTE, decltype(&CoTaskMemFree)>;
constexpr UINT kFirst = 1;
constexpr UINT kLast = 0x7fff;

HRESULT GetMenuForPaths(HWND owner, const std::wstring& folder,
                        const std::vector<std::wstring>& paths, IContextMenu** menu) {
    if (paths.empty()) {
        ComPtr<IShellItem> item;
        HRESULT hr = SHCreateItemFromParsingName(folder.c_str(), nullptr, IID_PPV_ARGS(&item));
        if (FAILED(hr)) return hr;
        ComPtr<IShellFolder> background;
        hr = item->BindToHandler(nullptr, BHID_SFObject, IID_PPV_ARGS(&background));
        if (FAILED(hr)) return hr;
        return background->CreateViewObject(owner, IID_PPV_ARGS(menu));
    }

    // Let the shell decide whether it can supply a menu for the entire selection.
    std::vector<Pidl> items;
    std::vector<PCIDLIST_ABSOLUTE> ids;
    for (const auto& path : paths) {
        PIDLIST_ABSOLUTE raw = nullptr;
        HRESULT hr = SHParseDisplayName(path.c_str(), nullptr, &raw, 0, nullptr);
        items.emplace_back(raw, CoTaskMemFree);
        if (FAILED(hr)) return hr;
        ids.push_back(raw);
    }
    ComPtr<IShellItemArray> array;
    HRESULT hr = SHCreateShellItemArrayFromIDLists(static_cast<UINT>(ids.size()), ids.data(), &array);
    if (FAILED(hr)) return hr;
    return array->BindToHandler(nullptr, BHID_SFUIObject, IID_PPV_ARGS(menu));
}

HBITMAP SevenZipIcon(int size) {
    for (HKEY key : {HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE}) {
        wchar_t folder[MAX_PATH]{};
        DWORD bytes = sizeof(folder);
        if (RegGetValueW(key, L"Software\\7-Zip", L"Path", RRF_RT_REG_SZ, nullptr,
                         folder, &bytes) != ERROR_SUCCESS || !folder[0]) continue;
        if (folder[1] != L':' || folder[2] != L'\\' ||
            GetDriveTypeW(std::wstring(folder, 3).c_str()) != DRIVE_FIXED) continue;
        const auto exe = JoinPath(folder, L"7zFM.exe");
        ComPtr<IShellItemImageFactory> factory;
        if (FAILED(SHCreateItemFromParsingName(exe.c_str(), nullptr, IID_PPV_ARGS(&factory)))) continue;
        HBITMAP image = nullptr;
        if (SUCCEEDED(factory->GetImage({size, size}, SIIGBF_ICONONLY, &image))) return image;
    }
    return nullptr;
}

// Some 7-Zip installs register commands but omit the menu bitmaps. Match the
// canonical verbs, independent of the user's language or submenu settings.
using MenuIcon = std::unique_ptr<HBITMAP__, decltype(&DeleteObject)>;

void AddMissingIcons(HMENU popup, IContextMenu* menu, int size, MenuIcon& icon) {
    const int count = GetMenuItemCount(popup);
    for (int i = 0; i < count; ++i) {
        MENUITEMINFOW item{sizeof(item)};
        item.fMask = MIIM_ID | MIIM_BITMAP | MIIM_CHECKMARKS | MIIM_FTYPE | MIIM_SUBMENU;
        if (!GetMenuItemInfoW(popup, i, TRUE, &item) || item.wID < kFirst || item.wID > kLast ||
            (item.fType & (MFT_SEPARATOR | MFT_OWNERDRAW))) continue;
        wchar_t verb[128]{};
        if (FAILED(menu->GetCommandString(item.wID - kFirst, GCS_VERBW, nullptr,
                reinterpret_cast<char*>(verb), ARRAYSIZE(verb))) || _wcsnicmp(verb, L"SevenZip", 8)) continue;
        if (!item.hbmpItem && !item.hbmpChecked && !item.hbmpUnchecked) {
            if (!icon) icon.reset(SevenZipIcon(size));
            if (!icon) return;
            item.fMask = MIIM_BITMAP;
            item.hbmpItem = icon.get();
            SetMenuItemInfoW(popup, i, TRUE, &item);
        }
        if (item.hSubMenu) AddMissingIcons(item.hSubMenu, menu, size, icon);
    }
}

// Let Windows keep extension bitmaps, and forward owner-draw and lazy submenu
// requests to the same context menu object for the lifetime of the popup.
struct MenuEvents {
    ComPtr<IContextMenu3> menu3;
    ComPtr<IContextMenu2> menu2;

    static LRESULT CALLBACK Proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp,
                                 UINT_PTR id, DWORD_PTR data) {
        auto& events = *reinterpret_cast<MenuEvents*>(data);
        if (msg == WM_NCDESTROY) {
            RemoveWindowSubclass(hwnd, Proc, id);
        } else if (msg == WM_INITMENUPOPUP || msg == WM_UNINITMENUPOPUP || msg == WM_MENUCHAR ||
                   ((msg == WM_DRAWITEM || msg == WM_MEASUREITEM) && wp == 0)) {
            LRESULT result = 0;
            if (events.menu3) {
                if (events.menu3->HandleMenuMsg2(msg, wp, lp, &result) == S_OK) return result;
            } else if (events.menu2 && msg != WM_MENUCHAR &&
                       events.menu2->HandleMenuMsg(msg, wp, lp) == S_OK) {
                return msg == WM_DRAWITEM || msg == WM_MEASUREITEM;
            }
        }
        return DefSubclassProc(hwnd, msg, wp, lp);
    }
};

HRESULT Invoke(HWND owner, POINT point, const std::wstring& directory,
               IContextMenu* menu, UINT offset) {
    CMINVOKECOMMANDINFOEX info{sizeof(info)};
    info.fMask = CMIC_MASK_UNICODE | CMIC_MASK_PTINVOKE;
    info.hwnd = owner;
    info.lpVerb = MAKEINTRESOURCEA(offset);
    info.lpVerbW = MAKEINTRESOURCEW(offset);
    info.lpDirectoryW = directory.c_str();
    info.nShow = SW_SHOWNORMAL;
    info.ptInvoke = point;
    return menu->InvokeCommand(reinterpret_cast<CMINVOKECOMMANDINFO*>(&info));
}
}  // namespace

ShellMenuResult ShowShellMenu(HWND owner, POINT point, const std::wstring& folder,
                              const std::vector<std::wstring>& paths, std::wstring& error) {
    error.clear();
    const auto& target = paths.empty() ? folder : paths.front();
    auto failure = [&](HRESULT hr, ShellMenuResult result) {
        if (hr == HRESULT_FROM_WIN32(ERROR_CANCELLED)) return ShellMenuResult::Cancelled;
        error = GetErrorText(L"Windows menu for " + target,
                             HRESULT_FACILITY(hr) == FACILITY_WIN32 ? HRESULT_CODE(hr) : static_cast<DWORD>(hr));
        return result;
    };
    ComPtr<IContextMenu> menu;
    HRESULT hr = GetMenuForPaths(owner, folder, paths, &menu);
    if (FAILED(hr)) return failure(hr, ShellMenuResult::Unavailable);
    MenuIcon icon(nullptr, DeleteObject);
    std::unique_ptr<HMENU__, decltype(&DestroyMenu)> popup(CreatePopupMenu(), DestroyMenu);
    if (!popup) return failure(HRESULT_FROM_WIN32(GetLastError()), ShellMenuResult::Unavailable);
    hr = menu->QueryContextMenu(popup.get(), 0, kFirst, kLast, CMF_EXTENDEDVERBS);
    if (FAILED(hr) || GetMenuItemCount(popup.get()) <= 0)
        return failure(FAILED(hr) ? hr : E_FAIL, ShellMenuResult::Unavailable);
    const int size = GetSystemMetricsForDpi(SM_CXSMICON, DpiOfWindow(owner));
    AddMissingIcons(popup.get(), menu.Get(), size, icon);

    MenuEvents events;
    if (FAILED(menu.As(&events.menu3))) menu.As(&events.menu2);
    const UINT_PTR id = reinterpret_cast<UINT_PTR>(&events);
    if (!SetWindowSubclass(owner, MenuEvents::Proc, id, id))
        return failure(E_FAIL, ShellMenuResult::Unavailable);
    const UINT command = TrackPopupMenuEx(popup.get(), TPM_RETURNCMD | TPM_RIGHTBUTTON,
                                          point.x, point.y, owner, nullptr);
    RemoveWindowSubclass(owner, MenuEvents::Proc, id);
    if (command < kFirst || command > kLast || !IsWindow(owner)) return ShellMenuResult::Cancelled;

    const UINT offset = command - kFirst;
    // Shift is the gesture for opening this menu. Never turn Delete into Shift+Delete.
    wchar_t verb[128]{};
    if (!paths.empty() && SUCCEEDED(menu->GetCommandString(offset, GCS_VERBW, nullptr,
            reinterpret_cast<char*>(verb), ARRAYSIZE(verb))) && !_wcsicmp(verb, L"delete"))
        return ShellMenuResult::Delete;

    hr = Invoke(owner, point, paths.empty() ? folder : DirectoryOf(target), menu.Get(), offset);
    if (FAILED(hr)) return failure(hr, ShellMenuResult::Cancelled);
    return ShellMenuResult::Invoked;
}

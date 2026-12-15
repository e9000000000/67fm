#define STRICT_TYPED_ITEMIDS
#include "shellmenu.h"
#include "util.h"

#include <algorithm>
#include <shellapi.h>
#include <shlobj.h>
#include <wrl/client.h>
#include <memory>
#include <string_view>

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

// Windows mixes standard file operations and extension actions in one menu.
// Use canonical verbs (never translated captions) to reject system commands.
// An app bitmap is positive evidence even for extensions without a verb.
// 7-Zip, in particular, can disable its bitmaps independently of its commands.
bool IsAppAction(const std::wstring& verb, HBITMAP icon) {
    if (verb.starts_with(L"sevenzip")) return true;
    if (!icon || verb.starts_with(L"windows.") || verb.starts_with(L"opennew") ||
        verb.starts_with(L"pinto") || verb.starts_with(L"unpin") ||
        verb.ends_with(L"-bde-elev")) return false;
    constexpr std::wstring_view standard[] = {
        L"open", L"openas", L"openwith", L"explore", L"edit", L"print", L"printto",
        L"cut", L"copy", L"paste", L"pastelink", L"link", L"delete", L"rename",
        L"copyaspath", L"properties", L"sendto", L"new", L"previousversions",
        L"runas", L"runasuser", L"troubleshoot", L"share", L"extract", L"compress",
        L"format", L"eject", L"mount", L"burn", L"restore", L"refresh", L"image_search",
        L"setdesktopwallpaper", L"rotate90", L"rotate270", L"play", L"find"
    };
    return std::find(std::begin(standard), std::end(standard), verb) == std::end(standard);
}

std::wstring MenuLabel(std::wstring_view text) {
    std::wstring label;
    for (size_t i = 0; i < text.size() && text[i] != L'\t'; ++i) {
        if (text[i] == L'&') {
            if (i + 1 == text.size() || text[i + 1] != L'&') continue;
            ++i;
        }
        label += text[i];
    }
    return Trim(label);
}

HBITMAP MenuBitmap(HBITMAP bitmap) {
    // A shell menu can use HBMMENU_CALLBACK and other pseudo-handles.
    BITMAP bm{};
    return bitmap && GetObjectW(bitmap, sizeof(bm), &bm) && bm.bmWidth > 0 && bm.bmHeight > 0
               ? bitmap : nullptr;
}

struct ShellActions {
    ComPtr<IContextMenu> menu;
    ComPtr<IContextMenu2> dynamic;
    std::unique_ptr<HBITMAP__, decltype(&DeleteObject)> sevenZip{nullptr, DeleteObject};
    std::unique_ptr<HMENU__, decltype(&DestroyMenu)> root{CreatePopupMenu(), DestroyMenu};
    std::vector<HMENU> initialized;

    ~ShellActions() {
        for (auto it = initialized.rbegin(); it != initialized.rend(); ++it) {
            dynamic->HandleMenuMsg(WM_UNINITMENUPOPUP, reinterpret_cast<WPARAM>(*it), 0);
        }
    }

    std::vector<MenuItem> read(HMENU popup, int size, int depth = 0, HBITMAP parentIcon = nullptr) {
        std::vector<MenuItem> items;
        if (depth > 8) return items;
        const int count = GetMenuItemCount(popup);
        bool separator = false;
        for (int i = 0; i < count; ++i) {
            wchar_t caption[1024]{};
            MENUITEMINFOW info{sizeof(info)};
            info.fMask = MIIM_ID | MIIM_BITMAP | MIIM_CHECKMARKS | MIIM_FTYPE | MIIM_SUBMENU |
                         MIIM_STRING | MIIM_STATE;
            info.dwTypeData = caption;
            info.cch = ARRAYSIZE(caption);
            if (!GetMenuItemInfoW(popup, i, TRUE, &info)) continue;
            if (info.fType & MFT_SEPARATOR) {
                separator = depth > 0 && !items.empty();
                continue;
            }
            const bool validId = info.wID >= kFirst && info.wID <= kLast;
            if (!validId && !info.hSubMenu) continue;
            MenuItem item;
            item.id = info.wID;
            item.label = MenuLabel(caption);
            if (item.label.empty()) continue;
            item.enabled = !(info.fState & MFS_DISABLED);
            item.checked = (info.fState & MFS_CHECKED) != 0;
            item.icon = MenuBitmap(info.hbmpItem);
            if (!item.icon) item.icon = MenuBitmap(item.checked ? info.hbmpChecked : info.hbmpUnchecked);
            if (depth == 0) {
                wchar_t name[256]{};
                if (validId && FAILED(menu->GetCommandString(info.wID - kFirst, GCS_VERBW, nullptr,
                        reinterpret_cast<char*>(name), ARRAYSIZE(name)))) name[0] = 0;
                const auto verb = ToLower(name);
                if (!IsAppAction(verb, item.icon)) continue;
                if (verb.starts_with(L"sevenzip") && !item.icon) {
                    if (!sevenZip) sevenZip.reset(SevenZipIcon(size));
                    item.icon = sevenZip.get();
                }
                // Classic and packaged registrations can expose the same action.
                if (std::any_of(items.begin(), items.end(), [&](const MenuItem& other) {
                    return !_wcsicmp(other.label.c_str(), item.label.c_str()) &&
                           other.children.empty() == (info.hSubMenu == nullptr);
                })) continue;
            } else if (!item.icon) {
                item.icon = parentIcon;
            }
            if (info.hSubMenu) {
                if (dynamic && SUCCEEDED(dynamic->HandleMenuMsg(WM_INITMENUPOPUP,
                        reinterpret_cast<WPARAM>(info.hSubMenu), MAKELPARAM(i, 0))))
                    initialized.push_back(info.hSubMenu);
                item.children = read(info.hSubMenu, size, depth + 1, item.icon);
                if (item.children.empty()) continue;
            }
            if (separator) {
                items.emplace_back().separator = true;
                separator = false;
            }
            items.push_back(std::move(item));
        }
        return items;
    }
};
}  // namespace

ProgramMenu GetProgramMenu(HWND owner, POINT point, const std::wstring& folder,
                           const std::vector<std::wstring>& paths, std::wstring& error) {
    error.clear();
    ComPtr<IContextMenu> menu;
    HRESULT hr = GetMenuForPaths(owner, folder, paths, &menu);
    ProgramMenu result;
    if (SUCCEEDED(hr)) {
        const auto directory = paths.empty() ? folder : DirectoryOf(paths.front());
        result = ReadProgramMenu(owner, point, directory, menu.Get(), hr);
    }
    if (FAILED(hr)) {
        error = GetErrorText(L"Cannot get program actions for " + (paths.empty() ? folder : paths.front()),
                             HRESULT_FACILITY(hr) == FACILITY_WIN32 ? HRESULT_CODE(hr) : static_cast<DWORD>(hr));
        return {};
    }
    return result;
}

ProgramMenu ReadProgramMenu(HWND owner, POINT point, const std::wstring& directory,
                            IContextMenu* menu, HRESULT& status) {
    auto actions = std::make_shared<ShellActions>();
    actions->menu = menu;
    if (!actions->root) {
        status = E_OUTOFMEMORY;
        return {};
    }
    status = menu->QueryContextMenu(actions->root.get(), 0, kFirst, kLast, CMF_EXTENDEDVERBS);
    if (FAILED(status)) return {};
    actions->menu.As(&actions->dynamic);
    ProgramMenu result;
    result.items = actions->read(actions->root.get(), GetSystemMetricsForDpi(SM_CXSMICON, DpiOfWindow(owner)));
    result.invoke = [actions, owner, point, directory](UINT id) -> HRESULT {
        if (id < kFirst || id > kLast || !IsWindow(owner)) return E_INVALIDARG;
        CMINVOKECOMMANDINFOEX info{sizeof(info)};
        info.fMask = CMIC_MASK_UNICODE | CMIC_MASK_PTINVOKE;
        info.hwnd = owner;
        info.lpVerb = MAKEINTRESOURCEA(id - kFirst);
        info.lpVerbW = MAKEINTRESOURCEW(id - kFirst);
        info.lpDirectoryW = directory.c_str();
        info.nShow = SW_SHOWNORMAL;
        info.ptInvoke = point;
        return actions->menu->InvokeCommand(reinterpret_cast<CMINVOKECOMMANDINFO*>(&info));
    };
    return result;
}

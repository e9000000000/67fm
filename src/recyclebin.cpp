#define STRICT_TYPED_ITEMIDS
#include "recyclebin.h"
#include "util.h"
#include <shlobj.h>
#include <shellapi.h>
#include <shlwapi.h>
#include <propkey.h>
#include <wrl/client.h>
#include <memory>

namespace {
using Microsoft::WRL::ComPtr;
template<class T> using Pidl = std::unique_ptr<T, decltype(&CoTaskMemFree)>;

HRESULT OpenBin(Pidl<ITEMIDLIST_ABSOLUTE>& id, ComPtr<IShellFolder2>& folder) {
    PIDLIST_ABSOLUTE raw = nullptr;
    HRESULT hr = SHGetKnownFolderIDList(FOLDERID_RecycleBinFolder, 0, nullptr, &raw);
    id.reset(raw);
    if (FAILED(hr)) return hr;
    ComPtr<IShellFolder> desktop;
    hr = SHGetDesktopFolder(&desktop);
    if (SUCCEEDED(hr)) hr = desktop->BindToObject(id.get(), nullptr, IID_PPV_ARGS(&folder));
    return hr;
}

bool Failed(const std::wstring& action, HRESULT hr, std::wstring& error) {
    error = GetErrorText(action, HRESULT_FACILITY(hr) == FACILITY_WIN32 ? HRESULT_CODE(hr) : static_cast<DWORD>(hr));
    return false;
}
}

bool ListRecycleBin(std::vector<FileEntry>& entries, std::wstring& error) {
    entries.clear();
    error.clear();
    Pidl<ITEMIDLIST_ABSOLUTE> root(nullptr, CoTaskMemFree);
    ComPtr<IShellFolder2> folder;
    HRESULT hr = OpenBin(root, folder);
    if (FAILED(hr)) return Failed(L"Cannot open Recycle Bin", hr, error);
    ComPtr<IEnumIDList> enumerator;
    hr = folder->EnumObjects(nullptr, SHCONTF_FOLDERS | SHCONTF_NONFOLDERS | SHCONTF_INCLUDEHIDDEN, &enumerator);
    if (FAILED(hr)) return Failed(L"Cannot list Recycle Bin", hr, error);
    if (!enumerator) return true;
    for (;;) {
        PITEMID_CHILD raw = nullptr;
        hr = enumerator->Next(1, &raw, nullptr);
        Pidl<ITEMID_CHILD> child(raw, CoTaskMemFree);
        if (hr == S_FALSE) break;
        if (FAILED(hr)) return Failed(L"Cannot finish listing Recycle Bin", hr, error);
        ComPtr<IShellItem2> item;
        hr = SHCreateItemWithParent(root.get(), folder.Get(), child.get(), IID_PPV_ARGS(&item));
        if (FAILED(hr)) return Failed(L"Cannot read Recycle Bin item", hr, error);
        FileEntry entry;
        PWSTR text = nullptr;
        hr = item->GetDisplayName(SIGDN_PARENTRELATIVEEDITING, &text);
        if (FAILED(hr)) return Failed(L"Cannot read Recycle Bin item name", hr, error);
        entry.name = text;
        CoTaskMemFree(text);
        text = nullptr;
        hr = item->GetDisplayName(SIGDN_DESKTOPABSOLUTEPARSING, &text);
        if (FAILED(hr)) return Failed(L"Cannot identify Recycle Bin item: " + entry.name, hr, error);
        entry.path = text; // Shell identity only; never pass to filesystem operations.
        CoTaskMemFree(text);
        SFGAOF attributes = 0;
        item->GetAttributes(SFGAO_FOLDER, &attributes);
        entry.directory = (attributes & SFGAO_FOLDER) != 0;
        ULONGLONG bytes = 0;
        if (SUCCEEDED(item->GetUInt64(PKEY_Size, &bytes))) {
            entry.size = bytes;
            entry.folderSizeKnown = entry.directory;
        }
        item->GetFileTime(PKEY_DateModified, &entry.modified);
        const auto* data = reinterpret_cast<const unsigned char*>(child.get());
        entry.recycleId.assign(data, data + ILGetSize(child.get()));
        entries.push_back(std::move(entry));
    }
    return true;
}

namespace {
bool InvokeRecycleCommand(HWND owner, const std::vector<FileEntry>& entries,
                          const char* verb, const std::wstring& action, std::wstring& error) {
    error.clear();
    if (entries.empty()) return false;
    std::vector<PCUITEMID_CHILD> ids;
    for (const auto& entry : entries) {
        if (entry.recycleId.empty()) return Failed(L"Not a Recycle Bin item: " + entry.name, E_INVALIDARG, error);
        ids.push_back(reinterpret_cast<PCUITEMID_CHILD>(entry.recycleId.data()));
    }
    Pidl<ITEMIDLIST_ABSOLUTE> root(nullptr, CoTaskMemFree);
    ComPtr<IShellFolder2> folder;
    HRESULT hr = OpenBin(root, folder);
    if (FAILED(hr)) return Failed(L"Cannot open Recycle Bin", hr, error);
    ComPtr<IContextMenu> menu;
    hr = folder->GetUIObjectOf(owner, static_cast<UINT>(ids.size()), ids.data(), IID_IContextMenu,
                              nullptr, reinterpret_cast<void**>(menu.GetAddressOf()));
    if (FAILED(hr)) return Failed(L"Cannot " + action + L" Recycle Bin selection", hr, error);
    HMENU popup = CreatePopupMenu();
    if (!popup) return Failed(L"Cannot create Recycle Bin command", HRESULT_FROM_WIN32(GetLastError()), error);
    hr = menu->QueryContextMenu(popup, 0, 1, 0x7FFF, CMF_NORMAL);
    if (SUCCEEDED(hr)) {
        CMINVOKECOMMANDINFO command{sizeof(command)};
        command.fMask = CMIC_MASK_NOASYNC;
        command.hwnd = owner;
        command.lpVerb = verb;
        command.nShow = SW_SHOWNORMAL;
        hr = menu->InvokeCommand(&command);
    }
    DestroyMenu(popup);
    if (hr == HRESULT_FROM_WIN32(ERROR_CANCELLED)) return false;
    if (FAILED(hr)) return Failed(L"Cannot " + action + L" from Recycle Bin: " + entries.front().name, hr, error);
    return true;
}

}

bool RestoreRecycleItems(HWND owner, const std::vector<FileEntry>& entries, std::wstring& error) {
    return InvokeRecycleCommand(owner, entries, "undelete", L"restore", error);
}

bool DeleteRecycleItems(HWND owner, const std::vector<FileEntry>& entries, std::wstring& error) {
    // Let the shell confirm permanent deletion and operate on the selected PIDLs.
    return InvokeRecycleCommand(owner, entries, "delete", L"delete", error);
}

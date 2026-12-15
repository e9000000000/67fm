#include "headless.h"

#include <windows.h>
#include <commctrl.h>
#include <objidl.h>
#include <shlobj.h>
#include <wrl/implements.h>

#include <algorithm>
#include <atomic>
#include <cwchar>
#include <iterator>
#include <string>
#include <vector>

#include "download.h"
#include "dragout.h"
#include "drives.h"
#include "fs.h"
#include "filelist.h"
#include "ipc.h"
#include "json.h"
#include "location.h"
#include "miniz.h"
#include "settings.h"
#include "foldersize.h"
#include "recyclebin.h"
#include "ntfssize.h"
#include "ntfshelper.h"
#include <cstring>
#include "session.h"
#include "shellmenu.h"
#include "theme.h"
#include "util.h"
#include "zip.h"

namespace {

// Exercise the real HMENU reader without loading installed apps or showing UI.
class TestMenu final : public Microsoft::WRL::RuntimeClass<
        Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IContextMenu> {
public:
    HBITMAP icon = CreateBitmap(16, 16, 1, 32, nullptr);
    UINT invoked = UINT_MAX;
    ~TestMenu() { DeleteObject(icon); }

    HRESULT STDMETHODCALLTYPE QueryContextMenu(HMENU popup, UINT, UINT first, UINT, UINT) override {
        HMENU child = CreatePopupMenu();
        AppendMenuW(child, MF_STRING, first + 3, L"Extract &here");
        AppendMenuW(child, MF_STRING | MF_DISABLED, first + 4, L"Disabled");
        for (UINT i = 0; i < 4; ++i) {
            MENUITEMINFOW item{sizeof(item)};
            item.fMask = MIIM_STRING | MIIM_BITMAP | MIIM_ID | MIIM_SUBMENU;
            item.wID = first + (i == 3 ? 6 : i);
            item.dwTypeData = const_cast<LPWSTR>(i == 0 ? L"Supprimer" : L"Tools && &Apps");
            item.hbmpItem = icon;
            item.hSubMenu = i == 1 ? child : nullptr;
            InsertMenuItemW(popup, i, TRUE, &item);
        }
        AppendMenuW(popup, MF_STRING, first + 5, L"Unknown plain command");
        return MAKE_HRESULT(SEVERITY_SUCCESS, 0, 7);
    }

    HRESULT STDMETHODCALLTYPE GetCommandString(UINT_PTR offset, UINT flags, UINT*, LPSTR text,
                                                UINT capacity) override {
        if (flags != GCS_VERBW) return E_NOTIMPL;
        const wchar_t* verb = offset == 0 ? L"Delete" : offset == 5 ? L"" : L"VendorTools";
        return wcscpy_s(reinterpret_cast<wchar_t*>(text), capacity, verb) ? E_FAIL : S_OK;
    }

    HRESULT STDMETHODCALLTYPE InvokeCommand(CMINVOKECOMMANDINFO* command) override {
        invoked = LOWORD(reinterpret_cast<UINT_PTR>(command->lpVerb));
        return S_OK;
    }
};

struct TestLog {
    std::string text;
    int passed = 0;
    int failed = 0;

    void result(const std::wstring& name, bool ok, const std::wstring& detail = {}) {
        if (ok) {
            ++passed;
            text += "ok ";
            text += WideToUtf8(name);
        } else {
            ++failed;
            text += "FAIL ";
            text += WideToUtf8(name);
            if (!detail.empty()) {
                text += ": ";
                text += WideToUtf8(detail);
            }
        }
        text += "\r\n";
    }
};

bool WriteSmallFile(const std::wstring& path, const std::string& data) {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return false;
    }
    DWORD written = 0;
    const bool ok = WriteFile(file, data.data(), static_cast<DWORD>(data.size()), &written,
                              nullptr) != FALSE &&
                    written == data.size();
    CloseHandle(file);
    return ok;
}

bool ReadSmallFile(const std::wstring& path, std::string& data) {
    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return false;
    }
    LARGE_INTEGER size{};
    GetFileSizeEx(file, &size);
    data.resize(static_cast<size_t>(size.QuadPart));
    DWORD read = 0;
    const bool ok = data.empty() ||
                    (ReadFile(file, data.data(), static_cast<DWORD>(data.size()), &read, nullptr) &&
                     read == data.size());
    CloseHandle(file);
    return ok;
}

void RemoveTree(const std::wstring& directory) {
    WIN32_FIND_DATAW data{};
    HANDLE find = FindFirstFileW(JoinPath(directory, L"*").c_str(), &data);
    if (find != INVALID_HANDLE_VALUE) {
        do {
            if (wcscmp(data.cFileName, L".") == 0 || wcscmp(data.cFileName, L"..") == 0) {
                continue;
            }
            const std::wstring item = JoinPath(directory, data.cFileName);
            if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                RemoveTree(item);
            } else {
                DeleteFileW(item.c_str());
            }
        } while (FindNextFileW(find, &data));
        FindClose(find);
    }
    RemoveDirectoryW(directory.c_str());
}

bool MakeZip(const std::wstring& path) {
    FILE* file = _wfopen(path.c_str(), L"wb");
    if (!file) {
        return false;
    }
    mz_zip_archive zip{};
    if (!mz_zip_writer_init_cfile(&zip, file, 0)) {
        fclose(file);
        return false;
    }
    const char alpha[] = "alpha";
    const char bravo[] = "bravo";
    bool ok = mz_zip_writer_add_mem(&zip, "a.txt", alpha, 5, MZ_BEST_COMPRESSION) != 0;
    ok = ok && mz_zip_writer_add_mem(&zip, "dir/", "", 0, MZ_BEST_COMPRESSION) != 0;
    ok = ok && mz_zip_writer_add_mem(&zip, "dir/b.txt", bravo, 5, MZ_BEST_COMPRESSION) != 0;
    ok = mz_zip_writer_finalize_archive(&zip) != 0 && ok;
    mz_zip_writer_end(&zip);
    fclose(file);
    return ok;
}

}  // namespace

int RunSelfTest(const std::wstring& logPath) {
    TestLog log;

    log.result(L"utf8 round trip", Utf8ToWide(WideToUtf8(L"h\u00e9llo \U0001F600")) ==
                                      L"h\u00e9llo \U0001F600");
    log.result(L"NTFS resident metadata and DOS alias", [] {
        std::vector<unsigned char> bytes(1024);
        const auto put = [&](size_t offset, auto value) { memcpy(bytes.data() + offset, &value, sizeof(value)); };
        memcpy(bytes.data(), "FILE", 4);
        put(4, uint16_t{48}); put(6, uint16_t{3}); put(16, uint16_t{7});
        put(20, uint16_t{56}); put(22, uint16_t{1});
        put(48, uint16_t{0x1234}); put(50, uint16_t{0}); put(52, uint16_t{0});
        size_t offset = 56;
        for (int nameSpace : {1, 2}) {
            put(offset, uint32_t{0x30}); put(offset + 4, uint32_t{96});
            put(offset + 16, uint32_t{68}); put(offset + 20, uint16_t{24});
            put(offset + 24, uint64_t{0x0001000000000010ULL});
            bytes[offset + 24 + 64] = 1; bytes[offset + 24 + 65] = static_cast<unsigned char>(nameSpace);
            put(offset + 24 + 66, uint16_t{0x0416});
            offset += 96;
        }
        put(offset, uint32_t{0x80}); put(offset + 4, uint32_t{32});
        put(offset + 16, uint32_t{3}); put(offset + 20, uint16_t{24});
        offset += 32;
        put(offset, uint32_t{0xFFFFFFFF}); put(24, static_cast<uint32_t>(offset + 4));
        put(510, uint16_t{0x1234}); put(1022, uint16_t{0x1234});
        ntfs::Record record; std::vector<ntfs::Link> links;
        const auto original = bytes;
        if (!ntfs::DecodeRecord(bytes, record, links) || record.bytes != 3 ||
            record.parent != 0x0001000000000010ULL || record.extra != ntfs::kNoLink || record.sequence != 7) return false;
        bytes = original;
        bytes[510] = 0;
        if (ntfs::DecodeRecord(bytes, record, links)) return false;
        bytes = original;
        put(60, uint32_t{0});
        return !ntfs::DecodeRecord(bytes, record, links);
    }());
    log.result(L"NTFS nonresident size and malformed bounds", [] {
        std::vector<unsigned char> bytes(1024);
        const auto put = [&](size_t offset, auto value) { memcpy(bytes.data() + offset, &value, sizeof(value)); };
        memcpy(bytes.data(), "FILE", 4);
        put(4, uint16_t{48}); put(6, uint16_t{3}); put(16, uint16_t{1});
        put(20, uint16_t{56}); put(22, uint16_t{1}); put(24, uint32_t{124});
        put(48, uint16_t{0x1234}); put(510, uint16_t{0x1234}); put(1022, uint16_t{0x1234});
        put(56, uint32_t{0x80}); put(60, uint32_t{64}); bytes[64] = 1;
        put(104, uint64_t{0x100000123ULL}); put(120, uint32_t{0xFFFFFFFF});
        ntfs::Record record; std::vector<ntfs::Link> links;
        const auto original = bytes;
        if (!ntfs::DecodeRecord(bytes, record, links) || record.bytes != 0x100000123ULL) return false;
        bytes = original; put(60, uint32_t{0xFFFFFFF8});
        return !ntfs::DecodeRecord(bytes, record, links);
    }());
    log.result(L"NTFS ancestry hard links extensions and reparse points", [] {
        const auto ref = [](uint64_t index) { return index | (1ULL << 48); };
        std::vector<ntfs::Record> records(32);
        for (int i : {5, 16, 17, 18, 19, 20, 21, 22, 23}) {
            records[i].sequence = 1; records[i].flags = ntfs::kLive;
        }
        for (int i : {5, 16, 17, 18, 22}) records[i].flags |= ntfs::kDirectory;
        records[5].parent = ref(5);
        records[16].parent = ref(5); records[17].parent = ref(5);
        records[18].parent = ref(16);
        records[19].parent = ref(18); records[19].bytes = 7; records[19].flags |= ntfs::kHasSize;
        std::vector<ntfs::Link> links{{ref(17), ntfs::kNoLink}, {ref(18), 0}};
        records[19].extra = 1;
        records[20].parent = ref(16);
        records[21].base = ref(20); records[21].bytes = 11; records[21].flags |= ntfs::kHasSize;
        records[22].parent = ref(16); records[22].flags |= ntfs::kReparse;
        records[23].parent = ref(22); records[23].bytes = 1000; records[23].flags |= ntfs::kHasSize;
        std::vector<NtfsFolderSize> sizes(2);
        std::atomic<bool> cancel{false};
        if (!ntfs::SumRecords(records, links, {ref(16), ref(17)}, cancel, sizes) ||
            sizes[0].bytes != 25 || !sizes[0].partial || sizes[1].bytes != 7 || sizes[1].partial) return false;
        cancel.store(true);
        return !ntfs::SumRecords(records, links, {ref(16), ref(17)}, cancel, sizes);
    }());
    log.result(L"NTFS rejects stale parent references", [] {
        std::vector<ntfs::Record> records(32);
        records[16].sequence = 2; records[16].flags = ntfs::kLive | ntfs::kDirectory;
        records[17].sequence = 1; records[17].flags = ntfs::kLive | ntfs::kHasSize;
        records[17].parent = (1ULL << 48) | 16; records[17].bytes = 100;
        std::vector<ntfs::Link> links;
        std::vector<NtfsFolderSize> sizes(1);
        std::atomic<bool> cancel{false};
        return ntfs::SumRecords(records, links, {(2ULL << 48) | 16}, cancel, sizes) &&
               sizes[0].bytes == 0 && sizes[0].partial;
    }());
    log.result(L"NTFS helper rejects invalid connection", RunNtfsHelper(L"not-a-pipe", 0) != 0);
    log.result(L"NTFS acceleration disabled by default", !Settings{}.fastNtfsSizes);
    log.result(L"This PC location, shell aliases and drive parent", [] {
        const Location pc = Location::ThisPc();
        const Location root = Location::FileSystem(L"D:\\");
        Location parsed, alias, up;
        std::wstring error;
        return pc.Valid() && pc.IsVirtual() && pc.DisplayName() == L"This PC" &&
               ParseLocation(L" \"shell:MyComputerFolder\" ", parsed, error) && pc.Equals(parsed) &&
               ParseLocation(L"::{20D04FE0-3AEA-1069-A2D8-08002B30309D}", alias, error) &&
               pc.Equals(alias) && !pc.Equals(Location::RecycleBin()) &&
               !pc.Equals(Location::FileSystem(pc.fsPath)) && !pc.Up(up) && pc.ParentPath().empty() &&
               root.Up(up) && up.Equals(pc) && root.ParentPath() == pc.ToString();
    }());
    log.result(L"This PC drive list and system volume capacity", [] {
        wchar_t windows[MAX_PATH]{};
        if (!GetWindowsDirectoryW(windows, static_cast<UINT>(std::size(windows)))) return false;
        const std::wstring system = DriveRootOf(windows);
        ULARGE_INTEGER total{};
        if (!GetDiskFreeSpaceExW(system.c_str(), nullptr, &total, nullptr)) return false;
        DriveList drives;
        std::vector<FileEntry> entries;
        std::wstring error;
        drives.start(entries, error);
        if (!error.empty() || entries.empty() || !CheckDriveRoot(system, error)) return false;
        const auto drive = std::find_if(entries.begin(), entries.end(), [&](const FileEntry& e) {
            return PathsEqual(e.path, system);
        });
        if (drive == entries.end() || !drive->directory || !drive->drive) return false;
        const ULONGLONG deadline = GetTickCount64() + 5000;
        while (drives.pending() && !drive->drive->total && GetTickCount64() < deadline) {
            drives.collect(entries);
            if (!drive->drive->total) Sleep(1);
        }
        drives.cancel();
        return drive->drive->total == total.QuadPart && drive->drive->available <= total.QuadPart &&
               drive->name.find(drive->path.substr(0, 2)) != std::wstring::npos &&
               drive->drive->text.find(L" free of ") != std::wstring::npos;
    }());
    log.result(L"drive meters show usage, low space, unavailable and large capacities", [] {
        constexpr auto tb = 1ULL << 40;
        const DriveSpace normal(tb / 2, 2 * tb), low(1, 10), full(0, tb), empty(tb, tb);
        const DriveSpace missing(0, 0), inconsistent(5, 4);
        return normal.text == L"512 GB free of 2.00 TB" && normal.usedWidth(200) == 150 &&
               !normal.low() && low.low() && low.usedWidth(200) == 180 &&
               full.low() && full.usedWidth(200) == 200 && empty.usedWidth(200) == 0 &&
               !missing.low() && missing.text == L"Space unavailable" && !missing.usedWidth(200) &&
               !inconsistent.usedWidth(200);
    }());
    log.result(L"recycle bin location", [] {
        const Location bin = Location::RecycleBin();
        return bin.Valid() && bin.recycleBin && !bin.archive && bin.DisplayName() == L"Recycle Bin" &&
               bin.ToString() == L"shell:RecycleBinFolder" && !bin.Equals(Location::FileSystem(bin.fsPath));
    }());
    log.result(L"recycle bin parsing and root navigation", [] {
        Location bin, alias, parent;
        std::wstring error;
        return ParseLocation(L"  \"SHELL:RecycleBinFolder\"  ", bin, error) &&
               ParseLocation(L"::{645FF040-5081-101B-9F08-00AA002F954E}", alias, error) &&
               bin.recycleBin && bin.Equals(alias) && !bin.Up(parent) && bin.ParentPath().empty();
    }());
    log.result(L"recycle bin restore rejects ordinary files", [] {
        FileEntry entry; entry.name = L"ordinary.txt";
        std::wstring error;
        return !RestoreRecycleItems(nullptr, {entry}, error) && error.find(entry.name) != std::wstring::npos;
    }());
    log.result(L"folder scroll path keys", [] {
        return FolderScrollKey(L"C:/Work/Folder/") == FolderScrollKey(LR"(c:\work\folder)") &&
               FolderScrollKey(LR"(C:\)") == LR"(c:\)" &&
               FolderScrollKey(LR"(C:\a.zip\one)") != FolderScrollKey(LR"(C:\a.zip\two)");
    }());
    log.result(L"scroll survives unchanged filter and folder reload", [] {
        if (FAILED(OleInitialize(nullptr))) return false;
        HWND host = CreateWindowExW(0, L"STATIC", L"", WS_POPUP, 0, 0, 800, 300,
                                    nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        bool ok = false;
        {
            FileList list;
            if (host && list.create(host, GetModuleHandleW(nullptr))) {
                list.layout(0, 0, 800, 300);
                std::vector<FileEntry> entries(500);
                for (size_t i = 0; i < entries.size(); ++i) entries[i].name = std::to_wstring(i);
                list.setEntries(entries);
                list.scrollToRow(120);
                list.setFilter(L"");
                ok = list.firstVisibleRow() == 120 && !IsWindowVisible(host);
                list.setEntries({});
                list.setEntries(entries);
                list.scrollToRow(120);
                list.setFilter(L"");
                ok = ok && list.firstVisibleRow() == 120;
                list.setFilter(L"no matching names");
                ok = ok && list.firstVisibleRow() == 0 && list.hasFilter();
                RevokeDragDrop(list.hwnd());
            }
            if (host) DestroyWindow(host);
        }
        OleUninitialize();
        return ok;
    }());
    log.result(L"Shift+right-click requests shell actions and preserves selected rows", [] {
        if (FAILED(OleInitialize(nullptr))) return false;
        HWND host = CreateWindowExW(0, L"STATIC", L"", WS_POPUP, 0, 0, 800, 600,
                                    nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        struct Request { UINT message; int row; } request{};
        const SUBCLASSPROC capture = [](HWND hwnd, UINT msg, WPARAM wp, LPARAM lp,
                                        UINT_PTR, DWORD_PTR data) -> LRESULT {
            if (msg == filelist_events::kShellContext || msg == filelist_events::kContext) {
                *reinterpret_cast<Request*>(data) = {msg, static_cast<int>(wp)};
                return 0;
            }
            return DefSubclassProc(hwnd, msg, wp, lp);
        };
        FileList list;
        bool ok = false;
        if (host && SetWindowSubclass(host, capture, 1, reinterpret_cast<DWORD_PTR>(&request)) &&
            list.create(host, GetModuleHandleW(nullptr))) {
            list.layout(0, 0, 800, 600);
            list.setViewMode(ViewMode::OneColumn);
            std::vector<FileEntry> entries(2);
            entries[0].name = L"a";
            entries[1].name = L"b";
            list.setEntries(entries);
            list.selectAll();
            auto click = [&](int y, WPARAM keys, UINT expected, int row) {
                request = {};
                SendMessageW(list.hwnd(), WM_RBUTTONUP, keys, MAKELPARAM(10, y));
                return request.message == expected && request.row == row;
            };
            ok = click(5, MK_SHIFT, filelist_events::kShellContext, 0) && list.selectedCount() == 2 &&
                 click(599, MK_SHIFT, filelist_events::kShellContext, -1) &&
                 click(5, 0, filelist_events::kContext, 0) && !IsWindowVisible(host);
            list.selectIndex(1);
            ok = ok && click(5, MK_SHIFT, filelist_events::kShellContext, 0) &&
                 list.selectedCount() == 1 && list.focusedIndex() == 0;
            RevokeDragDrop(list.hwnd());
        }
        if (host) DestroyWindow(host);
        OleUninitialize();
        return ok;
    }());
    log.result(L"Program menu filters shell verbs and preserves icons, submenus and command offsets", [] {
        auto source = Microsoft::WRL::Make<TestMenu>();
        if (!source || !source->icon) return false;
        HRESULT hr = E_FAIL;
        auto menu = ReadProgramMenu(GetDesktopWindow(), {}, L"C:\\", source.Get(), hr);
        if (FAILED(hr) || menu.items.size() != 2 || !menu.invoke) return false;
        const auto& group = menu.items[0];
        return group.label == L"Tools & Apps" && group.icon == source->icon &&
               group.children.size() == 2 && group.children[0].label == L"Extract here" &&
               group.children[0].icon == source->icon && !group.children[1].enabled &&
               menu.items[1].children.empty() && source->invoked == UINT_MAX &&
               SUCCEEDED(menu.invoke(group.children[0].id)) && source->invoked == 3;
    }());
    log.result(L"This PC keeps two columns, paints usage and restores folder zoom", [] {
        if (FAILED(OleInitialize(nullptr))) return false;
        HWND host = CreateWindowExW(0, L"STATIC", L"", WS_POPUP, 0, 0, 800, 300,
                                    nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        bool ok = false;
        {
            FileList list;
            if (host && list.create(host, GetModuleHandleW(nullptr))) {
                const int width = theme::Scale(800, DpiOfWindow(host));
                const int height = theme::Scale(250, DpiOfWindow(host));
                list.layout(0, 0, width, height);
                list.setViewMode(ViewMode::LargeIcons);
                list.setSort(1, false);
                std::vector<FileEntry> entries(3);
                entries[0].name = L"Archive (Z:)";
                entries[0].path = L"Z:\\";
                entries[0].drive = std::make_shared<DriveSpace>(0, 0);
                entries[1].name = L"System (C:)";
                entries[1].path = L"C:\\";
                entries[1].drive = std::make_shared<DriveSpace>(25, 100);
                entries[2].name = L"Data (D:)";
                entries[2].path = L"D:\\";
                entries[2].drive = std::make_shared<DriveSpace>(5, 100);
                for (auto& entry : entries) entry.directory = true;
                list.setEntries(entries, false, true);
                list.setViewMode(ViewMode::Details);
                SendMessageW(list.hwnd(), WM_MOUSEWHEEL, MAKEWPARAM(MK_CONTROL, WHEEL_DELTA), 0);
                ok = !IsWindowVisible(host) && list.viewMode() == ViewMode::TwoColumns &&
                     list.indexFromPoint(width / 4, 5) == 0 &&
                     list.indexFromPoint(width * 3 / 4, 5) == 1 &&
                     list.allIndexFromRow(0) == 1 && list.allIndexFromRow(1) == 2;
                HDC screen = GetDC(nullptr);
                HDC dc = CreateCompatibleDC(screen);
                HBITMAP bitmap = CreateCompatibleBitmap(screen, width, height);
                HGDIOBJ old = SelectObject(dc, bitmap);
                SendMessageW(list.hwnd(), WM_PRINTCLIENT, reinterpret_cast<WPARAM>(dc), PRF_CLIENT);
                bool meters = false;
                for (int y = 0; y < height; ++y) {
                    if (GetPixel(dc, width / 4, y) == theme::kAccent &&
                        GetPixel(dc, width * 3 / 4, y) == theme::kDanger &&
                        GetPixel(dc, width * 9 / 20, y) == theme::kDriveTrack) {
                        meters = true;
                        break;
                    }
                }
                SelectObject(dc, old);
                DeleteObject(bitmap);
                DeleteDC(dc);
                ReleaseDC(nullptr, screen);
                SendMessageW(list.hwnd(), WM_CHAR, L'z', 0);
                ok = ok && meters && list.focusedIndex() == 0;
                entries[0].name = L"New volume (Z:)";
                list.updateDrives(entries);
                ok = ok && list.focusedIndex() == 0 && list.selectedCount() == 1;
                list.setFilter(L"new volume");
                ok = ok && list.rowCount() == 1 && list.allIndexFromRow(0) == 0;
                entries[0].name = L"Archive (Z:)";
                entries[2].name = L"New volume (D:)";
                list.updateDrives(entries);
                ok = ok && list.rowCount() == 1 && list.allIndexFromRow(0) == 2;
                list.setFilter(L"");
                list.layout(0, 0, width, theme::Scale(60, DpiOfWindow(host)));
                list.selectIndex(1);
                list.scrollToRow(1);
                list.updateDrives(entries);
                ok = ok && list.firstVisibleRow() == 1 && list.focusedIndex() == 1;
                list.setEntries({});
                ok = ok && list.viewMode() == ViewMode::LargeIcons;
            }
            if (host) DestroyWindow(host);
        }
        OleUninitialize();
        return ok;
    }());
    log.result(L"type-ahead cycles letters, wraps, and refines prefixes", [] {
        if (FAILED(OleInitialize(nullptr))) return false;
        HWND host = CreateWindowExW(0, L"STATIC", L"", WS_POPUP, 0, 0, 800, 300,
                                    nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        bool ok = false;
        {
            FileList list;
            if (host && list.create(host, GetModuleHandleW(nullptr))) {
                list.layout(0, 0, 800, 300);
                std::vector<FileEntry> entries(4);
                entries[0].name = L"apple";
                entries[1].name = L"apricot";
                entries[2].name = L"azure";
                entries[3].name = L"banana";
                list.setEntries(std::move(entries));
                const auto press = [&](wchar_t key, int expected) {
                    SendMessageW(list.hwnd(), WM_CHAR, key, 0);
                    return list.focusedIndex() == expected && list.selectedCount() == 1;
                };
                ok = press(L'a', 0) && press(L'a', 1) && press(L'A', 2) &&
                     press(L'a', 0) && press(L'p', 0) && press(L'r', 1) &&
                     press(L'z', 1) && !IsWindowVisible(host);
            }
            if (host) DestroyWindow(host);
        }
        OleUninitialize();
        return ok;
    }());
    log.result(L"image and video previews exclude TypeScript video ambiguity",
               !PreviewCache::supports(L"board.test.mts") &&
               !PreviewCache::supports(L"source.ts") &&
               !PreviewCache::supports(L"document.pdf") &&
               PreviewCache::supports(L"picture.PNG") &&
               PreviewCache::supports(L"clip.MP4") &&
               PreviewCache::supports(L"clip.mkv") &&
               PreviewCache::supports(L"clip.mov") &&
               PreviewCache::supports(L"clip.webm") &&
               PreviewCache::supports(L"clip.m2ts"));
    log.result(L"slow previews do not block navigation or destruction; stale results discarded", [] {
        auto calls = std::make_shared<std::atomic<int>>(0);
        auto loader = [calls](const std::wstring& path, int) {
            ++*calls;
            Sleep(250); // Simulate a slow shell extension, without invoking one.
            return CreateBitmap(path == L"old" ? 1 : 2, 1, 1, 32, nullptr);
        };
        auto cache = std::make_unique<PreviewCache>(loader);
        cache->get(0, L"old", 48);
        ULONGLONG deadline = GetTickCount64() + 3000;
        while (*calls == 0 && GetTickCount64() < deadline) Sleep(1);
        if (*calls != 1) return false;
        ULONGLONG start = GetTickCount64();
        cache->reset();
        cache->get(0, L"new", 48);
        bool ok = GetTickCount64() - start < 100;
        while (cache->pending() && GetTickCount64() < deadline) {
            cache->collect();
            Sleep(1);
        }
        BITMAP info{};
        HBITMAP bitmap = cache->get(0, L"new", 48);
        ok = ok && bitmap && GetObjectW(bitmap, sizeof(info), &info) && info.bmWidth == 2;
        cache->reset();
        cache->get(1, L"new", 48);
        while (*calls < 3 && GetTickCount64() < deadline) Sleep(1);
        start = GetTickCount64();
        cache.reset();
        return ok && *calls == 3 && GetTickCount64() - start < 100;
    }());
    log.result(L"failed previews are cached until navigation", [] {
        PreviewCache cache([](const std::wstring&, int) -> HBITMAP { return nullptr; });
        cache.get(0, L"missing", 48);
        const ULONGLONG deadline = GetTickCount64() + 3000;
        while (cache.pending() && GetTickCount64() < deadline) { cache.collect(); Sleep(1); }
        if (cache.pending()) return false;
        cache.get(0, L"missing", 48);
        if (cache.pending()) return false;
        cache.reset();
        cache.get(0, L"missing", 48);
        return cache.pending();
    }());
    log.result(L"1000 mixed entries open and paint headlessly", [&] {
        if (FAILED(OleInitialize(nullptr))) return false;
        HWND host = CreateWindowExW(0, L"STATIC", L"", WS_POPUP, 0, 0, 1000, 700,
                                    nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        bool ok = false;
        {
            FileList list;
            if (host && list.create(host, GetModuleHandleW(nullptr))) {
                list.layout(0, 0, 1000, 700);
                std::vector<FileEntry> entries(1000);
                for (size_t i = 0; i < entries.size(); ++i) {
                    entries[i].name = std::to_wstring(i) + (i % 2 ? L".mts" : L".png");
                    entries[i].path = L"C:\\67fm-test\\" + entries[i].name;
                }
                HDC screen = GetDC(nullptr);
                HDC dc = CreateCompatibleDC(screen);
                HBITMAP bitmap = CreateCompatibleBitmap(screen, 1000, 700);
                HGDIOBJ old = SelectObject(dc, bitmap);
                LARGE_INTEGER frequency{}, start{}, end{};
                QueryPerformanceFrequency(&frequency);
                QueryPerformanceCounter(&start);
                list.setEntries(std::move(entries));
                SendMessageW(list.hwnd(), WM_PRINTCLIENT, reinterpret_cast<WPARAM>(dc), PRF_CLIENT);
                QueryPerformanceCounter(&end);
                const double ms = 1000.0 * (end.QuadPart - start.QuadPart) / frequency.QuadPart;
                log.text += "benchmark 1000 mixed entries set/sort/first paint ms=" + std::to_string(ms) + "\r\n";
                ok = list.rowCount() == 1000 && !IsWindowVisible(host);
                SelectObject(dc, old);
                DeleteObject(bitmap);
                DeleteDC(dc);
                ReleaseDC(nullptr, screen);
            }
            if (host) DestroyWindow(host);
        }
        OleUninitialize();
        return ok;
    }());
    log.result(L"format bytes", FormatBytes(1536) == L"1.5 KB", FormatBytes(1536));
    const std::wstring sanitized = SanitizeFileName(L"a<b>:c?.png");
    log.result(L"sanitize filename",
               sanitized.find_first_of(L"<>:\"/\\|?*") == std::wstring::npos, sanitized);
    log.result(L"url filename",
               FileNameFromUrl(L"https://example.com/a/photo%20one.jpg?x=1") == L"photo one.jpg",
               FileNameFromUrl(L"https://example.com/a/photo%20one.jpg?x=1"));

    const std::wstring html =
        L"Version:0.9\r\nSourceURL:https://example.com/page/\r\n"
        L"<html><body><img src=\"image.png\" width=\"10\"></body></html>";
    const std::wstring base = BaseUrlFromHtml(html);
    const std::wstring found = UrlFromHtml(html);
    log.result(L"html source url", base == L"https://example.com/page/", base);
    log.result(L"html image url", found == L"image.png", found);
    log.result(L"resolve url",
               ResolveUrl(base, found) == L"https://example.com/page/image.png",
               ResolveUrl(base, found));
    log.result(L"text url", UrlFromText(L"see https://example.com/a.jpg now") ==
                                L"https://example.com/a.jpg");

    wchar_t temp[MAX_PATH] = {};
    GetTempPathW(static_cast<DWORD>(std::size(temp)), temp);
    const std::wstring root = JoinPath(temp, L"67fm-selftest-" +
                                                 std::to_wstring(GetTickCount64()));
    if (!EnsureDirectory(root)) {
        log.result(L"create temp folder", false, root);
    } else {
        log.result(L"create temp folder", true);
        log.result(L"WebP data with a PNG name produces a transparent, aspect-fit preview", [&] {
            // An 8 x 4 lossless WebP filled with half-transparent red.
            constexpr unsigned char image[] = {
                0x52, 0x49, 0x46, 0x46, 0x1c, 0x00, 0x00, 0x00, 0x57, 0x45, 0x42, 0x50,
                0x56, 0x50, 0x38, 0x4c, 0x0f, 0x00, 0x00, 0x00, 0x2f, 0x07, 0xc0, 0x00,
                0x10, 0x07, 0x10, 0xfd, 0x8f, 0xfe, 0x05, 0x22, 0xa2, 0xff, 0x01, 0x00
            };
            const auto path = JoinPath(root, L"browser image.png");
            if (!WriteSmallFile(path, {reinterpret_cast<const char*>(image), sizeof(image)})) return false;
            PreviewCache cache;
            cache.get(0, path, 48);
            const auto deadline = GetTickCount64() + 5000;
            while (cache.pending() && GetTickCount64() < deadline) {
                cache.collect();
                Sleep(1);
            }
            BITMAP bitmap{};
            const auto preview = cache.get(0, path, 48);
            if (!preview || !GetObjectW(preview, sizeof(bitmap), &bitmap) ||
                bitmap.bmWidth != 48 || bitmap.bmHeight != 24 || !bitmap.bmBits) return false;
            const auto* bgra = static_cast<const unsigned char*>(bitmap.bmBits);
            return bgra[0] == 0 && bgra[1] == 0 && bgra[2] == bgra[3] &&
                   bgra[3] >= 126 && bgra[3] <= 129;
        }());
        const std::wstring folder = JoinPath(root, L"folder");
        EnsureDirectory(folder);
        EnsureDirectory(JoinPath(folder, L"sub"));
        WriteSmallFile(JoinPath(folder, L"one.txt"), "one");
        WriteSmallFile(JoinPath(folder, L"two.bin"), "two");
        WriteSmallFile(JoinPath(folder, L"findme2.txt"), "two");
        WriteSmallFile(JoinPath(folder, L"sub\\findme.txt"), "three");
        WriteSmallFile(JoinPath(folder, L"sub\\other.bin"), "four");
        const std::wstring hiddenFile = JoinPath(folder, L"hidden.txt");
        WriteSmallFile(hiddenFile, "hidden");
        SetFileAttributesW(hiddenFile.c_str(), FILE_ATTRIBUTE_HIDDEN);
        WriteSmallFile(JoinPath(root, L"archive.zip"), "not really");

        std::vector<FileEntry> entries;
        std::wstring error;
        log.result(L"list directory", ListDirectory(folder, false, entries, error) &&
                                          entries.size() == 4,
                   error + L" count=" + std::to_wstring(entries.size()));
        std::vector<FileEntry> hiddenEntries;
        log.result(L"list hidden", ListDirectory(folder, true, hiddenEntries, error) &&
                                       hiddenEntries.size() == 5,
                   error + L" count=" + std::to_wstring(hiddenEntries.size()));

        std::atomic<bool> sizeCancel{false};
        unsigned long long folderBytes = 0;
        bool partialSize = false;
        log.result(L"folder size includes nested and hidden files",
                   CalculateFolderSize(folder, sizeCancel, folderBytes, partialSize) &&
                   folderBytes == 24 && !partialSize);
        const std::wstring emptyFolder = JoinPath(root, L"empty");
        EnsureDirectory(emptyFolder);
        log.result(L"empty folder size",
                   CalculateFolderSize(emptyFolder, sizeCancel, folderBytes, partialSize) &&
                   folderBytes == 0 && !partialSize);
        log.result(L"unavailable folder size is partial",
                   CalculateFolderSize(JoinPath(root, L"missing"), sizeCancel, folderBytes, partialSize) &&
                   partialSize);
        sizeCancel.store(true);
        log.result(L"folder size cancellation",
                   !CalculateFolderSize(folder, sizeCancel, folderBytes, partialSize));
        log.result(L"folder sizes disabled by default", !Settings{}.calculateFolderSizes);
        log.result(L"folder size parallel totals", [&]() {
            FolderSizes sizes;
            FileEntry item;
            item.directory = true;
            item.path = folder;
            FileEntry empty = item;
            empty.path = emptyFolder;
            sizes.start({item, empty});
            unsigned long long total = 0;
            size_t count = 0;
            const ULONGLONG deadline = GetTickCount64() + 5000;
            while (GetTickCount64() < deadline) {
                bool busy = false;
                for (const auto& result : sizes.take(busy)) {
                    if (result.partial || result.index > 1 ||
                        result.size != (result.index == 0 ? 24ULL : 0ULL)) return false;
                    total += result.size;
                    ++count;
                }
                if (!busy) return count == 2 && total == 24;
                Sleep(1);
            }
            return false;
        }());
        log.result(L"folder size worker replacement", [&]() {
            FolderSizes sizes;
            FileEntry item;
            item.directory = true;
            item.path = folder;
            sizes.start({item});
            sizes.cancel();
            item.path = emptyFolder;
            sizes.start({item});
            const ULONGLONG deadline = GetTickCount64() + 5000;
            while (GetTickCount64() < deadline) {
                bool busy = false;
                auto results = sizes.take(busy);
                if (!results.empty()) return results.size() == 1 && results[0].size == 0 &&
                                             !results[0].partial && results[0].index == 0;
                if (!busy) return false;
                Sleep(1);
            }
            return false;
        }());

        std::vector<FileEntry> searchResults;
        bool truncated = false;
        log.result(L"recursive search",
                   SearchDirectory(folder, L"find", false, 100, nullptr, searchResults, truncated,
                                   error) &&
                       searchResults.size() == 2,
                   error + L" count=" + std::to_wstring(searchResults.size()));
        bool nestedFound = false;
        for (const auto& item : searchResults) {
            if (item.name == L"sub\\findme.txt" &&
                PathsEqual(item.path, JoinPath(folder, L"sub\\findme.txt"))) {
                nestedFound = true;
            }
        }
        log.result(L"recursive search relative path", nestedFound);
        std::vector<FileEntry> limited;
        bool limitedTruncated = false;
        log.result(L"recursive search limit",
                   SearchDirectory(folder, L"find", false, 1, nullptr, limited,
                                   limitedTruncated, error) &&
                       limited.size() == 1 && limitedTruncated);
        if (entries.size() >= 2) {
            const bool folderFirst =
                CompareEntries(entries[0], entries[1], 0, true) <= 0;
            log.result(L"compare entries", folderFirst);
        }

        const std::wstring unique = UniquePath(folder, L"one.txt");
        const std::wstring numberedFile = UniqueNumberedPath(folder, L"one.txt", false);
        const std::wstring numberedFolder = UniqueNumberedPath(folder, L"sub", true);
        log.result(L"unique path",
                   FileNameOf(unique) == L"one (2).txt" &&
                       FileNameOf(numberedFile) == L"one_2.txt" &&
                       FileNameOf(numberedFolder) == L"sub_2",
                   FileNameOf(unique) + L" / " + FileNameOf(numberedFile) + L" / " +
                       FileNameOf(numberedFolder));

        Location archiveRoot;
        log.result(L"parse archive root", ParseLocation(JoinPath(root, L"archive.zip"),
                                                       archiveRoot, error) &&
                                              archiveRoot.archive && archiveRoot.inner.empty(),
                   error);
        Location archiveInner;
        log.result(L"parse archive inner",
                   ParseLocation(JoinPath(root, L"archive.zip\\dir"), archiveInner, error) &&
                       archiveInner.archive && archiveInner.inner == L"dir",
                   error);
        Location up;
        log.result(L"archive up", archiveInner.Up(up) && up.archive && up.inner.empty());
        log.result(L"location display", archiveInner.DisplayName() == L"dir",
                   archiveInner.DisplayName());
        log.result(L"location join",
                   Location::InArchive(archiveInner.fsPath, L"dir").Join(L"b.txt") ==
                       L"dir\\b.txt");
        Location realFolder;
        log.result(L"parse real folder",
                   ParseLocation(folder, realFolder, error) && !realFolder.archive &&
                       PathsEqual(realFolder.fsPath, folder),
                   error);
        log.result(L"archive parent path",
                   Location::InArchive(archiveInner.fsPath, L"a\\b").ParentPath() == L"a");

        log.result(L"session round trip", [&]() {
            SessionState state;
            TabSession tab;
            tab.path = L"C:\\Windows";
            tab.scrollRow = 12;
            tab.sortColumn = 2;
            tab.sortAscending = false;
            state.tabs.push_back(tab);
            state.active = 0;
            state.window = RECT{10, 20, 900, 700};
            state.hasWindow = true;
            const std::wstring file = JoinPath(root, L"session.json");
            if (!SaveSessionFile(file, state)) return false;
            SessionState loaded;
            return LoadSessionFile(file, loaded) && loaded.tabs.size() == 1 &&
                   loaded.tabs[0].path == L"C:\\Windows" && loaded.tabs[0].scrollRow == 12 &&
                   loaded.tabs[0].sortColumn == 2 && !loaded.tabs[0].sortAscending &&
                   loaded.folderScrollRows.at(FolderScrollKey(L"C:\\Windows")) == 12;
        }());

        log.result(L"recycle bin session round trip", [&]() {
            SessionState session;
            TabSession tab; tab.path = Location::RecycleBin().ToString();
            session.tabs.push_back(tab); session.active = 0;
            const std::wstring file = JoinPath(root, L"recycle-session.json");
            SessionState loaded; Location location; std::wstring error;
            return SaveSessionFile(file, session) && LoadSessionFile(file, loaded) && loaded.tabs.size() == 1 &&
                   ParseLocation(loaded.tabs[0].path, location, error) && location.recycleBin;
        }());

        log.result(L"This PC session round trip", [&]() {
            SessionState session, loaded;
            TabSession tab;
            tab.path = Location::ThisPc().ToString();
            session.tabs.push_back(tab);
            session.active = 0;
            const std::wstring file = JoinPath(root, L"drives-session.json");
            Location restored;
            return SaveSessionFile(file, session) && LoadSessionFile(file, loaded) &&
                   loaded.tabs.size() == 1 && ParseLocation(loaded.tabs[0].path, restored, error) &&
                   restored.thisPc;
        }());

        log.result(L"folder scroll history survives closed tabs", [&]() {
            SessionState state;
            state.folderScrollRows[FolderScrollKey(LR"(C:\previous)")] = 140;
            state.folderScrollRows[FolderScrollKey(LR"(C:\archive.zip\inner)")] = 25;
            state.folderScrollRows[FolderScrollKey(LR"(C:\at-top)")] = 0;
            const std::wstring file = JoinPath(root, L"scroll-history.json");
            if (!SaveSessionFile(file, state)) return false;
            SessionState loaded;
            LoadSessionFile(file, loaded); // False means no open tabs, not no history.
            return loaded.tabs.empty() && loaded.folderScrollRows == state.folderScrollRows;
        }());

        log.result(L"settings round trip", [&]() {
            Settings settings;
            settings.showHidden = true;
            settings.calculateFolderSizes = true;
            settings.fastNtfsSizes = true;
            settings.sortColumn = 3;
            settings.sortAscending = false;
            settings.viewMode = 4;
            settings.listFontFace = L"Consolas";
            settings.listFontSize = 13;
            settings.uiFontFace = L"Segoe UI";
            settings.uiFontSize = 10;
            settings.columns[0] = 500;
            settings.columns[1] = 100;
            settings.columns[2] = 200;
            settings.columns[3] = 200;
            settings.recursiveSearch = true;
            settings.recentFolders = {L"C:\\", L"D:\\work"};
            const std::wstring file = JoinPath(root, L"settings.json");
            if (!SaveSettingsFile(file, settings)) return false;
            Settings loaded;
            return LoadSettingsFile(file, loaded) && loaded.showHidden && loaded.calculateFolderSizes && loaded.fastNtfsSizes &&
                   loaded.sortColumn == 3 && !loaded.sortAscending &&
                   loaded.viewMode == 4 && loaded.listFontFace == L"Consolas" &&
                   loaded.listFontSize == 13 && loaded.uiFontFace == L"Segoe UI" &&
                   loaded.uiFontSize == 10 &&
                   loaded.columns[0] == 500 && loaded.columns[1] == 100 &&
                   loaded.columns[2] == 200 && loaded.columns[3] == 200 &&
                   loaded.recursiveSearch && loaded.recentFolders.size() == 2;
        }());

        log.result(L"ipc payload", [&]() {
            const std::wstring payload = BuildPathPayload({L"C:\\one", L"D:\\two"});
            const auto paths = ParsePathPayload(payload.c_str(), payload.size());
            return paths.size() == 2 && paths[0] == L"C:\\one" && paths[1] == L"D:\\two";
        }());
        log.result(L"ipc empty payload", [&]() {
            const std::wstring payload = BuildPathPayload({});
            const auto paths = ParsePathPayload(payload.c_str(), payload.size());
            return payload.size() == 1 && paths.empty();
        }());
        log.result(L"drag out data object", [&]() {
            const std::vector<std::wstring> paths = {L"C:\\one\\a.txt", L"C:\\two\\b c.png"};
            IDataObject* data = CreateFileDataObject(paths);
            if (!data) return false;
            FORMATETC format{};
            format.cfFormat = static_cast<CLIPFORMAT>(CF_HDROP);
            format.dwAspect = DVASPECT_CONTENT;
            format.lindex = -1;
            format.tymed = TYMED_HGLOBAL;
            bool ok = data->QueryGetData(&format) == S_OK;
            STGMEDIUM medium{};
            if (ok) {
                ok = data->GetData(&format, &medium) == S_OK &&
                     medium.tymed == TYMED_HGLOBAL && medium.hGlobal != nullptr;
                if (ok) {
                    auto* drop = static_cast<DROPFILES*>(GlobalLock(medium.hGlobal));
                    ok = drop != nullptr && drop->fWide;
                    if (drop) {
                        const auto* text = reinterpret_cast<const wchar_t*>(
                            reinterpret_cast<const BYTE*>(drop) + drop->pFiles);
                        std::vector<std::wstring> read;
                        for (const wchar_t* cursor = text; *cursor;
                             cursor += wcslen(cursor) + 1) {
                            read.emplace_back(cursor);
                        }
                        ok = ok && read == paths;
                        GlobalUnlock(medium.hGlobal);
                    }
                    ReleaseStgMedium(&medium);
                }
            }
            data->Release();
            return ok;
        }());

        const std::wstring zipPath = JoinPath(root, L"test.zip");
        log.result(L"make zip", MakeZip(zipPath));
        ZipArchive badArchive;
        log.result(L"reject invalid zip", !badArchive.Open(JoinPath(root, L"archive.zip"), error));
        ZipArchive archive;
        bool zipOpen = archive.Open(zipPath, error);
        log.result(L"open zip", zipOpen, error);
        if (zipOpen) {
            std::vector<FileEntry> rootEntries;
            archive.List(L"", rootEntries, error);
            bool hasFile = false;
            bool hasFolder = false;
            for (const auto& item : rootEntries) {
                if (item.name == L"a.txt") hasFile = true;
                if (item.name == L"dir" && item.directory) hasFolder = true;
            }
            log.result(L"zip root listing", hasFile && hasFolder, error);
            std::vector<FileEntry> dirEntries;
            archive.List(L"dir", dirEntries, error);
            log.result(L"zip nested listing",
                       dirEntries.size() == 1 && dirEntries[0].name == L"b.txt", error);
            const std::wstring extracted = JoinPath(root, L"b.txt");
            log.result(L"zip extract", archive.Extract(L"dir/b.txt", extracted, error), error);
            std::string content;
            log.result(L"zip content", ReadSmallFile(extracted, content) && content == "bravo",
                       Utf8ToWide(content));
            const std::wstring allRoot = JoinPath(root, L"all");
            int extractedCount = 0;
            log.result(L"zip extract all",
                       archive.ExtractAll(L"", allRoot, extractedCount, error) &&
                           extractedCount >= 3,
                       error + L" count=" + std::to_wstring(extractedCount));
            std::string allContent;
            log.result(L"zip extract all content",
                       ReadSmallFile(JoinPath(allRoot, L"dir\\b.txt"), allContent) &&
                           allContent == "bravo");
            log.result(L"zip entry count", archive.entryCount() == 3,
                       std::to_wstring(archive.entryCount()));
            std::vector<FileEntry> zipFound;
            bool zipTruncated = false;
            log.result(L"zip search",
                       archive.Search(L"", L"b", 100, zipFound, zipTruncated, error) &&
                           zipFound.size() == 1 && zipFound[0].name == L"dir\\b.txt",
                       error + L" count=" + std::to_wstring(zipFound.size()));
            log.result(L"zip missing entry",
                       !archive.Extract(L"nope.txt", JoinPath(root, L"nope.txt"), error));
        }
        log.result(L"invalid location", !ParseLocation(JoinPath(root, L"missing-no-such"),
                                                      archiveRoot, error));

        log.result(L"shortcut target, working directory, and collision safety", [&] {
            if (FAILED(OleInitialize(nullptr))) return false;
            const std::wstring target = JoinPath(root, L"test app \u0416.exe");
            const std::wstring destination = JoinPath(root, L"test app - Shortcut.lnk");
            bool ok = WriteSmallFile(target, "test executable placeholder") &&
                      CreateShortcut(target, destination, error);
            IShellLinkW* link = nullptr;
            IPersistFile* file = nullptr;
            HRESULT result = CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER,
                                               IID_PPV_ARGS(&link));
            if (SUCCEEDED(result)) result = link->QueryInterface(IID_PPV_ARGS(&file));
            if (SUCCEEDED(result)) result = file->Load(destination.c_str(), STGM_READ);
            wchar_t storedTarget[MAX_PATH]{}, workingDirectory[MAX_PATH]{};
            if (SUCCEEDED(result)) result = link->GetPath(storedTarget, MAX_PATH, nullptr, SLGP_RAWPATH);
            if (SUCCEEDED(result)) result = link->GetWorkingDirectory(workingDirectory, MAX_PATH);
            ok = ok && SUCCEEDED(result) && PathsEqual(storedTarget, target) &&
                 PathsEqual(workingDirectory, root);
            if (file) file->Release();
            if (link) link->Release();
            std::string before, after;
            ok = ok && ReadSmallFile(destination, before) &&
                 !CreateShortcut(target, destination, error) &&
                 ReadSmallFile(destination, after) && before == after;
            const std::wstring next = UniqueNumberedPath(root, L"test app - Shortcut.lnk");
            ok = ok && next != destination && CreateShortcut(target, next, error);
            OleUninitialize();
            return ok;
        }());

        RemoveTree(root);
    }

    log.text += "summary passed=" + std::to_string(log.passed) +
                " failed=" + std::to_string(log.failed) + "\r\n";
    if (!logPath.empty()) {
        std::wstring error;
        WriteTextFileAtomic(logPath, log.text, error);
    }
    OutputDebugStringA(log.text.c_str());
    return log.failed == 0 ? 0 : 1;
}


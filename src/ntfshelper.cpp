#include "ntfshelper.h"
#include "util.h"
#include <shellapi.h>
#include <sddl.h>
#include <thread>

namespace {
constexpr DWORD kScan = 1, kCancel = 2;
constexpr DWORD kMaxText = 32768;
struct Reply { DWORD status = 0, count = 0; };
struct SizeReply { uint64_t bytes = 0; DWORD partial = 0, length = 0; };

std::wstring ExecutablePath(HANDLE process = nullptr) {
    std::wstring path(32768, L'\0');
    DWORD size = static_cast<DWORD>(path.size());
    if (process) {
        if (!QueryFullProcessImageNameW(process, 0, path.data(), &size)) return {};
    } else size = GetModuleFileNameW(nullptr, path.data(), size);
    path.resize(size);
    return path;
}

bool PipeIo(HANDLE pipe, bool write, void* buffer, DWORD size,
            const std::atomic<bool>* cancel = nullptr, bool* sentCancel = nullptr) {
    OVERLAPPED overlapped{};
    overlapped.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!overlapped.hEvent) return false;
    auto* data = static_cast<unsigned char*>(buffer);
    bool success = true;
    while (size) {
        ResetEvent(overlapped.hEvent);
        DWORD done = 0;
        const BOOL ready = write ? WriteFile(pipe, data, size, &done, &overlapped)
                                 : ReadFile(pipe, data, size, &done, &overlapped);
        if (!ready && GetLastError() != ERROR_IO_PENDING) { success = false; break; }
        if (!ready) {
            for (;;) {
                const DWORD wait = WaitForSingleObject(overlapped.hEvent, 50);
                if (wait == WAIT_OBJECT_0) break;
                if (wait != WAIT_TIMEOUT) { success = false; break; }
                if (cancel && sentCancel && cancel->load() && !*sentCancel) {
                    DWORD command = kCancel;
                    *sentCancel = true;
                    if (!PipeIo(pipe, true, &command, sizeof(command))) { success = false; break; }
                }
            }
            if (!success) CancelIoEx(pipe, &overlapped);
            if (!GetOverlappedResult(pipe, &overlapped, &done, TRUE)) success = false;
        }
        if (!success || !done) { success = false; break; }
        data += done;
        size -= done;
    }
    CloseHandle(overlapped.hEvent);
    return success;
}
}

NtfsClient::~NtfsClient() { close(); }

void NtfsClient::close() {
    if (pipe_ != INVALID_HANDLE_VALUE) {
        CloseHandle(pipe_);
        pipe_ = INVALID_HANDLE_VALUE;
    }
    if (process_) {
        // EOF cancels any scan and ends the helper; no service is installed.
        CloseHandle(process_);
        process_ = nullptr;
    }
}

bool NtfsClient::connect(HWND owner, std::wstring& error) {
    if (process_ && WaitForSingleObject(process_, 0) == WAIT_TIMEOUT) return true;
    close();
    GUID guid{};
    if (FAILED(CoCreateGuid(&guid))) { error = L"Cannot create NTFS scanner connection."; return false; }
    wchar_t id[40]{};
    StringFromGUID2(guid, id, 40);
    const DWORD parentPid = GetCurrentProcessId();
    const std::wstring pipeName = L"\\\\.\\pipe\\67fm-ntfs-" + std::to_wstring(parentPid) + L"-" + id;
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
    DWORD needed = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &needed);
    std::vector<unsigned char> tokenData(needed);
    const bool gotUser = GetTokenInformation(token, TokenUser, tokenData.data(), needed, &needed) != FALSE;
    CloseHandle(token);
    LPWSTR sid = nullptr;
    if (!gotUser || !ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(tokenData.data())->User.Sid, &sid)) return false;
    const std::wstring sddl = L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;" + std::wstring(sid) + L")";
    LocalFree(sid);
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &descriptor, nullptr)) return false;
    SECURITY_ATTRIBUTES security{sizeof(security), descriptor, FALSE};
    pipe_ = CreateNamedPipeW(pipeName.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
        1, 65536, 65536, 0, &security);
    LocalFree(descriptor);
    if (pipe_ == INVALID_HANDLE_VALUE) { error = GetErrorText(L"Cannot create NTFS scanner pipe", GetLastError()); return false; }
    OVERLAPPED connection{};
    connection.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!connection.hEvent) { close(); return false; }
    const BOOL connected = ConnectNamedPipe(pipe_, &connection);
    const DWORD connectError = connected ? ERROR_SUCCESS : GetLastError();
    if (!connected && connectError != ERROR_IO_PENDING && connectError != ERROR_PIPE_CONNECTED) {
        CloseHandle(connection.hEvent); close(); return false;
    }
    const std::wstring exe = ExecutablePath();
    const std::wstring arguments = L"--ntfs-helper \"" + pipeName + L"\" " + std::to_wstring(parentPid);
    SHELLEXECUTEINFOW launch{sizeof(launch)};
    launch.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
    launch.hwnd = owner;
    launch.lpVerb = L"runas";
    launch.lpFile = exe.c_str();
    launch.lpParameters = arguments.c_str();
    launch.nShow = SW_HIDE;
    const bool launched = ShellExecuteExW(&launch) != FALSE;
    const DWORD launchError = launched ? ERROR_SUCCESS : GetLastError();
    bool ready = launched;
    if (launched) {
        process_ = launch.hProcess;
        if (!connected && connectError == ERROR_IO_PENDING) {
            HANDLE waits[] = {connection.hEvent, process_};
            ready = WaitForMultipleObjects(2, waits, FALSE, 30000) == WAIT_OBJECT_0;
        }
    }
    if (!connected && connectError == ERROR_IO_PENDING) {
        DWORD ignored = 0;
        if (!ready) CancelIoEx(pipe_, &connection);
        if (!GetOverlappedResult(pipe_, &connection, &ignored, TRUE)) ready = false;
    }
    CloseHandle(connection.hEvent);
    ULONG peer = 0;
    if (ready) ready = GetNamedPipeClientProcessId(pipe_, &peer) && peer == GetProcessId(process_);
    if (!ready) {
        error = GetErrorText(L"Cannot start administrator NTFS scanner", launched ? ERROR_ACCESS_DENIED : launchError);
        close();
    }
    return ready;
}

bool NtfsClient::scan(const std::wstring& folder, HWND owner, const std::atomic<bool>& cancel,
                       std::vector<NtfsFolderSize>& out, std::wstring& error) {
    out.clear();
    error.clear();
    if (cancel.load()) return false;
    if (!connect(owner, error)) {
        if (error.empty()) error = GetErrorText(L"Cannot initialize NTFS scanner", GetLastError());
        return false;
    }
    if (cancel.load()) return false;
    DWORD request[] = {kScan, static_cast<DWORD>(folder.size())};
    if (folder.empty() || folder.size() > kMaxText ||
        !PipeIo(pipe_, true, request, sizeof(request)) ||
        !PipeIo(pipe_, true, const_cast<wchar_t*>(folder.data()), request[1] * sizeof(wchar_t))) {
        error = L"Cannot send folder to NTFS scanner: " + folder;
        close(); return false;
    }
    bool sentCancel = false;
    const auto read = [&](void* data, DWORD size) { return PipeIo(pipe_, false, data, size, &cancel, &sentCancel); };
    Reply reply;
    if (!read(&reply, sizeof(reply)) || reply.status > 2 || reply.count > 1000000) {
        error = L"NTFS scanner disconnected: " + folder;
        close(); return false;
    }
    if (reply.status) {
        if (reply.count > kMaxText) { close(); return false; }
        error.resize(reply.count);
        if (!read(error.data(), reply.count * sizeof(wchar_t))) close();
        return false;
    }
    out.reserve(reply.count);
    for (DWORD i = 0; i < reply.count; ++i) {
        SizeReply item;
        if (!read(&item, sizeof(item)) || item.length > 255 || item.partial > 1) {
            error = L"Invalid reply from NTFS scanner."; close(); return false;
        }
        NtfsFolderSize result;
        result.bytes = item.bytes;
        result.partial = item.partial != 0;
        result.name.resize(item.length);
        if (!read(result.name.data(), item.length * sizeof(wchar_t))) {
            error = L"NTFS scanner disconnected."; close(); return false;
        }
        out.push_back(std::move(result));
    }
    return !cancel.load();
}

int RunNtfsHelper(const std::wstring& pipeName, DWORD parentPid) {
    const std::wstring prefix = L"\\\\.\\pipe\\67fm-ntfs-" + std::to_wstring(parentPid) + L"-";
    if (!parentPid || pipeName.size() > 200 || pipeName.compare(0, prefix.size(), prefix) != 0) return 1;
    HANDLE parent = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, parentPid);
    if (!parent) return 1;
    const std::wstring parentExe = ExecutablePath(parent);
    CloseHandle(parent);
    if (parentExe.empty() || _wcsicmp(parentExe.c_str(), ExecutablePath().c_str()) != 0) return 1;
    HANDLE pipe = CreateFileW(pipeName.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                              FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
    if (pipe == INVALID_HANDLE_VALUE) return 1;
    ULONG peer = 0;
    if (!GetNamedPipeServerProcessId(pipe, &peer) || peer != parentPid) { CloseHandle(pipe); return 1; }
    std::atomic<bool> cancel{false};
    std::thread worker;
    for (;;) {
        DWORD command = 0;
        if (!PipeIo(pipe, false, &command, sizeof(command))) break;
        if (command == kCancel) { cancel.store(true); continue; }
        if (command != kScan) break;
        DWORD length = 0;
        if (!PipeIo(pipe, false, &length, sizeof(length)) || !length || length > kMaxText) break;
        std::wstring folder(length, L'\0');
        if (!PipeIo(pipe, false, folder.data(), length * sizeof(wchar_t)) || folder.find(L'\0') != std::wstring::npos) break;
        if (worker.joinable()) worker.join();
        cancel.store(false);
        worker = std::thread([&, folder]() {
            std::vector<NtfsFolderSize> results;
            std::wstring error;
            bool ok = false;
            try { ok = ScanNtfsSizes(folder, cancel, results, error); }
            catch (const std::bad_alloc&) { error = L"Not enough memory to scan NTFS metadata: " + folder; }
            if (error.size() > kMaxText) error.resize(kMaxText);
            Reply reply;
            reply.status = cancel.load() ? 2 : ok ? 0 : 1;
            reply.count = static_cast<DWORD>(reply.status ? error.size() : results.size());
            if (!PipeIo(pipe, true, &reply, sizeof(reply))) return;
            if (reply.status) { PipeIo(pipe, true, error.data(), reply.count * sizeof(wchar_t)); return; }
            for (auto& result : results) {
                SizeReply item{result.bytes, result.partial ? 1u : 0u, static_cast<DWORD>(result.name.size())};
                if (!PipeIo(pipe, true, &item, sizeof(item)) ||
                    !PipeIo(pipe, true, result.name.data(), item.length * sizeof(wchar_t))) return;
            }
        });
    }
    cancel.store(true);
    // Disconnect releases any writer blocked by an exiting parent.
    CancelIoEx(pipe, nullptr);
    if (worker.joinable()) worker.join();
    CloseHandle(pipe);
    return 0;
}

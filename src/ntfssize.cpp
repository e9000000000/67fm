#include "ntfssize.h"
#include "util.h"
#include <winioctl.h>
#include <algorithm>
#include <cstring>
#include <limits>
#include <memory>

namespace {
constexpr uint64_t kRecordMask = 0x0000FFFFFFFFFFFFULL;
template<class T> T Read(const unsigned char* p) { T v; memcpy(&v, p, sizeof(v)); return v; }
struct Handle {
    HANDLE value = INVALID_HANDLE_VALUE;
    ~Handle() { if (value != INVALID_HANDLE_VALUE) CloseHandle(value); }
};
void AddParent(ntfs::Record& record, uint64_t parent, std::vector<ntfs::Link>& links) {
    if (!record.parent) record.parent = parent;
    else {
        links.push_back({parent, record.extra});
        record.extra = static_cast<uint32_t>(links.size() - 1);
    }
}
}

bool ntfs::DecodeRecord(std::span<unsigned char> data, Record& record, std::vector<Link>& links) {
    record = {};
    if (data.size() < 48) return false;
    if (memcmp(data.data(), "FILE", 4) != 0) {
        // Unused records can be zero-filled; an unknown nonzero signature is not a file.
        return Read<uint32_t>(data.data()) == 0;
    }
    if (!(Read<uint16_t>(data.data() + 22) & kLive)) return true;
    const auto usa = Read<uint16_t>(data.data() + 4);
    const auto count = Read<uint16_t>(data.data() + 6);
    if (data.size() % 512 || count != data.size() / 512 + 1 ||
        usa < 8 || static_cast<size_t>(usa) + count * 2 > 510) return false;
    const auto stamp = Read<uint16_t>(data.data() + usa);
    for (size_t i = 1; i < count; ++i) {
        const size_t end = i * 512 - 2;
        if (Read<uint16_t>(data.data() + end) != stamp) return false;
        memcpy(data.data() + end, data.data() + usa + i * 2, 2);
    }
    record.sequence = Read<uint16_t>(data.data() + 16);
    record.flags = Read<uint16_t>(data.data() + 22) & (kLive | kDirectory);
    record.base = Read<uint64_t>(data.data() + 32);
    const size_t used = Read<uint32_t>(data.data() + 24);
    size_t offset = Read<uint16_t>(data.data() + 20);
    if (used > data.size() || offset < 48 || offset >= used) return false;
    while (offset + 4 <= used) {
        const auto* attr = data.data() + offset;
        const uint32_t type = Read<uint32_t>(attr);
        if (type == 0xFFFFFFFF) return true;
        if (offset + 16 > used) return false;
        const size_t length = Read<uint32_t>(attr + 4);
        if (length < 24 || length % 8 || length > used - offset || attr[8] > 1) return false;
        const bool resident = attr[8] == 0;
        const unsigned char* value = nullptr;
        size_t valueLength = 0;
        if (resident) {
            valueLength = Read<uint32_t>(attr + 16);
            const size_t valueOffset = Read<uint16_t>(attr + 20);
            if (valueOffset < 24 || valueOffset > length || valueLength > length - valueOffset) return false;
            value = attr + valueOffset;
        } else if (length < 64) return false;
        if (type == 0x10 && resident) {
            if (valueLength < 36) return false;
            if (Read<uint32_t>(value + 32) & FILE_ATTRIBUTE_REPARSE_POINT) record.flags |= kReparse;
        } else if (type == 0xC0) {
            record.flags |= kReparse;
        } else if (type == 0x30 && resident) {
            if (valueLength < 66 || 66u + value[64] * 2u > valueLength || value[65] > 3) return false;
            // DOS-only names alias the long name and must not count a second time.
            if (value[65] != 2) AddParent(record, Read<uint64_t>(value), links);
        } else if (type == 0x80 && attr[9] == 0) {
            if (resident) {
                record.bytes = valueLength;
                record.flags |= kHasSize;
            } else if (Read<uint64_t>(attr + 16) == 0) {
                record.bytes = Read<uint64_t>(attr + 48);
                if (record.bytes > INT64_MAX) return false;
                record.flags |= kHasSize;
            }
        }
        offset += length;
    }
    return false;
}

bool ntfs::SumRecords(std::vector<Record>& records, std::vector<Link>& links,
                      const std::vector<uint64_t>& roots, const std::atomic<bool>& cancel,
                      std::vector<NtfsFolderSize>& out) {
    if (out.size() != roots.size()) return false;
    bool uncertain = false;
    const auto valid = [&](uint64_t ref) {
        const uint64_t index = ref & kRecordMask;
        return index < records.size() && (records[index].flags & kLive) &&
               records[index].sequence == static_cast<uint16_t>(ref >> 48);
    };
    // Extension records can hold the unnamed stream's size or additional hard links.
    for (size_t i = 0; i < records.size(); ++i) {
        if ((i & 4095) == 0 && cancel.load()) return false;
        auto& extension = records[i];
        if (!(extension.flags & kLive) || !extension.base) continue;
        if (!valid(extension.base) || (extension.base & kRecordMask) == i) { uncertain = true; continue; }
        auto& base = records[extension.base & kRecordMask];
        if (base.base) { uncertain = true; continue; }
        if (extension.flags & kHasSize) { base.bytes = extension.bytes; base.flags |= kHasSize; }
        base.flags |= extension.flags & kReparse;
        if (extension.parent) AddParent(base, extension.parent, links);
        uint32_t link = extension.extra;
        while (link != kNoLink) {
            const auto item = links[link];
            AddParent(base, item.parent, links);
            link = item.next;
        }
    }
    // Memoize directory ancestry so each parent chain is walked only once.
    std::vector<int> owner(records.size(), -1);
    for (size_t i = 0; i < roots.size(); ++i) {
        if (!valid(roots[i]) || !(records[roots[i] & kRecordMask].flags & kDirectory)) {
            out[i].partial = true;
        } else owner[roots[i] & kRecordMask] = static_cast<int>(i);
    }
    std::vector<size_t> chain;
    const auto resolve = [&](uint64_t parent) {
        chain.clear();
        int result = -2;
        for (;;) {
            if (!valid(parent)) { uncertain = true; break; }
            const size_t index = static_cast<size_t>(parent & kRecordMask);
            const auto& directory = records[index];
            if (!(directory.flags & kDirectory) || directory.base) { uncertain = true; break; }
            if (owner[index] != -1) {
                result = owner[index];
                if (result == -3) { uncertain = true; result = -2; }
                break;
            }
            if ((directory.flags & kReparse) || directory.parent == parent) break;
            owner[index] = -3;
            chain.push_back(index);
            parent = directory.parent;
        }
        for (size_t index : chain) owner[index] = result;
        return result;
    };
    for (size_t i = 16; i < records.size(); ++i) {
        if ((i & 4095) == 0 && cancel.load()) return false;
        const auto& record = records[i];
        if (!(record.flags & kLive) || record.base || !record.parent) continue;
        if ((record.flags & kDirectory) && !(record.flags & kReparse)) continue;
        const auto add = [&](uint64_t parent) {
            const int index = resolve(parent);
            if (index < 0) return;
            auto& total = out[index];
            if ((record.flags & kReparse) || !(record.flags & kHasSize)) total.partial = true;
            else if (record.bytes > UINT64_MAX - total.bytes) total.partial = true;
            else total.bytes += record.bytes;
        };
        add(record.parent);
        for (uint32_t link = record.extra; link != kNoLink; link = links[link].next) add(links[link].parent);
    }
    if (uncertain) for (auto& total : out) total.partial = true;
    return !cancel.load();
}

bool ScanNtfsSizes(const std::wstring& folder, const std::atomic<bool>& cancel,
                   std::vector<NtfsFolderSize>& out, std::wstring& error) {
    out.clear();
    const auto fail = [&](const std::wstring& message, DWORD code = GetLastError()) {
        error = GetErrorText(message + L": " + folder, code);
        return false;
    };
    if (folder.size() < 3 || folder[1] != L':' || folder[2] != L'\\')
        return fail(L"NTFS scan requires a local drive-letter path", ERROR_NOT_SUPPORTED);
    wchar_t volumePath[MAX_PATH]{};
    if (!GetVolumePathNameW(folder.c_str(), volumePath, MAX_PATH)) return fail(L"Cannot locate volume");
    if (wcslen(volumePath) != 3 || GetDriveTypeW(volumePath) == DRIVE_REMOTE)
        return fail(L"NTFS scan does not support network paths or mounted folders", ERROR_NOT_SUPPORTED);
    const std::wstring volumeName = std::wstring(L"\\\\.\\") + volumePath[0] + L":";
    Handle volume{CreateFileW(volumeName.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr)};
    if (volume.value == INVALID_HANDLE_VALUE) return fail(L"Cannot open NTFS volume (administrator access required)");
    struct VolumeInfo { NTFS_VOLUME_DATA_BUFFER data; NTFS_EXTENDED_VOLUME_DATA extra; } info{};
    DWORD returned = 0;
    if (!DeviceIoControl(volume.value, FSCTL_GET_NTFS_VOLUME_DATA, nullptr, 0,
                         &info, sizeof(info), &returned, nullptr)) return fail(L"Cannot read NTFS volume information");
    const auto& data = info.data;
    if (returned < sizeof(NTFS_VOLUME_DATA_BUFFER) + sizeof(NTFS_EXTENDED_VOLUME_DATA) ||
        info.extra.MajorVersion != 3 || info.extra.MinorVersion > 1 ||
        data.BytesPerFileRecordSegment < 512 || data.BytesPerFileRecordSegment > 65536 ||
        data.BytesPerFileRecordSegment % 512 ||
        (data.BytesPerFileRecordSegment & (data.BytesPerFileRecordSegment - 1)) ||
        !data.BytesPerCluster || data.BytesPerCluster > 2 * 1024 * 1024 ||
        data.TotalClusters.QuadPart <= 0 || data.MftValidDataLength.QuadPart <= 0)
        return fail(L"Unsupported NTFS record layout", ERROR_NOT_SUPPORTED);
    const uint64_t recordCount = static_cast<uint64_t>(data.MftValidDataLength.QuadPart) / data.BytesPerFileRecordSegment;
    // Bound allocation before reading untrusted volume metadata.
    if (recordCount > 32000000 || !recordCount) return fail(L"NTFS file table is too large", ERROR_NOT_ENOUGH_MEMORY);
    std::vector<uint64_t> roots;
    WIN32_FIND_DATAW found{};
    HANDLE find = FindFirstFileExW(JoinPath(folder, L"*").c_str(), FindExInfoBasic, &found,
                                  FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (find == INVALID_HANDLE_VALUE) return fail(L"Cannot list folder");
    do {
        if (!(found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
            (found.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ||
            wcscmp(found.cFileName, L".") == 0 || wcscmp(found.cFileName, L"..") == 0) continue;
        Handle child{CreateFileW(JoinPath(folder, found.cFileName).c_str(), FILE_READ_ATTRIBUTES,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr)};
        BY_HANDLE_FILE_INFORMATION file{};
        const bool known = child.value != INVALID_HANDLE_VALUE && GetFileInformationByHandle(child.value, &file);
        roots.push_back(known ? (static_cast<uint64_t>(file.nFileIndexHigh) << 32) | file.nFileIndexLow : UINT64_MAX);
        out.push_back({found.cFileName, 0, !known});
    } while (FindNextFileW(find, &found));
    const DWORD listError = GetLastError();
    FindClose(find);
    if (listError != ERROR_NO_MORE_FILES) return fail(L"Cannot finish listing folder", listError);
    if (out.empty()) return true;

    const std::wstring mftPath = std::wstring(volumePath) + L"$MFT";
    Handle mft{CreateFileW(mftPath.c_str(), FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr)};
    if (mft.value == INVALID_HANDLE_VALUE) return fail(L"Cannot open NTFS file table metadata");
    struct Extent { uint64_t start, end, lcn; };
    std::vector<Extent> extents;
    std::vector<unsigned char> mapping(64 * 1024);
    STARTING_VCN_INPUT_BUFFER start{};
    for (;;) {
        if (cancel.load()) return false;
        const BOOL ok = DeviceIoControl(mft.value, FSCTL_GET_RETRIEVAL_POINTERS, &start, sizeof(start),
            mapping.data(), static_cast<DWORD>(mapping.size()), &returned, nullptr);
        if (!ok && GetLastError() != ERROR_MORE_DATA) return fail(L"Cannot locate NTFS file table extents");
        const auto* runs = reinterpret_cast<const RETRIEVAL_POINTERS_BUFFER*>(mapping.data());
        if (returned < offsetof(RETRIEVAL_POINTERS_BUFFER, Extents) || !runs->ExtentCount ||
            runs->ExtentCount > (returned - offsetof(RETRIEVAL_POINTERS_BUFFER, Extents)) / sizeof(runs->Extents[0]))
            return fail(L"Invalid NTFS extent map", ERROR_INVALID_DATA);
        uint64_t vcn = static_cast<uint64_t>(runs->StartingVcn.QuadPart);
        for (DWORD i = 0; i < runs->ExtentCount; ++i) {
            const auto& run = runs->Extents[i];
            if (run.NextVcn.QuadPart <= static_cast<LONGLONG>(vcn) || run.Lcn.QuadPart < 0 ||
                run.Lcn.QuadPart >= data.TotalClusters.QuadPart || run.NextVcn.QuadPart > data.TotalClusters.QuadPart ||
                run.NextVcn.QuadPart - static_cast<LONGLONG>(vcn) > data.TotalClusters.QuadPart - run.Lcn.QuadPart ||
                (extents.empty() ? vcn != 0 : vcn != extents.back().end))
                return fail(L"Unsupported NTFS extent map", ERROR_INVALID_DATA);
            extents.push_back({vcn, static_cast<uint64_t>(run.NextVcn.QuadPart), static_cast<uint64_t>(run.Lcn.QuadPart)});
            vcn = static_cast<uint64_t>(run.NextVcn.QuadPart);
        }
        if (ok) break;
        start.StartingVcn.QuadPart = static_cast<LONGLONG>(vcn);
    }
    constexpr DWORD blockSize = 8 * 1024 * 1024;
    constexpr size_t queueDepth = 4;
    struct Block { uint64_t logical, physical; DWORD bytes; };
    std::vector<Block> blocks;
    uint64_t covered = 0;
    for (const auto& extent : extents) {
        const uint64_t logical = extent.start * data.BytesPerCluster;
        const uint64_t limit = std::min(extent.end * data.BytesPerCluster, static_cast<uint64_t>(data.MftValidDataLength.QuadPart));
        if (logical >= limit) break;
        if (logical % data.BytesPerFileRecordSegment || limit % data.BytesPerFileRecordSegment)
            return fail(L"Unsupported NTFS record alignment", ERROR_NOT_SUPPORTED);
        for (uint64_t offset = logical; offset < limit;) {
            const DWORD bytes = static_cast<DWORD>(std::min<uint64_t>(blockSize, limit - offset));
            blocks.push_back({offset, extent.lcn * data.BytesPerCluster + offset - logical, bytes});
            offset += bytes;
            covered += bytes;
        }
    }
    if (covered != static_cast<uint64_t>(data.MftValidDataLength.QuadPart))
        return fail(L"Incomplete NTFS extent map", ERROR_INVALID_DATA);
    // Four aligned reads in flight keep NVMe busy while the previous block is decoded.
    // Destruction cancels and drains every operation before releasing its buffer.
    struct ReadAhead {
        HANDLE file = INVALID_HANDLE_VALUE;
        unsigned char* buffer = nullptr;
        OVERLAPPED operations[queueDepth]{};
        bool pending[queueDepth]{};
        ~ReadAhead() {
            if (file != INVALID_HANDLE_VALUE) {
                CancelIoEx(file, nullptr);
                for (size_t i = 0; i < queueDepth; ++i) {
                    if (pending[i]) { DWORD ignored = 0; GetOverlappedResult(file, &operations[i], &ignored, TRUE); }
                }
                CloseHandle(file);
            }
            for (auto& operation : operations) if (operation.hEvent) CloseHandle(operation.hEvent);
            if (buffer) VirtualFree(buffer, 0, MEM_RELEASE);
        }
    } reads;
    reads.file = CreateFileW(volumeName.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                             nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED | FILE_FLAG_NO_BUFFERING, nullptr);
    if (reads.file == INVALID_HANDLE_VALUE) return fail(L"Cannot open NTFS metadata reader");
    reads.buffer = static_cast<unsigned char*>(VirtualAlloc(nullptr, blockSize * queueDepth, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (!reads.buffer) return fail(L"Cannot allocate NTFS read buffers", ERROR_NOT_ENOUGH_MEMORY);
    for (auto& operation : reads.operations) {
        operation.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!operation.hEvent) return fail(L"Cannot initialize NTFS reader");
    }
    const auto submit = [&](size_t index) {
        const size_t slot = index % queueDepth;
        const auto& block = blocks[index];
        auto& operation = reads.operations[slot];
        ResetEvent(operation.hEvent);
        operation.Offset = static_cast<DWORD>(block.physical);
        operation.OffsetHigh = static_cast<DWORD>(block.physical >> 32);
        const BOOL ok = ReadFile(reads.file, reads.buffer + slot * blockSize, block.bytes, nullptr, &operation);
        reads.pending[slot] = ok || GetLastError() == ERROR_IO_PENDING;
        return reads.pending[slot];
    };
    std::vector<ntfs::Record> records(static_cast<size_t>(recordCount));
    std::vector<ntfs::Link> links;
    bool partial = false;
    for (size_t i = 0; i < std::min(queueDepth, blocks.size()); ++i) {
        if (!submit(i)) return fail(L"Cannot start NTFS metadata read");
    }
    for (size_t i = 0; i < blocks.size(); ++i) {
        if (cancel.load()) return false;
        const size_t slot = i % queueDepth;
        const auto& block = blocks[i];
        for (;;) {
            const DWORD waited = WaitForSingleObject(reads.operations[slot].hEvent, 50);
            if (waited == WAIT_OBJECT_0) break;
            if (waited != WAIT_TIMEOUT) return fail(L"Cannot wait for NTFS metadata read");
            if (cancel.load()) return false;
        }
        DWORD read = 0;
        const bool ok = GetOverlappedResult(reads.file, &reads.operations[slot], &read, FALSE) != FALSE;
        reads.pending[slot] = false;
        if (!ok || read != block.bytes) return fail(L"Cannot finish NTFS metadata read");
        for (DWORD p = 0; p < block.bytes; p += data.BytesPerFileRecordSegment) {
            const size_t index = static_cast<size_t>((block.logical + p) / data.BytesPerFileRecordSegment);
            if (!ntfs::DecodeRecord({reads.buffer + slot * blockSize + p, data.BytesPerFileRecordSegment}, records[index], links)) {
                records[index] = {};
                partial = true;
            }
        }
        if (i + queueDepth < blocks.size() && !submit(i + queueDepth)) return fail(L"Cannot continue NTFS metadata read");
    }
    if (!ntfs::SumRecords(records, links, roots, cancel, out)) return false;
    if (partial) for (auto& item : out) item.partial = true;
    error.clear();
    return true;
}

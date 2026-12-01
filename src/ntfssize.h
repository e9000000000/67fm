#pragma once
#include <windows.h>
#include <atomic>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

struct NtfsFolderSize {
    std::wstring name;
    uint64_t bytes = 0;
    bool partial = false;
};

bool ScanNtfsSizes(const std::wstring& folder, const std::atomic<bool>& cancel,
                   std::vector<NtfsFolderSize>& out, std::wstring& error);

// Metadata decoder and aggregation are also exercised by the headless tests.
namespace ntfs {
constexpr uint32_t kNoLink = UINT32_MAX;
constexpr uint16_t kLive = 1, kDirectory = 2, kReparse = 4, kHasSize = 8;
struct Link { uint64_t parent; uint32_t next; };
struct Record {
    uint64_t parent = 0, bytes = 0, base = 0;
    uint32_t extra = kNoLink;
    uint16_t sequence = 0, flags = 0;
};
bool DecodeRecord(std::span<unsigned char> data, Record& record, std::vector<Link>& links);
bool SumRecords(std::vector<Record>& records, std::vector<Link>& links,
                const std::vector<uint64_t>& roots, const std::atomic<bool>& cancel,
                std::vector<NtfsFolderSize>& out);
}

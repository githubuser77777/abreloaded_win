// Using an .apk directly as the game source (see apk.cpp).
#pragma once

#include "common.h"

#include <functional>
#include <string>
#include <vector>

namespace abr::apk {

struct Entry {
    std::string name;
    u16 method = 0;  // 0 stored, 8 deflate
    u32 crc = 0;
    u64 csize = 0, usize = 0;
    u64 data_offset = 0;  // file offset of the entry's (compressed) data
};

struct Info {
    bool ok = false;
    u64 unpacked_bytes = 0;  // what unpack() writes
};

// Returns false to cancel.
using Progress = std::function<bool(u64 done, u64 total)>;

bool is_apk_path(const std::wstring& path);  // existing file with an .apk extension
bool list(const std::wstring& path, std::vector<Entry>& out, std::string& err);
const Entry* find(const std::vector<Entry>& entries, const std::string& name);
// Validates that the APK contains the ARM64 Angry Birds Reloaded game.
bool check(const std::wstring& path, Info& info, std::string& err);
// Reads one (small) entry into memory.
bool read_entry(const std::wstring& path, const std::string& name, std::vector<u8>& out, u64 max_bytes = 64ull << 20);

// Folder the APK is unpacked to inside the data dir.
std::wstring cache_dir(const std::wstring& data_dir, const std::wstring& apk);
bool is_unpacked(const std::wstring& data_dir, const std::wstring& apk);
// Unpacks the APK (once; reused while the APK file is unchanged) and returns its folder.
bool unpack(const std::wstring& apk, const std::wstring& data_dir, std::wstring& out_dir, std::string& err,
            const Progress& progress = {});

}  // namespace abr::apk

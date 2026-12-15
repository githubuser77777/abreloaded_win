// Reading the game straight from an .apk (a zip archive) so users don't have to extract it.
//
// The emulated game expects a real directory tree, so on first use the APK is unpacked into
// %LOCALAPPDATA%\abreloaded_win\games\<name>-<id> (Unity APKs store almost everything
// uncompressed, so this is mostly a file copy) and reused afterwards. Only what the wrapper
// needs is written: other ABIs' libraries and libAPKVISION.so (injected by repack sites,
// never loaded) are skipped. The launcher also reads entries in place for its artwork.
#include "apk.h"

#include <windows.h>
#include <zlib.h>

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <memory>

namespace abr::apk {

namespace {

namespace fsys = std::filesystem;

struct File {
    FILE* f = nullptr;
    explicit File(const std::wstring& p) : f(_wfopen(p.c_str(), L"rb")) {
        if (f) std::setvbuf(f, nullptr, _IOFBF, 1 << 16);
    }
    ~File() {
        if (f) std::fclose(f);
    }
    bool read_at(u64 off, void* buf, size_t n) {
        return _fseeki64(f, static_cast<s64>(off), SEEK_SET) == 0 && std::fread(buf, 1, n, f) == n;
    }
    u64 size() {
        _fseeki64(f, 0, SEEK_END);
        return static_cast<u64>(_ftelli64(f));
    }
};

u16 le16(const u8* p) { return static_cast<u16>(p[0] | (p[1] << 8)); }
u32 le32(const u8* p) { return le16(p) | (static_cast<u32>(le16(p + 2)) << 16); }
u64 le64(const u8* p) { return le32(p) | (static_cast<u64>(le32(p + 4)) << 32); }

bool safe_name(const std::string& n) {
    if (n.empty() || n[0] == '/' || n[0] == '\\' || n.find(':') != std::string::npos) return false;
    size_t pos = 0;
    while (pos <= n.size()) {
        size_t end = n.find_first_of("/\\", pos);
        if (end == std::string::npos) end = n.size();
        if (n.compare(pos, end - pos, "..") == 0 && end - pos == 2) return false;
        pos = end + 1;
    }
    return true;
}

bool wanted(const std::string& n) {
    if (n.rfind("lib/", 0) == 0) {
        if (n.rfind("lib/arm64-v8a/", 0) != 0) return false;  // other ABIs are never used
        if (n.find("libAPKVISION") != std::string::npos) return false;
    }
    return !n.empty() && n.back() != '/';
}

const char* kMarker = ".abreloaded_apk";

std::wstring from_utf8(const std::string& s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

std::string to_utf8(const std::wstring& w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

std::wstring marker_text(const std::wstring& apk) {
    WIN32_FILE_ATTRIBUTE_DATA a{};
    GetFileAttributesExW(apk.c_str(), GetFileExInfoStandard, &a);
    wchar_t buf[128];
    std::swprintf(buf, 128, L"%lu:%lu:%lu:%lu", a.nFileSizeHigh, a.nFileSizeLow, a.ftLastWriteTime.dwHighDateTime,
                  a.ftLastWriteTime.dwLowDateTime);
    return buf;
}

}  // namespace

bool is_apk_path(const std::wstring& p) {
    if (p.size() < 4) return false;
    std::wstring ext = p.substr(p.size() - 4);
    std::transform(ext.begin(), ext.end(), ext.begin(), [](wchar_t c) { return static_cast<wchar_t>(towlower(c)); });
    DWORD attr = GetFileAttributesW(p.c_str());
    return ext == L".apk" && attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY);
}

bool list(const std::wstring& path, std::vector<Entry>& out, std::string& err) {
    out.clear();
    File f(path);
    if (!f.f) {
        err = "cannot open the file";
        return false;
    }
    const u64 size = f.size();
    if (size < 22) {
        err = "not a zip/APK file";
        return false;
    }
    // End of central directory: last 22 bytes + up to 64 KiB of comment.
    const u64 tail = std::min<u64>(size, 22 + 65535 + 20);
    std::vector<u8> t(static_cast<size_t>(tail));
    if (!f.read_at(size - tail, t.data(), t.size())) {
        err = "read error";
        return false;
    }
    s64 eocd = -1;
    for (s64 i = static_cast<s64>(t.size()) - 22; i >= 0; i--)
        if (le32(&t[i]) == 0x06054b50) {
            eocd = i;
            break;
        }
    if (eocd < 0) {
        err = "not a zip/APK file";
        return false;
    }
    u64 count = le16(&t[eocd + 10]), cd_size = le32(&t[eocd + 12]), cd_off = le32(&t[eocd + 16]);
    if (eocd >= 20 && le32(&t[eocd - 20]) == 0x07064b50) {  // ZIP64 locator
        u8 z[56];
        u64 z64 = le64(&t[eocd - 12]);
        if (!f.read_at(z64, z, sizeof z) || le32(z) != 0x06064b50) {
            err = "bad ZIP64 directory";
            return false;
        }
        count = le64(z + 32);
        cd_size = le64(z + 40);
        cd_off = le64(z + 48);
    }
    if (cd_off + cd_size > size || cd_size > (1ull << 30)) {
        err = "corrupt zip directory";
        return false;
    }
    std::vector<u8> cd(static_cast<size_t>(cd_size));
    if (!f.read_at(cd_off, cd.data(), cd.size())) {
        err = "read error";
        return false;
    }
    size_t q = 0;
    for (u64 i = 0; i < count; i++) {
        if (q + 46 > cd.size() || le32(&cd[q]) != 0x02014b50) {
            err = "corrupt zip directory";
            return false;
        }
        const u8* h = &cd[q];
        Entry e;
        e.method = le16(h + 10);
        e.crc = le32(h + 16);
        e.csize = le32(h + 20);
        e.usize = le32(h + 24);
        u16 nlen = le16(h + 28), xlen = le16(h + 30), clen = le16(h + 32);
        u64 local = le32(h + 42);
        if (q + 46 + nlen + xlen + clen > cd.size()) {
            err = "corrupt zip directory";
            return false;
        }
        e.name.assign(reinterpret_cast<const char*>(h + 46), nlen);
        // ZIP64 extra field: values present only for fields that were saturated.
        for (size_t x = 46 + nlen; x + 4 <= 46u + nlen + xlen;) {
            u16 id = le16(h + x), len = le16(h + x + 2);
            if (id == 1) {
                size_t v = x + 4;
                if (e.usize == 0xffffffff && v + 8 <= x + 4 + len) e.usize = le64(h + v), v += 8;
                if (e.csize == 0xffffffff && v + 8 <= x + 4 + len) e.csize = le64(h + v), v += 8;
                if (local == 0xffffffff && v + 8 <= x + 4 + len) local = le64(h + v);
            }
            x += 4 + len;
        }
        u8 lh[30];
        if (!f.read_at(local, lh, sizeof lh) || le32(lh) != 0x04034b50) {
            err = "corrupt zip entry " + e.name;
            return false;
        }
        e.data_offset = local + 30 + le16(lh + 26) + le16(lh + 28);
        if (e.data_offset + e.csize > size) {
            err = "truncated zip entry " + e.name;
            return false;
        }
        out.push_back(std::move(e));
        q += 46 + nlen + xlen + clen;
    }
    return true;
}

const Entry* find(const std::vector<Entry>& entries, const std::string& name) {
    for (const Entry& e : entries)
        if (e.name == name) return &e;
    return nullptr;
}

bool check(const std::wstring& path, Info& info, std::string& err) {
    info = {};
    std::vector<Entry> entries;
    if (!list(path, entries, err)) return false;
    bool nested_apk = false;
    for (const Entry& e : entries) {
        if (wanted(e.name)) info.unpacked_bytes += e.usize;
        if (e.name.size() > 4 && e.name.compare(e.name.size() - 4, 4, ".apk") == 0) nested_apk = true;
    }
    if (!find(entries, "lib/arm64-v8a/libunity.so") || !find(entries, "assets/bin/Data/data.unity3d")) {
        err = nested_apk ? "this looks like an XAPK/APKS bundle: open it as a zip and pick the main .apk inside"
                         : "not an Angry Birds Reloaded ARM64 APK (lib/arm64-v8a/libunity.so or assets/bin/Data missing)";
        return false;
    }
    info.ok = true;
    return true;
}

bool read_entry(const std::wstring& path, const std::string& name, std::vector<u8>& out, u64 max_bytes) {
    std::vector<Entry> entries;
    std::string err;
    if (!list(path, entries, err)) return false;
    const Entry* e = find(entries, name);
    if (!e || e->usize > max_bytes) return false;
    File f(path);
    if (!f.f) return false;
    std::vector<u8> c(static_cast<size_t>(e->csize));
    if (!f.read_at(e->data_offset, c.data(), c.size())) return false;
    if (e->method == 0) {
        out = std::move(c);
        return true;
    }
    if (e->method != 8) return false;
    out.resize(static_cast<size_t>(e->usize));
    z_stream zs{};
    if (inflateInit2(&zs, -MAX_WBITS) != Z_OK) return false;
    zs.next_in = c.data();
    zs.avail_in = static_cast<uInt>(c.size());
    zs.next_out = out.data();
    zs.avail_out = static_cast<uInt>(out.size());
    int r = inflate(&zs, Z_FINISH);
    inflateEnd(&zs);
    return r == Z_STREAM_END && zs.total_out == out.size();
}

std::wstring cache_dir(const std::wstring& data_dir, const std::wstring& apk) {
    std::wstring stem = fsys::path(apk).stem().wstring();
    for (wchar_t& c : stem)
        if (!(iswalnum(c) || c == L'-' || c == L'_' || c == L'.')) c = L'_';
    if (stem.size() > 60) stem.resize(60);
    u32 h = 2166136261u;  // FNV-1a over the identity used for the marker
    for (wchar_t c : marker_text(apk) + fsys::absolute(apk).wstring()) h = (h ^ static_cast<u32>(c)) * 16777619u;
    wchar_t id[16];
    std::swprintf(id, 16, L"%08x", h);
    return data_dir + L"\\games\\" + stem + L"-" + id;
}

bool is_unpacked(const std::wstring& data_dir, const std::wstring& apk) {
    std::wstring dir = cache_dir(data_dir, apk);
    FILE* f = _wfopen((dir + L"\\" + from_utf8(kMarker)).c_str(), L"rb");
    if (!f) return false;
    wchar_t buf[128] = {};
    bool ok = std::fgetws(buf, 128, f) != nullptr && marker_text(apk) == buf;
    std::fclose(f);
    return ok;
}

bool unpack(const std::wstring& apk, const std::wstring& data_dir, std::wstring& out_dir, std::string& err,
            const Progress& progress) {
    out_dir = cache_dir(data_dir, apk);
    if (is_unpacked(data_dir, apk)) return true;

    std::vector<Entry> entries;
    if (!list(apk, entries, err)) return false;
    Info info;
    if (!check(apk, info, err)) return false;

    std::error_code ec;
    const fsys::path final_dir(out_dir), tmp_dir(out_dir + L".partial");
    fsys::create_directories(final_dir.parent_path(), ec);
    ULARGE_INTEGER free{};
    if (GetDiskFreeSpaceExW(final_dir.parent_path().c_str(), &free, nullptr, nullptr) &&
        free.QuadPart < info.unpacked_bytes + (256ull << 20)) {
        char buf[160];
        std::snprintf(buf, sizeof buf, "not enough disk space: unpacking needs %.1f GB", info.unpacked_bytes / 1e9);
        err = buf;
        return false;
    }
    fsys::remove_all(tmp_dir, ec);
    fsys::remove_all(final_dir, ec);
    fsys::create_directories(tmp_dir, ec);

    File in(apk);
    if (!in.f) {
        err = "cannot open the APK";
        return false;
    }
    std::vector<u8> cbuf(1 << 20), ubuf(1 << 20);
    u64 done = 0;
    auto fail = [&](const std::string& why) {
        err = why;
        fsys::remove_all(tmp_dir, ec);
        return false;
    };
    for (const Entry& e : entries) {
        if (!wanted(e.name)) continue;
        if (!safe_name(e.name)) return fail("unsafe path in APK: " + e.name);
        if (e.method != 0 && e.method != 8) return fail("unsupported compression in " + e.name);
        fsys::path dst = tmp_dir / from_utf8(e.name);
        fsys::create_directories(dst.parent_path(), ec);
        FILE* out = _wfopen(dst.c_str(), L"wb");
        if (!out) return fail("cannot write " + to_utf8(dst.wstring()));
        std::unique_ptr<FILE, int (*)(FILE*)> guard(out, &std::fclose);
        std::setvbuf(out, nullptr, _IOFBF, 1 << 20);
        if (_fseeki64(in.f, static_cast<s64>(e.data_offset), SEEK_SET) != 0) return fail("read error");
        uLong crc = crc32(0, nullptr, 0);
        u64 left = e.csize, written = 0;
        z_stream zs{};
        if (e.method == 8 && inflateInit2(&zs, -MAX_WBITS) != Z_OK) return fail("zlib error");
        bool ended = e.method == 0;
        while (left > 0 || (!ended && e.method == 8)) {
            size_t n = static_cast<size_t>(std::min<u64>(left, cbuf.size()));
            if (n && std::fread(cbuf.data(), 1, n, in.f) != n) {
                if (e.method == 8) inflateEnd(&zs);
                return fail("read error in " + e.name);
            }
            left -= n;
            if (e.method == 0) {
                crc = crc32(crc, cbuf.data(), static_cast<uInt>(n));
                if (std::fwrite(cbuf.data(), 1, n, out) != n) return fail("write error (disk full?)");
                written += n;
                done += n;
            } else {
                zs.next_in = cbuf.data();
                zs.avail_in = static_cast<uInt>(n);
                do {
                    zs.next_out = ubuf.data();
                    zs.avail_out = static_cast<uInt>(ubuf.size());
                    int r = inflate(&zs, Z_NO_FLUSH);
                    if (r != Z_OK && r != Z_STREAM_END && r != Z_BUF_ERROR) {
                        inflateEnd(&zs);
                        return fail("corrupt data in " + e.name);
                    }
                    size_t got = ubuf.size() - zs.avail_out;
                    crc = crc32(crc, ubuf.data(), static_cast<uInt>(got));
                    if (got && std::fwrite(ubuf.data(), 1, got, out) != got) {
                        inflateEnd(&zs);
                        return fail("write error (disk full?)");
                    }
                    written += got;
                    done += got;
                    if (r == Z_STREAM_END) ended = true;
                } while (zs.avail_out == 0 && !ended);
                if (n == 0 && !ended) {
                    inflateEnd(&zs);
                    return fail("truncated data in " + e.name);
                }
            }
            if (progress && !progress(done, info.unpacked_bytes)) {
                if (e.method == 8) inflateEnd(&zs);
                return fail("cancelled");
            }
        }
        if (e.method == 8) inflateEnd(&zs);
        if (written != e.usize || crc != e.crc) return fail("checksum mismatch in " + e.name + " (damaged APK?)");
    }
    FILE* m = _wfopen((tmp_dir / kMarker).c_str(), L"wb");
    if (!m) return fail("cannot write the completion marker");
    std::fputws(marker_text(apk).c_str(), m);
    std::fclose(m);
    fsys::rename(tmp_dir, final_dir, ec);
    if (ec) return fail("cannot finish unpacking: " + ec.message());
    // Keep only the most recently used unpacked game; each copy is about 1 GB.
    for (const auto& d : fsys::directory_iterator(final_dir.parent_path(), ec))
        if (d.is_directory() && d.path() != final_dir) fsys::remove_all(d.path(), ec);
    return true;
}

}  // namespace abr::apk

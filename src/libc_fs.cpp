// libc: file descriptors, paths, directories, pipes, poll/select, /proc emulation.
#define _CRT_RAND_S
#include <stdlib.h>

#include "bionic.h"
#include "elf.h"
#include "memory.h"

#include <windows.h>
#include <shlwapi.h>

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <vector>

namespace abr {

std::wstring widen(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}
std::string narrow_w(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

std::vector<elf::Module*>& loaded_modules();

// =============================================================================
// Paths
namespace paths {
namespace {
std::string g_game, g_data, g_pkg, g_cwd = "/";
std::vector<std::pair<std::string, std::string>> g_map;  // guest prefix -> host dir
std::mutex g_cwd_mutex;

std::string normalize(const std::string& in) {
    std::string p = in;
    if (p.empty() || p[0] != '/') {
        std::lock_guard lk(g_cwd_mutex);
        p = g_cwd + (g_cwd.back() == '/' ? "" : "/") + p;
    }
    std::vector<std::string> parts;
    size_t i = 0;
    while (i < p.size()) {
        size_t j = p.find('/', i);
        if (j == std::string::npos) j = p.size();
        std::string seg = p.substr(i, j - i);
        if (seg == "..") {
            if (!parts.empty()) parts.pop_back();
        } else if (!seg.empty() && seg != ".") {
            parts.push_back(seg);
        }
        i = j + 1;
    }
    std::string out;
    for (auto& s : parts) out += "/" + s;
    return out.empty() ? "/" : out;
}
}  // namespace

void init(const std::string& game_dir, const std::string& data_dir, const std::string& package) {
    g_game = game_dir;
    g_data = data_dir;
    g_pkg = package;
    auto host = [&](const char* sub) { return g_data + "\\" + sub; };
    for (const char* d : {"internal", "internal\\files", "internal\\cache", "internal\\shared_prefs", "external",
                          "external\\files", "external\\cache", "obb", "sdcard", "tmp", "rootfs"})
        CreateDirectoryW(widen(host(d)).c_str(), nullptr);
    g_map = {
        {apk_path(), g_game},
        {"/data/app/" + g_pkg + "-1/lib/arm64", g_game + "\\lib\\arm64-v8a"},
        {"/data/app/" + g_pkg + "-1", g_game},
        {"/data/data/" + g_pkg, host("internal")},
        {"/data/user/0/" + g_pkg, host("internal")},
        {"/storage/emulated/0/Android/data/" + g_pkg, host("external")},
        {"/sdcard/Android/data/" + g_pkg, host("external")},
        {"/storage/emulated/0/Android/obb/" + g_pkg, host("obb")},
        {"/storage/emulated/0", host("sdcard")},
        {"/sdcard", host("sdcard")},
        {"/data/local/tmp", host("tmp")},
        {"/tmp", host("tmp")},
    };
    std::sort(g_map.begin(), g_map.end(), [](auto& a, auto& b) { return a.first.size() > b.first.size(); });
    // Unity resolves "assets/bin/Data/..." relative to the working directory.
    g_cwd = apk_path();
}

const std::string& game_dir() { return g_game; }
const std::string& data_dir() { return g_data; }
const std::string& package() { return g_pkg; }
std::string files_dir() { return "/data/user/0/" + g_pkg + "/files"; }
std::string cache_dir() { return "/data/user/0/" + g_pkg + "/cache"; }
std::string external_files_dir() { return "/storage/emulated/0/Android/data/" + g_pkg + "/files"; }
std::string apk_path() { return "/data/app/" + g_pkg + "-1/base.apk"; }
std::string obb_dir() { return "/storage/emulated/0/Android/obb/" + g_pkg; }

std::string guest_cwd() {
    std::lock_guard lk(g_cwd_mutex);
    return g_cwd;
}
void set_guest_cwd(const std::string& p) {
    std::string n = normalize(p);
    std::lock_guard lk(g_cwd_mutex);
    g_cwd = n;
}

std::string guest_normalize(const std::string& p) { return normalize(p); }

std::string to_host(const std::string& guest) {
    std::string n = normalize(guest);
    for (auto& [pre, host] : g_map) {
        if (n == pre) return host;
        if (n.size() > pre.size() && n.compare(0, pre.size(), pre) == 0 && n[pre.size()] == '/') {
            std::string rest = n.substr(pre.size());
            std::replace(rest.begin(), rest.end(), '/', '\\');
            return host + rest;
        }
    }
    std::string rest = n;
    std::replace(rest.begin(), rest.end(), '/', '\\');
    return g_data + "\\rootfs" + rest;
}

bool is_readonly_host(const std::string& host) {
    return host.size() >= g_game.size() && _strnicmp(host.c_str(), g_game.c_str(), g_game.size()) == 0;
}

int cpu_count() {
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    return std::clamp<int>(static_cast<int>(si.dwNumberOfProcessors), 1, 8);
}

bool virtual_file(const std::string& guest, std::string& out) {
    std::string n = normalize(guest);
    char buf[512];
    if (n == "/proc/cpuinfo") {
        out.clear();
        for (int i = 0; i < cpu_count(); i++) {
            std::snprintf(buf, sizeof buf,
                          "processor\t: %d\nBogoMIPS\t: 38.40\nFeatures\t: fp asimd evtstrm aes pmull sha1 sha2 crc32 cpuid\n"
                          "CPU implementer\t: 0x41\nCPU architecture: 8\nCPU variant\t: 0x0\nCPU part\t: 0xd08\nCPU revision\t: 3\n\n", i);
            out += buf;
        }
        out += "Hardware\t: abreloaded_win\n";
        return true;
    }
    if (n == "/sys/devices/system/cpu/possible" || n == "/sys/devices/system/cpu/present" ||
        n == "/sys/devices/system/cpu/online") {
        std::snprintf(buf, sizeof buf, "0-%d\n", cpu_count() - 1);
        out = buf;
        return true;
    }
    if (n.rfind("/sys/devices/system/cpu/cpu", 0) == 0 && n.find("/cpufreq/") != std::string::npos) {
        out = n.find("min") != std::string::npos ? "300000\n" : "3000000\n";
        return true;
    }
    if (n == "/proc/self/cmdline" || n.rfind("/proc/", 0) == 0 && n.find("/cmdline") != std::string::npos) {
        out = g_pkg;
        out.push_back('\0');
        return true;
    }
    if (n == "/proc/meminfo") {
        MEMORYSTATUSEX ms{sizeof ms};
        GlobalMemoryStatusEx(&ms);
        std::snprintf(buf, sizeof buf, "MemTotal:       %llu kB\nMemFree:        %llu kB\nMemAvailable:   %llu kB\n",
                      ms.ullTotalPhys / 1024, ms.ullAvailPhys / 1024, ms.ullAvailPhys / 1024);
        out = buf;
        return true;
    }
    if (n == "/proc/self/status" || n.rfind("/proc/self/task/", 0) == 0 && n.find("/status") != std::string::npos) {
        std::snprintf(buf, sizeof buf, "Name:\t%s\nState:\tR (running)\nTgid:\t%d\nPid:\t%d\nPPid:\t1\nTracerPid:\t0\nVmRSS:\t   200000 kB\nThreads:\t32\n",
                      "UnityMain", cpu::main_tid(), cpu::main_tid());
        out = buf;
        return true;
    }
    if (n == "/proc/self/stat" || n == "/proc/self/statm") {
        std::snprintf(buf, sizeof buf, "%d (%s) R 1 %d %d 0 -1 0 0 0 0 0 0 0 0 0 20 0 32 0 0 0 0\n", cpu::main_tid(),
                      g_pkg.c_str(), cpu::main_tid(), cpu::main_tid());
        out = buf;
        return true;
    }
    if (n == "/proc/self/maps") {
        out.clear();
        for (elf::Module* m : loaded_modules()) {
            std::string gp = "/data/app/" + g_pkg + "-1/lib/arm64/" + m->name;
            std::snprintf(buf, sizeof buf, "%llx-%llx r-xp 00000000 fd:00 1 %s\n", (unsigned long long)m->base,
                          (unsigned long long)m->text_hi, gp.c_str());
            out += buf;
            std::snprintf(buf, sizeof buf, "%llx-%llx rw-p 00000000 fd:00 1 %s\n", (unsigned long long)m->text_hi,
                          (unsigned long long)(m->base + m->size), gp.c_str());
            out += buf;
        }
        return true;
    }
    if (n == "/proc/sys/kernel/random/boot_id") {
        out = "6b2a5e2c-0000-4000-8000-abreloaded00\n";
        return true;
    }
    if (n == "/proc/version") {
        out = "Linux version 5.10.0-android (abreloaded_win)\n";
        return true;
    }
    return false;
}

}  // namespace paths

std::string paths_guest_normalize(const std::string& p) { return paths::guest_normalize(p); }
int paths_cpu_count() { return paths::cpu_count(); }

// =============================================================================
// File descriptor table
namespace {

constexpr int O_ACCMODE_ = 3, O_WRONLY_ = 1, O_RDWR_ = 2, O_CREAT_ = 0x40, O_EXCL_ = 0x80, O_TRUNC_ = 0x200,
              O_APPEND_ = 0x400, O_NONBLOCK_ = 0x800, O_DIRECTORY_ = 0x4000;

struct PipeBuf {
    std::mutex m;
    std::deque<u8> data;
    bool write_closed = false;
    bool read_closed = false;
};

struct Fd {
    enum Kind { File, Dir, Pipe, Std, Virtual, Null } kind = File;
    HANDLE h = INVALID_HANDLE_VALUE;
    s64 pos = 0;
    int flags = 0;
    std::string guest_path, host_path;
    std::shared_ptr<PipeBuf> pipe;
    bool pipe_writer = false;
    std::string vdata;
    int std_no = 0;
    std::mutex m;
    ~Fd() {
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
        if (pipe) {
            std::lock_guard lk(pipe->m);
            if (pipe_writer) pipe->write_closed = true;
            else pipe->read_closed = true;
        }
    }
};

std::mutex g_fd_mutex;
std::vector<std::shared_ptr<Fd>> g_fds;
std::mutex g_io_mutex;
std::condition_variable g_io_cv;  // signalled on pipe activity

void io_notify() { g_io_cv.notify_all(); }

std::shared_ptr<Fd> get_fd(int fd) {
    std::lock_guard lk(g_fd_mutex);
    if (fd < 0 || fd >= static_cast<int>(g_fds.size())) return nullptr;
    return g_fds[fd];
}

int alloc_fd(std::shared_ptr<Fd> f, int min_fd = 0) {
    std::lock_guard lk(g_fd_mutex);
    for (int i = std::max(min_fd, 3); i < 65536; i++) {
        if (i >= static_cast<int>(g_fds.size())) g_fds.resize(i + 1);
        if (!g_fds[i]) {
            g_fds[i] = std::move(f);
            return i;
        }
    }
    return -G_EMFILE;
}

int map_win_error(DWORD e) {
    switch (e) {
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND:
    case ERROR_INVALID_NAME:
    case ERROR_BAD_NETPATH: return G_ENOENT;
    case ERROR_ACCESS_DENIED:
    case ERROR_SHARING_VIOLATION:
    case ERROR_LOCK_VIOLATION: return G_EACCES;
    case ERROR_FILE_EXISTS:
    case ERROR_ALREADY_EXISTS: return G_EEXIST;
    case ERROR_DIR_NOT_EMPTY: return G_ENOTEMPTY;
    case ERROR_DISK_FULL: return G_ENOSPC;
    case ERROR_DIRECTORY: return G_ENOTDIR;
    default: return G_EIO;
    }
}

// Guest struct stat (arm64 bionic, 128 bytes).
struct GStat {
    u64 dev, ino;
    u32 mode, nlink, uid, gid;
    u64 rdev, pad1;
    s64 size;
    s32 blksize, pad2;
    s64 blocks;
    s64 atime, atime_ns, mtime, mtime_ns, ctime, ctime_ns;
    u32 unused4, unused5;
};
static_assert(sizeof(GStat) == 128);

s64 filetime_to_unix(const FILETIME& ft, s64* ns) {
    u64 t = (static_cast<u64>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
    t -= 116444736000000000ull;
    *ns = static_cast<s64>((t % 10000000ull) * 100);
    return static_cast<s64>(t / 10000000ull);
}

void fill_stat(GStat* st, bool dir, u64 size, const FILETIME& wt, u64 ino) {
    std::memset(st, 0, sizeof *st);
    st->dev = 0xfd00;
    st->ino = ino;
    st->mode = dir ? 040771 : 0100660;
    st->nlink = 1;
    st->uid = st->gid = 10100;
    st->size = static_cast<s64>(size);
    st->blksize = 4096;
    st->blocks = static_cast<s64>((size + 511) / 512);
    s64 ns;
    s64 t = filetime_to_unix(wt, &ns);
    st->atime = st->mtime = st->ctime = t;
    st->atime_ns = st->mtime_ns = st->ctime_ns = ns;
}

u64 path_ino(const std::string& p) {
    u64 h = 1469598103934665603ull;
    for (char c : p) h = (h ^ static_cast<u8>(tolower(c))) * 1099511628211ull;
    return h & 0x7fffffffffffull;
}

int stat_host(const std::string& host, GStat* st) {
    WIN32_FILE_ATTRIBUTE_DATA a;
    if (!GetFileAttributesExW(widen(host).c_str(), GetFileExInfoStandard, &a)) return -map_win_error(GetLastError());
    u64 size = (static_cast<u64>(a.nFileSizeHigh) << 32) | a.nFileSizeLow;
    fill_stat(st, (a.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0, size, a.ftLastWriteTime, path_ino(host));
    return 0;
}

int stat_guest_impl(const std::string& gpath, GStat* st) {
    std::string v;
    if (paths::virtual_file(gpath, v)) {
        FILETIME ft{};
        GetSystemTimeAsFileTime(&ft);
        fill_stat(st, false, 0, ft, path_ino(gpath));
        st->mode = 0100444;
        return 0;
    }
    std::string n = paths::guest_normalize(gpath);
    if (n == "/proc" || n == "/proc/self" || n == "/sys" || n == "/system" || n == "/data" || n == "/" ||
        n == "/storage" || n == "/storage/emulated" || n == "/data/app" || n == "/data/user/0" || n == "/data/data") {
        FILETIME ft{};
        fill_stat(st, true, 4096, ft, path_ino(n));
        return 0;
    }
    return stat_host(paths::to_host(gpath), st);
}

int stat_guest(const std::string& gpath, GStat* st) {
    int r = stat_guest_impl(gpath, st);
    ABR_TRACE("io", "[io] stat %s -> %d\n", gpath.c_str(), r);
    return r;
}

// ---- open/close/read/write ------------------------------------------------------
int do_open_impl(const std::string& gpath, int flags);
int do_open(const std::string& gpath, int flags) {
    int r = do_open_impl(gpath, flags);
    if (r < 0) ABR_TRACE("io", "[io] open %s flags %x -> errno %d\n", gpath.c_str(), flags, -r);
    return r;
}
int do_open_impl(const std::string& gpath, int flags) {
    auto f = std::make_shared<Fd>();
    f->guest_path = paths::guest_normalize(gpath);
    f->flags = flags;
    std::string v;
    if (paths::virtual_file(gpath, v)) {
        f->kind = Fd::Virtual;
        f->vdata = std::move(v);
        return alloc_fd(f);
    }
    if (f->guest_path == "/dev/null" || f->guest_path == "/dev/zero" || f->guest_path == "/dev/urandom" ||
        f->guest_path == "/dev/random") {
        f->kind = Fd::Null;
        return alloc_fd(f);
    }
    std::string host = paths::to_host(gpath);
    f->host_path = host;
    std::wstring w = widen(host);
    DWORD attrs = GetFileAttributesW(w.c_str());
    const int acc = flags & O_ACCMODE_;
    const bool want_write = acc == O_WRONLY_ || acc == O_RDWR_ || (flags & (O_CREAT_ | O_TRUNC_));
    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY)) {
        if (want_write && acc != 0) return -G_EISDIR;
        f->kind = Fd::Dir;
        return alloc_fd(f);
    }
    if (flags & O_DIRECTORY_) return attrs == INVALID_FILE_ATTRIBUTES ? -G_ENOENT : -G_ENOTDIR;
    if (want_write && paths::is_readonly_host(host)) {
        if (attrs == INVALID_FILE_ATTRIBUTES) return -G_ENOENT;
        if (acc != 0 || (flags & (O_TRUNC_ | O_CREAT_ | O_EXCL_)) == O_TRUNC_) return -G_EACCES;
    }
    DWORD access = acc == O_WRONLY_ ? GENERIC_WRITE : acc == O_RDWR_ ? (GENERIC_READ | GENERIC_WRITE) : GENERIC_READ;
    DWORD disp;
    if ((flags & O_CREAT_) && (flags & O_EXCL_)) disp = CREATE_NEW;
    else if ((flags & O_CREAT_) && (flags & O_TRUNC_)) disp = CREATE_ALWAYS;
    else if (flags & O_CREAT_) disp = OPEN_ALWAYS;
    else if (flags & O_TRUNC_) disp = TRUNCATE_EXISTING;
    else disp = OPEN_EXISTING;
    if (paths::is_readonly_host(host)) {
        access = GENERIC_READ;
        disp = OPEN_EXISTING;
    }
    HANDLE h = CreateFileW(w.c_str(), access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, disp,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return -map_win_error(GetLastError());
    f->h = h;
    f->kind = Fd::File;
    ABR_TRACE("io", "[io] open %s -> %s\n", gpath.c_str(), host.c_str());
    return alloc_fd(f);
}

s64 file_size(Fd& f) {
    if (f.kind == Fd::Virtual) return static_cast<s64>(f.vdata.size());
    LARGE_INTEGER sz{};
    if (f.h != INVALID_HANDLE_VALUE && GetFileSizeEx(f.h, &sz)) return sz.QuadPart;
    return 0;
}

s64 fd_pread_impl(Fd& f, void* buf, u64 len, s64 off) {
    switch (f.kind) {
    case Fd::Virtual: {
        if (off >= static_cast<s64>(f.vdata.size())) return 0;
        u64 n = std::min<u64>(len, f.vdata.size() - off);
        std::memcpy(buf, f.vdata.data() + off, n);
        return static_cast<s64>(n);
    }
    case Fd::Null: {
        if (f.guest_path == "/dev/urandom" || f.guest_path == "/dev/random") {
            u8* b = static_cast<u8*>(buf);
            for (u64 i = 0; i < len; i += 4) {
                unsigned int v = 0;
                rand_s(&v);
                std::memcpy(b + i, &v, std::min<u64>(4, len - i));
            }
            return static_cast<s64>(len);
        }
        std::memset(buf, 0, len);
        return f.guest_path == "/dev/zero" ? static_cast<s64>(len) : 0;
    }
    case Fd::File: {
        u64 total = 0;
        while (total < len) {
            OVERLAPPED ov{};
            u64 o = static_cast<u64>(off) + total;
            ov.Offset = static_cast<DWORD>(o);
            ov.OffsetHigh = static_cast<DWORD>(o >> 32);
            DWORD chunk = static_cast<DWORD>(std::min<u64>(len - total, 1u << 30)), got = 0;
            if (!ReadFile(f.h, static_cast<u8*>(buf) + total, chunk, &got, &ov)) {
                DWORD e = GetLastError();
                if (e == ERROR_HANDLE_EOF) break;
                return total ? static_cast<s64>(total) : -map_win_error(e);
            }
            if (got == 0) break;
            total += got;
        }
        return static_cast<s64>(total);
    }
    case Fd::Dir: return -G_EISDIR;
    default: return -G_ESPIPE;
    }
}

s64 fd_pwrite_impl(Fd& f, const void* buf, u64 len, s64 off) {
    if (f.kind == Fd::Null) return static_cast<s64>(len);
    if (f.kind != Fd::File) return -G_EBADF;
    OVERLAPPED ov{};
    ov.Offset = static_cast<DWORD>(off);
    ov.OffsetHigh = static_cast<DWORD>(static_cast<u64>(off) >> 32);
    DWORD wrote = 0;
    if (!WriteFile(f.h, buf, static_cast<DWORD>(len), &wrote, &ov)) return -map_win_error(GetLastError());
    return wrote;
}

bool signal_checkpoint() { return cpu::deliver_pending_now(); }

s64 pipe_read(Fd& f, void* buf, u64 len) {
    auto& p = *f.pipe;
    for (;;) {
        {
            std::lock_guard lk(p.m);
            if (!p.data.empty()) {
                u64 n = std::min<u64>(len, p.data.size());
                for (u64 i = 0; i < n; i++) {
                    static_cast<u8*>(buf)[i] = p.data.front();
                    p.data.pop_front();
                }
                return static_cast<s64>(n);
            }
            if (p.write_closed) return 0;
            if (f.flags & O_NONBLOCK_) return -G_EAGAIN;
        }
        if (signal_checkpoint()) return -G_EINTR;
        std::unique_lock lk(g_io_mutex);
        g_io_cv.wait_for(lk, std::chrono::milliseconds(10));
    }
}

s64 pipe_write(Fd& f, const void* buf, u64 len) {
    auto& p = *f.pipe;
    {
        std::lock_guard lk(p.m);
        if (p.read_closed) return -G_EPIPE;
        const u8* b = static_cast<const u8*>(buf);
        p.data.insert(p.data.end(), b, b + len);
    }
    io_notify();
    return static_cast<s64>(len);
}

s64 fd_read(int fd, void* buf, u64 len) {
    auto f = get_fd(fd);
    if (!f) return -G_EBADF;
    if (f->kind == Fd::Pipe) return f->pipe_writer ? -G_EBADF : pipe_read(*f, buf, len);
    if (f->kind == Fd::Std) return 0;
    std::lock_guard lk(f->m);
    s64 r = fd_pread_impl(*f, buf, len, f->pos);
    if (r > 0) f->pos += r;
    return r;
}

s64 fd_write(int fd, const void* buf, u64 len) {
    auto f = get_fd(fd);
    if (!f) return -G_EBADF;
    if (f->kind == Fd::Pipe) return f->pipe_writer ? pipe_write(*f, buf, len) : -G_EBADF;
    if (f->kind == Fd::Std) {
        std::string s(static_cast<const char*>(buf), len);
        while (!s.empty() && s.back() == '\n') s.pop_back();
        guest_log(f->std_no == 2 ? 6 : 4, f->std_no == 2 ? "stderr" : "stdout", s.c_str());
        return static_cast<s64>(len);
    }
    std::lock_guard lk(f->m);
    if (f->flags & O_APPEND_) f->pos = file_size(*f);
    s64 r = fd_pwrite_impl(*f, buf, len, f->pos);
    if (r > 0) f->pos += r;
    return r;
}

// ---- guest-facing wrappers -------------------------------------------------------
s64 g_open(u64 path, int flags, int) { return sysret(do_open(gstr(path), flags)); }
s64 g_close(int fd) {
    std::shared_ptr<Fd> f;
    {
        std::lock_guard lk(g_fd_mutex);
        if (fd < 0 || fd >= static_cast<int>(g_fds.size()) || !g_fds[fd]) return sysret(-G_EBADF);
        f = std::move(g_fds[fd]);
    }
    f.reset();
    io_notify();
    return 0;
}
s64 g_read(int fd, u64 buf, u64 n) { return sysret(fd_read(fd, gptr<void>(buf), n)); }
s64 g_write(int fd, u64 buf, u64 n) { return sysret(fd_write(fd, gptr<void>(buf), n)); }
s64 g_pread(int fd, u64 buf, u64 n, s64 off) {
    auto f = get_fd(fd);
    if (!f) return sysret(-G_EBADF);
    return sysret(fd_pread_impl(*f, gptr<void>(buf), n, off));
}
s64 g_pwrite(int fd, u64 buf, u64 n, s64 off) {
    auto f = get_fd(fd);
    if (!f) return sysret(-G_EBADF);
    return sysret(fd_pwrite_impl(*f, gptr<void>(buf), n, off));
}
s64 g_writev(int fd, u64 iov, int cnt) {
    s64 total = 0;
    for (int i = 0; i < cnt; i++) {
        u64 base = *gptr<u64>(iov + i * 16ull), len = *gptr<u64>(iov + i * 16ull + 8);
        s64 r = fd_write(fd, gptr<void>(base), len);
        if (r < 0) return total ? total : sysret(r);
        total += r;
    }
    return total;
}
s64 g_lseek(int fd, s64 off, int whence) {
    auto f = get_fd(fd);
    if (!f) return sysret(-G_EBADF);
    if (f->kind == Fd::Pipe) return sysret(-G_ESPIPE);
    std::lock_guard lk(f->m);
    s64 np = whence == 0 ? off : whence == 1 ? f->pos + off : whence == 2 ? file_size(*f) + off : -1;
    if (np < 0) return sysret(-G_EINVAL);
    f->pos = np;
    return np;
}
s64 g_sendfile(int out, int in, u64 offp, u64 count) {
    std::vector<u8> buf(static_cast<size_t>(std::min<u64>(count, 1 << 20)));
    s64 total = 0;
    while (static_cast<u64>(total) < count) {
        u64 chunk = std::min<u64>(count - total, buf.size());
        s64 r;
        if (offp) {
            auto f = get_fd(in);
            if (!f) return sysret(-G_EBADF);
            r = fd_pread_impl(*f, buf.data(), chunk, *gptr<s64>(offp));
            if (r > 0) *gptr<s64>(offp) += r;
        } else {
            r = fd_read(in, buf.data(), chunk);
        }
        if (r <= 0) break;
        s64 w = fd_write(out, buf.data(), r);
        if (w < 0) return total ? total : sysret(w);
        total += w;
    }
    return total;
}
s64 g_fstat(int fd, u64 st) {
    auto f = get_fd(fd);
    if (!f) return sysret(-G_EBADF);
    GStat* s = gptr<GStat>(st);
    FILETIME ft{};
    switch (f->kind) {
    case Fd::File: {
        BY_HANDLE_FILE_INFORMATION bi;
        if (!GetFileInformationByHandle(f->h, &bi)) return sysret(-G_EIO);
        u64 size = (static_cast<u64>(bi.nFileSizeHigh) << 32) | bi.nFileSizeLow;
        fill_stat(s, false, size, bi.ftLastWriteTime, path_ino(f->host_path));
        return 0;
    }
    case Fd::Dir: return sysret(stat_host(f->host_path, s));
    case Fd::Virtual: fill_stat(s, false, f->vdata.size(), ft, path_ino(f->guest_path)); return 0;
    case Fd::Pipe: fill_stat(s, false, 0, ft, 0); s->mode = 010600; return 0;
    default: fill_stat(s, false, 0, ft, 0); s->mode = 020666; return 0;
    }
}
s64 g_stat(u64 path, u64 st) { return sysret(stat_guest(gstr(path), gptr<GStat>(st))); }
s64 g_access(u64 path, int mode) {
    GStat st;
    int r = stat_guest(gstr(path), &st);
    if (r < 0) return sysret(r);
    if ((mode & 2) && paths::is_readonly_host(paths::to_host(gstr(path)))) return sysret(-G_EACCES);
    return 0;
}
s64 g_ftruncate(int fd, s64 len) {
    auto f = get_fd(fd);
    if (!f || f->kind != Fd::File) return sysret(-G_EBADF);
    FILE_END_OF_FILE_INFO info;
    info.EndOfFile.QuadPart = len;
    if (!SetFileInformationByHandle(f->h, FileEndOfFileInfo, &info, sizeof info)) return sysret(-map_win_error(GetLastError()));
    return 0;
}
s64 g_truncate(u64 path, s64 len) {
    int fd = do_open(gstr(path), O_WRONLY_);
    if (fd < 0) return sysret(fd);
    s64 r = g_ftruncate(fd, len);
    g_close(fd);
    return r;
}
s64 g_fsync(int fd) {
    auto f = get_fd(fd);
    if (f && f->kind == Fd::File) FlushFileBuffers(f->h);
    return 0;
}
s64 g_mkdir(u64 path, int) {
    std::string host = paths::to_host(gstr(path));
    if (paths::is_readonly_host(host)) return sysret(-G_EROFS);
    if (!CreateDirectoryW(widen(host).c_str(), nullptr)) return sysret(-map_win_error(GetLastError()));
    return 0;
}
s64 g_rmdir(u64 path) {
    std::string host = paths::to_host(gstr(path));
    if (paths::is_readonly_host(host)) return sysret(-G_EROFS);
    if (!RemoveDirectoryW(widen(host).c_str())) return sysret(-map_win_error(GetLastError()));
    return 0;
}
s64 g_unlink(u64 path) {
    std::string host = paths::to_host(gstr(path));
    if (paths::is_readonly_host(host)) return sysret(-G_EROFS);
    if (!DeleteFileW(widen(host).c_str())) return sysret(-map_win_error(GetLastError()));
    return 0;
}
s64 g_remove(u64 path) {
    std::string host = paths::to_host(gstr(path));
    DWORD a = GetFileAttributesW(widen(host).c_str());
    if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY)) return g_rmdir(path);
    return g_unlink(path);
}
s64 g_rename(u64 from, u64 to) {
    std::string a = paths::to_host(gstr(from)), b = paths::to_host(gstr(to));
    if (paths::is_readonly_host(a) || paths::is_readonly_host(b)) return sysret(-G_EROFS);
    if (!MoveFileExW(widen(a).c_str(), widen(b).c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED))
        return sysret(-map_win_error(GetLastError()));
    return 0;
}
s64 g_chdir(u64 path) {
    GStat st;
    int r = stat_guest(gstr(path), &st);
    if (r < 0) return sysret(r);
    paths::set_guest_cwd(gstr(path));
    return 0;
}
u64 g_getcwd(u64 buf, u64 size) {
    std::string c = paths::guest_cwd();
    if (!buf) return gaddr(mem::gstrdup(c.c_str()));
    if (c.size() + 1 > size) {
        set_errno(G_ERANGE);
        return 0;
    }
    std::memcpy(gptr<char>(buf), c.c_str(), c.size() + 1);
    return buf;
}
u64 g_realpath(u64 path, u64 resolved) {
    std::string n = paths::guest_normalize(gstr(path));
    GStat st;
    if (stat_guest(n, &st) < 0) {
        set_errno(G_ENOENT);
        return 0;
    }
    if (!resolved) return gaddr(mem::gstrdup(n.c_str()));
    std::snprintf(gptr<char>(resolved), 4096, "%s", n.c_str());
    return resolved;
}
s64 g_readlink(u64 path, u64 buf, u64 size) {
    std::string p = paths::guest_normalize(gstr(path));
    std::string target;
    if (p == "/proc/self/exe") target = "/system/bin/app_process64";
    else if (p.rfind("/proc/self/fd/", 0) == 0) {
        auto f = get_fd(std::atoi(p.c_str() + 14));
        if (!f) return sysret(-G_ENOENT);
        target = f->guest_path.empty() ? "pipe:[1]" : f->guest_path;
    } else {
        return sysret(-G_EINVAL);
    }
    u64 n = std::min<u64>(size, target.size());
    std::memcpy(gptr<char>(buf), target.data(), n);
    return static_cast<s64>(n);
}
s64 g_eperm() { return sysret(-G_EPERM); }
s64 g_zero() { return 0; }
s64 g_statfs(u64, u64 buf) {
    u64* s = gptr<u64>(buf);
    std::memset(s, 0, 120);
    s[0] = 0xEF53;     // ext4
    s[1] = 4096;       // bsize
    s[2] = 1ull << 26; // blocks
    s[3] = 1ull << 25; // bfree
    s[4] = 1ull << 25; // bavail
    s[5] = 1 << 20;
    s[6] = 1 << 19;
    s[8] = 255;        // namelen
    s[9] = 4096;       // frsize
    return 0;
}
s64 g_isatty(int) {
    set_errno(G_ENOTTY);
    return 0;
}
s64 g_dup(int fd) {
    auto f = get_fd(fd);
    if (!f) return sysret(-G_EBADF);
    return sysret(alloc_fd(f));
}
s64 g_dup2(int fd, int nfd) {
    auto f = get_fd(fd);
    if (!f || nfd < 0) return sysret(-G_EBADF);
    if (fd == nfd) return nfd;
    std::lock_guard lk(g_fd_mutex);
    if (nfd >= static_cast<int>(g_fds.size())) g_fds.resize(nfd + 1);
    g_fds[nfd] = f;
    return nfd;
}
s64 g_pipe(u64 fds) {
    auto buf = std::make_shared<PipeBuf>();
    auto r = std::make_shared<Fd>();
    r->kind = Fd::Pipe;
    r->pipe = buf;
    auto w = std::make_shared<Fd>();
    w->kind = Fd::Pipe;
    w->pipe = buf;
    w->pipe_writer = true;
    int a = alloc_fd(r);
    int b = alloc_fd(w);
    gptr<s32>(fds)[0] = a;
    gptr<s32>(fds)[1] = b;
    return 0;
}

void h_fcntl(cpu::Regs& r, void*) {
    int fd = static_cast<int>(r.x(0)), cmd = static_cast<int>(r.x(1));
    u64 arg = r.x(2);
    auto f = get_fd(fd);
    if (!f) {
        r.set_x(0, static_cast<u64>(sysret(-G_EBADF)));
        return;
    }
    s64 res = 0;
    switch (cmd) {
    case 0:     // F_DUPFD
    case 1030:  // F_DUPFD_CLOEXEC
        res = sysret(alloc_fd(f, static_cast<int>(arg)));
        break;
    case 1: case 2: res = 0; break;     // F_GETFD/F_SETFD
    case 3: res = f->flags; break;      // F_GETFL
    case 4: f->flags = (f->flags & ~O_NONBLOCK_) | (static_cast<int>(arg) & O_NONBLOCK_); break;  // F_SETFL
    default: res = 0; break;            // locks etc.
    }
    r.set_x(0, static_cast<u64>(res));
}

void h_ioctl(cpu::Regs& r, void*) {
    int fd = static_cast<int>(r.x(0));
    u64 req = r.x(1) & 0xffffffff, arg = r.x(2);
    auto f = get_fd(fd);
    if (!f) {
        r.set_x(0, static_cast<u64>(sysret(-G_EBADF)));
        return;
    }
    if (req == 0x541B && arg) {  // FIONREAD
        int avail = 0;
        if (f->kind == Fd::Pipe) {
            std::lock_guard lk(f->pipe->m);
            avail = static_cast<int>(f->pipe->data.size());
        }
        *gptr<s32>(arg) = avail;
        r.set_x(0, 0);
        return;
    }
    if (req == 0x5421) {  // FIONBIO
        r.set_x(0, 0);
        return;
    }
    r.set_x(0, static_cast<u64>(sysret(-G_ENOTTY)));
}

// ---- poll/select ------------------------------------------------------------------
int fd_ready(int fd, bool want_read, bool want_write, bool* hup) {
    *hup = false;
    auto f = get_fd(fd);
    if (!f) return -1;
    int ready = 0;
    if (f->kind == Fd::Pipe) {
        std::lock_guard lk(f->pipe->m);
        if (f->pipe_writer) {
            if (want_write) ready |= 2;
            if (f->pipe->read_closed) *hup = true;
        } else {
            if (want_read && !f->pipe->data.empty()) ready |= 1;
            if (f->pipe->write_closed) *hup = true;
        }
        return ready;
    }
    return (want_read ? 1 : 0) | (want_write ? 2 : 0);
}

s64 g_poll(u64 fds, u64 n, int timeout) {
    ULONGLONG start = GetTickCount64();
    for (;;) {
        int count = 0;
        for (u64 i = 0; i < n; i++) {
            s32* e = gptr<s32>(fds + i * 8);
            short events = *reinterpret_cast<short*>(&e[1]);
            short& rev = reinterpret_cast<short*>(&e[1])[1];
            rev = 0;
            if (e[0] < 0) continue;
            bool hup;
            int rd = fd_ready(e[0], events & 1, events & 4, &hup);
            if (rd < 0) rev = 0x20;  // POLLNVAL
            else {
                if (rd & 1) rev |= 1;
                if (rd & 2) rev |= 4;
                if (hup) rev |= 0x10;
            }
            if (rev) count++;
        }
        if (count) return count;
        if (timeout == 0) return 0;
        if (timeout > 0 && static_cast<int>(GetTickCount64() - start) >= timeout) return 0;
        if (signal_checkpoint()) return sysret(-G_EINTR);
        std::unique_lock lk(g_io_mutex);
        g_io_cv.wait_for(lk, std::chrono::milliseconds(timeout > 0 ? std::min(timeout, 10) : 10));
    }
}

s64 g_select(int nfds, u64 rd, u64 wr, u64 ex, u64 tv) {
    s64 timeout_ms = -1;
    if (tv) timeout_ms = gptr<s64>(tv)[0] * 1000 + gptr<s64>(tv)[1] / 1000;
    ULONGLONG start = GetTickCount64();
    std::vector<u64> rin(16), win(16);
    if (rd) std::memcpy(rin.data(), gptr<void>(rd), 128);
    if (wr) std::memcpy(win.data(), gptr<void>(wr), 128);
    for (;;) {
        std::vector<u64> rout(16), wout(16);
        int count = 0;
        for (int fd = 0; fd < nfds && fd < 1024; fd++) {
            bool r = rd && (rin[fd / 64] >> (fd % 64) & 1), w = wr && (win[fd / 64] >> (fd % 64) & 1);
            if (!r && !w) continue;
            bool hup;
            int st = fd_ready(fd, r, w, &hup);
            if (st < 0) return sysret(-G_EBADF);
            if ((st & 1) || (r && hup)) { rout[fd / 64] |= 1ull << (fd % 64); count++; }
            if (st & 2) { wout[fd / 64] |= 1ull << (fd % 64); count++; }
        }
        if (count || timeout_ms == 0 || (timeout_ms > 0 && static_cast<s64>(GetTickCount64() - start) >= timeout_ms)) {
            if (rd) std::memcpy(gptr<void>(rd), rout.data(), 128);
            if (wr) std::memcpy(gptr<void>(wr), wout.data(), 128);
            if (ex) std::memset(gptr<void>(ex), 0, 128);
            return count;
        }
        if (signal_checkpoint()) return sysret(-G_EINTR);
        std::unique_lock lk(g_io_mutex);
        g_io_cv.wait_for(lk, std::chrono::milliseconds(10));
    }
}
void g_fd_set_chk(int fd, u64 set, u64) { gptr<u64>(set)[fd / 64] |= 1ull << (fd % 64); }
int g_fd_isset_chk(int fd, u64 set, u64) { return (gptr<u64>(set)[fd / 64] >> (fd % 64)) & 1; }

// ---- directories --------------------------------------------------------------------
struct GDirent {
    u64 ino;
    s64 off;
    u16 reclen;
    u8 type;
    char name[256];
};
struct GDir {
    std::vector<std::pair<std::string, bool>> entries;
    size_t idx = 0;
    GDirent ent;
};
u64 g_opendir(u64 path) {
    std::string host = paths::to_host(gstr(path));
    ABR_TRACE("io", "[io] opendir %s\n", gstr(path));
    DWORD a = GetFileAttributesW(widen(host).c_str());
    if (a == INVALID_FILE_ATTRIBUTES) {
        set_errno(G_ENOENT);
        return 0;
    }
    if (!(a & FILE_ATTRIBUTE_DIRECTORY)) {
        set_errno(G_ENOTDIR);
        return 0;
    }
    auto* d = new GDir();
    d->entries.push_back({".", true});
    d->entries.push_back({"..", true});
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(widen(host + "\\*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            std::string n = narrow_w(fd.cFileName);
            if (n == "." || n == "..") continue;
            d->entries.push_back({n, (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0});
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    return gaddr(d);
}
u64 g_readdir(u64 dp) {
    auto* d = gptr<GDir>(dp);
    if (!d || d->idx >= d->entries.size()) return 0;
    auto& [name, dir] = d->entries[d->idx++];
    std::memset(&d->ent, 0, sizeof d->ent);
    d->ent.ino = path_ino(name) + d->idx;
    d->ent.off = static_cast<s64>(d->idx);
    d->ent.reclen = sizeof(GDirent);
    d->ent.type = dir ? 4 : 8;
    std::snprintf(d->ent.name, sizeof d->ent.name, "%s", name.c_str());
    return gaddr(&d->ent);
}
int g_closedir(u64 dp) {
    delete gptr<GDir>(dp);
    return 0;
}
int g_fnmatch(u64 pat, u64 str, int) {
    return PathMatchSpecA(gstr(str), gstr(pat)) ? 0 : 1;
}

}  // namespace

// Exposed to other modules -------------------------------------------------------------
namespace fs {
s64 pread_fd(int fd, void* buf, u64 len, s64 off) {
    auto f = get_fd(fd);
    if (!f) return -G_EBADF;
    return fd_pread_impl(*f, buf, len, off);
}
int open_guest(const std::string& gpath, int flags) { return do_open(gpath, flags); }
int close_fd(int fd) { return static_cast<int>(g_close(fd)); }
s64 write_fd(int fd, const void* buf, u64 len) { return fd_write(fd, buf, len); }
s64 read_fd(int fd, void* buf, u64 len) { return fd_read(fd, buf, len); }
s64 lseek_fd(int fd, s64 off, int whence) { return g_lseek(fd, off, whence); }
s64 size_fd(int fd) {
    auto f = get_fd(fd);
    return f ? file_size(*f) : -1;
}
int make_pipe(int fds[2]) {
    s32 tmp[2];
    g_pipe(gaddr(tmp));
    fds[0] = tmp[0];
    fds[1] = tmp[1];
    return 0;
}
bool pipe_has_data(int fd) {
    bool hup;
    return fd_ready(fd, true, false, &hup) == 1;
}
void notify_io() { io_notify(); }
std::string host_path_of(int fd) {
    auto f = get_fd(fd);
    return f ? f->host_path : std::string();
}
}  // namespace fs

void register_libc_fs() {
    {
        std::lock_guard lk(g_fd_mutex);
        g_fds.resize(3);
        for (int i = 0; i < 3; i++) {
            auto f = std::make_shared<Fd>();
            f->kind = Fd::Std;
            f->std_no = i;
            g_fds[i] = f;
        }
    }
    ABR_REG("open", g_open);
    ABR_REG("close", g_close);
    ABR_REG("read", g_read);
    ABR_REG("write", g_write);
    ABR_REG("pread", g_pread);
    ABR_REG("pwrite", g_pwrite);
    ABR_REG("writev", g_writev);
    ABR_REG("lseek", g_lseek);
    ABR_REG("lseek64", g_lseek);
    ABR_REG("sendfile", g_sendfile);
    ABR_REG("fstat", g_fstat);
    ABR_REG("stat", g_stat);
    ABR_REG("lstat", g_stat);
    ABR_REG("access", g_access);
    ABR_REG("ftruncate", g_ftruncate);
    ABR_REG("truncate", g_truncate);
    ABR_REG("fsync", g_fsync);
    ABR_REG("mkdir", g_mkdir);
    ABR_REG("rmdir", g_rmdir);
    ABR_REG("unlink", g_unlink);
    ABR_REG("remove", g_remove);
    ABR_REG("rename", g_rename);
    ABR_REG("chdir", g_chdir);
    ABR_REG("getcwd", g_getcwd);
    ABR_REG("realpath", g_realpath);
    ABR_REG("readlink", g_readlink);
    ABR_REG("symlink", g_eperm);
    ABR_REG("link", g_eperm);
    ABR_REG("chmod", g_zero);
    ABR_REG("fchmod", g_zero);
    ABR_REG("utime", g_zero);
    ABR_REG("utimes", g_zero);
    ABR_REG("utimensat", g_zero);
    ABR_REG("futimens", g_zero);
    ABR_REG("flock", g_zero);
    ABR_REG("statfs", g_statfs);
    ABR_REG("isatty", g_isatty);
    ABR_REG("dup", g_dup);
    ABR_REG("dup2", g_dup2);
    ABR_REG("pipe", g_pipe);
    imports::add("fcntl", &h_fcntl);
    imports::add("ioctl", &h_ioctl);
    ABR_REG("poll", g_poll);
    ABR_REG("select", g_select);
    ABR_REG("__FD_SET_chk", g_fd_set_chk);
    ABR_REG("__FD_ISSET_chk", g_fd_isset_chk);
    ABR_REG("opendir", g_opendir);
    ABR_REG("readdir", g_readdir);
    ABR_REG("closedir", g_closedir);
    ABR_REG("fnmatch", g_fnmatch);
}

}  // namespace abr

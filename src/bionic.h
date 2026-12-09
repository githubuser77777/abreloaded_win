// Shared declarations for the emulated bionic (Android libc) layer.
#pragma once

#include "abi.h"
#include "common.h"
#include "cpu.h"

#include <string>

namespace abr {

// Linux errno values (guest view).
enum : int {
    G_EPERM = 1, G_ENOENT = 2, G_ESRCH = 3, G_EINTR = 4, G_EIO = 5, G_EBADF = 9, G_ECHILD = 10,
    G_EAGAIN = 11, G_ENOMEM = 12, G_EACCES = 13, G_EFAULT = 14, G_EBUSY = 16, G_EEXIST = 17,
    G_EXDEV = 18, G_ENOTDIR = 20, G_EISDIR = 21, G_EINVAL = 22, G_EMFILE = 24, G_ENOTTY = 25,
    G_ENOSPC = 28, G_ESPIPE = 29, G_EROFS = 30, G_EPIPE = 32, G_ERANGE = 34, G_EDEADLK = 35,
    G_ENAMETOOLONG = 36, G_ENOSYS = 38, G_ENOTEMPTY = 39, G_ENOTSUP = 95, G_EAFNOSUPPORT = 97,
    G_ECONNREFUSED = 111, G_ETIMEDOUT = 110, G_ENETUNREACH = 101, G_EOVERFLOW = 75,
};

void set_errno(int e);
int get_errno();
// Returns -1 and sets errno when r < 0 (r is -errno), otherwise r.
inline s64 sysret(s64 r) {
    if (r < 0) {
        set_errno(static_cast<int>(-r));
        return -1;
    }
    return r;
}

// Import registry --------------------------------------------------------------
namespace imports {
void add(const char* name, cpu::SvcFn fn, void* user = nullptr);
void add_data(const char* name, u64 addr);
template <auto Fn>
void add_fn(const char* name) { add(name, &abi::bridge<Fn>); }
u64 resolve(const std::string& name);         // 0 if unknown
u64 resolve_or_stub(const std::string& name);  // logging stub for unknown names
bool known(const std::string& name);
void register_all();
}  // namespace imports

#define ABR_REG(name, fn) ::abr::imports::add_fn<fn>(name)

// Paths -----------------------------------------------------------------------
namespace paths {
void init(const std::string& game_dir, const std::string& data_dir, const std::string& package);
// Map a guest (Linux) absolute or relative path to a host path. Returns false
// when the path is virtual (synthesised) and fills `virt` with its contents.
std::string to_host(const std::string& guest);
std::string guest_cwd();
void set_guest_cwd(const std::string& p);
const std::string& game_dir();       // extracted APK root (read-only)
const std::string& data_dir();       // writable root
const std::string& package();
std::string files_dir();             // guest path
std::string cache_dir();
std::string external_files_dir();
std::string apk_path();
std::string obb_dir();
bool virtual_file(const std::string& guest, std::string& contents);
}  // namespace paths

// Module registration functions (one per source file).
void register_libc_string();
void register_libc_math();
void register_libc_stdio();
void register_libc_fs();
void register_libc_thread();
void register_libc_misc();
void register_android();
void register_egl_gles();
void register_vulkan();
void register_audio();
void register_media();

// Guest strings ---------------------------------------------------------------
inline const char* gstr(u64 p) { return gptr<const char>(p); }

int get_errno();
const char* abr_linux_strerror(int e);

// Format with guest printf semantics into a std::string.
std::string guest_format(const char* fmt, abi::VarArgs& va);
// Guest scanf semantics; returns number of conversions.
int guest_scan(const char* input, const char* fmt, abi::VarArgs& va, int* consumed = nullptr);

// Write to the guest-visible log (stdout/stderr/logcat).
void guest_log(int prio, const char* tag, const char* msg);

}  // namespace abr

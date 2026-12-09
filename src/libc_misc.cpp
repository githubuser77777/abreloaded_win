// libc misc: heap, process, environment, properties, time, syscall, dl*, setjmp,
// liblog, networking stubs, zlib.
#include "bionic.h"
#include "elf.h"
#include "memory.h"

#include <windows.h>

#include <zlib.h>

#include <algorithm>
#include <ctime>
#include <map>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace abr {

s64 futex_syscall(u64 uaddr, int op, u32 val, u64 timeout, u64 uaddr2, u32 val3);
s64 clock_now_ns(int clock);
int paths_cpu_count();
u64 aaudio_fallback(const std::string& name);
extern std::string g_icall_filter;
u64 wrap_add_internal_call(u64 real);

std::vector<elf::Module*>& loaded_modules() {
    static std::vector<elf::Module*> mods;
    return mods;
}

namespace {

// ---- heap ----------------------------------------------------------------------
u64 g_malloc(u64 n) { return gaddr(mem::gmalloc(n)); }
u64 g_calloc(u64 n, u64 s) { return gaddr(mem::gcalloc(n, s)); }
u64 g_realloc(u64 p, u64 n) { return gaddr(mem::grealloc(gptr<void>(p), n)); }
void g_free(u64 p) { mem::gfree(gptr<void>(p)); }
u64 g_memalign(u64 a, u64 n) { return gaddr(mem::gmemalign(a, n)); }
int g_posix_memalign(u64 out, u64 a, u64 n) {
    void* p = mem::gmemalign(a, n);
    if (!p) return G_ENOMEM;
    *gptr<u64>(out) = gaddr(p);
    return 0;
}

// ---- mmap wrappers --------------------------------------------------------------------
u64 g_mmap(u64 addr, u64 len, int prot, int flags, int fd, s64 off) {
    int err = 0;
    u64 r = mem::mmap(addr, len, prot, flags, fd, off, &err);
    if (r == mem::GMAP_FAILED) set_errno(err);
    ABR_TRACE("mmap", "[mmap] mmap(%llx, %llx, %d, %x, %d) = %llx\n", (unsigned long long)addr, (unsigned long long)len, prot, flags, fd, (unsigned long long)r);
    return r;
}
int g_munmap(u64 a, u64 n) { return static_cast<int>(sysret(mem::munmap(a, n))); }
int g_mprotect(u64 a, u64 n, int p) { return static_cast<int>(sysret(mem::mprotect(a, n, p))); }
int g_madvise(u64 a, u64 n, int adv) { return mem::madvise(a, n, adv); }
int g_msync(u64, u64, int) { return 0; }
int g_getpagesize() { return 4096; }

// ---- process ----------------------------------------------------------------------------
struct AtExit {
    u64 fn, arg, dso;
};
std::mutex g_atexit_mutex;
std::vector<AtExit> g_atexit;

int g_cxa_atexit(u64 fn, u64 arg, u64 dso) {
    std::lock_guard lk(g_atexit_mutex);
    g_atexit.push_back({fn, arg, dso});
    return 0;
}
void g_cxa_finalize(u64) {}
int g_register_atfork(u64, u64, u64, u64) { return 0; }

[[noreturn]] void g_exit(int code) {
    logf("[exit] guest called exit(%d)\n", code);
    std::vector<AtExit> handlers;
    {
        std::lock_guard lk(g_atexit_mutex);
        handlers.swap(g_atexit);
    }
    for (auto it = handlers.rbegin(); it != handlers.rend(); ++it) cpu::call(it->fn, {it->arg});
    std::fflush(nullptr);
    ExitProcess(static_cast<UINT>(code));
}
[[noreturn]] void g__exit(int code) {
    logf("[exit] guest called _exit(%d)\n", code);
    ExitProcess(static_cast<UINT>(code));
}
[[noreturn]] void g_abort() {
    cpu::dump_current("abort()");
    fatal("guest called abort()");
}
[[noreturn]] void g_stack_chk_fail() {
    cpu::dump_current("__stack_chk_fail");
    fatal("guest stack protector tripped");
}
[[noreturn]] void g_assert2(u64 file, int line, u64 func, u64 msg) {
    cpu::dump_current("__assert2");
    fatal("guest assertion failed: %s:%d %s: %s", gstr(file), line, gstr(func), gstr(msg));
}
void g_android_set_abort_message(u64 msg) { logf("[abort-message] %s\n", gstr(msg)); }
u64 g_errno_loc() { return gaddr(&cpu::self()->guest_errno); }
int g_getpid() { return cpu::main_tid(); }
int g_gettid() { return cpu::self()->tid; }
u32 g_getuid() { return 10100; }
int g_enosys() {
    set_errno(G_ENOSYS);
    return -1;
}
int g_waitpid(int, u64, int) {
    set_errno(G_ECHILD);
    return -1;
}
int g_zero() { return 0; }
int g_prctl(int opt, u64 a2, u64, u64, u64) {
    if (opt == 15 && a2) {  // PR_SET_NAME
        std::snprintf(cpu::self()->name, sizeof cpu::self()->name, "%s", gstr(a2));
    } else if (opt == 16 && a2) {  // PR_GET_NAME
        std::snprintf(gptr<char>(a2), 16, "%s", cpu::self()->name);
    }
    return 0;
}

// ---- environment ---------------------------------------------------------------------------
std::mutex g_env_mutex;
std::map<std::string, std::string> g_env;
std::vector<char*> g_env_strings;
u64* g_environ_block = nullptr;
u64 g_environ_var = 0;

void rebuild_environ() {
    std::vector<char*> strs;
    for (auto& [k, v] : g_env) strs.push_back(mem::gstrdup((k + "=" + v).c_str()));
    u64* block = static_cast<u64*>(mem::gcalloc(strs.size() + 1, 8));
    for (size_t i = 0; i < strs.size(); i++) block[i] = gaddr(strs[i]);
    g_environ_block = block;  // old blocks are leaked deliberately: guest may hold pointers
    *gptr<u64>(g_environ_var) = gaddr(block);
}
u64 g_getenv(u64 name) {
    std::lock_guard lk(g_env_mutex);
    std::string n = gstr(name);
    if (!g_environ_block) return 0;
    for (u64* p = g_environ_block; *p; p++) {
        const char* e = gstr(*p);
        if (std::strncmp(e, n.c_str(), n.size()) == 0 && e[n.size()] == '=') return *p + n.size() + 1;
    }
    return 0;
}
int g_setenv(u64 name, u64 value, int overwrite) {
    std::lock_guard lk(g_env_mutex);
    std::string n = gstr(name);
    if (!overwrite && g_env.count(n)) return 0;
    g_env[n] = gstr(value);
    rebuild_environ();
    return 0;
}
int g_unsetenv(u64 name) {
    std::lock_guard lk(g_env_mutex);
    g_env.erase(gstr(name));
    rebuild_environ();
    return 0;
}

// ---- system properties -------------------------------------------------------------------
struct Prop {
    std::string name, value;
};
std::vector<Prop*>& props() {
    static std::vector<Prop*> p;
    return p;
}
const Prop* find_prop(const char* name) {
    for (Prop* p : props())
        if (p->name == name) return p;
    return nullptr;
}
int g_prop_get(u64 name, u64 value) {
    const Prop* p = find_prop(gstr(name));
    std::string v = p ? p->value : "";
    std::snprintf(gptr<char>(value), 92, "%s", v.c_str());
    ABR_TRACE("prop", "[prop] %s -> '%s'\n", gstr(name), v.c_str());
    return static_cast<int>(v.size());
}
u64 g_prop_find(u64 name) {
    const Prop* p = find_prop(gstr(name));
    ABR_TRACE("prop", "[prop] find %s -> %s\n", gstr(name), p ? p->value.c_str() : "(none)");
    return gaddr(p);
}
int g_prop_read(u64 pi, u64 name, u64 value) {
    const Prop* p = gptr<Prop>(pi);
    if (!p) return 0;
    if (name) std::snprintf(gptr<char>(name), 32, "%s", p->name.c_str());
    if (value) std::snprintf(gptr<char>(value), 92, "%s", p->value.c_str());
    return static_cast<int>(p->value.size());
}

// ---- system info ---------------------------------------------------------------------------
u8 g_random16[16];
const char g_platform[] = "aarch64";
u64 g_getauxval(u64 type) {
    switch (type) {
    case 16: return 0xFF;  // AT_HWCAP: fp asimd evtstrm aes pmull sha1 sha2 crc32 (no LSE)
    case 26: return 0;     // AT_HWCAP2
    case 6: return 4096;   // AT_PAGESZ
    case 25: return gaddr(g_random16);
    case 15: return gaddr(g_platform);
    case 23: return 0;     // AT_SECURE
    case 11: case 12: case 13: case 14: return 10100;  // uid/euid/gid/egid
    default: return 0;
    }
}
s64 g_sysconf(int name) {
    MEMORYSTATUSEX ms{sizeof ms};
    switch (name) {
    case 0x27: case 0x28: return 4096;                 // _SC_PAGESIZE/_SC_PAGE_SIZE
    case 0x60: case 0x61: return paths_cpu_count();     // _SC_NPROCESSORS_CONF/ONLN
    case 0x62: GlobalMemoryStatusEx(&ms); return static_cast<s64>(ms.ullTotalPhys / 4096);
    case 0x63: GlobalMemoryStatusEx(&ms); return static_cast<s64>(ms.ullAvailPhys / 4096);
    case 0x06: return 100;                              // _SC_CLK_TCK
    case 0x0b: return 1024;                             // _SC_OPEN_MAX
    case 0x00: return 2097152;                          // _SC_ARG_MAX
    default:
        ABR_TRACE("sysconf", "[sysconf] unknown name 0x%x\n", name);
        return -1;
    }
}
int g_uname(u64 buf) {
    char* u = gptr<char>(buf);
    std::memset(u, 0, 65 * 6);
    std::strcpy(u + 0, "Linux");
    std::strcpy(u + 65, "localhost");
    std::strcpy(u + 130, "5.10.0-abreloaded");
    std::strcpy(u + 195, "#1 SMP PREEMPT");
    std::strcpy(u + 260, "aarch64");
    return 0;
}
int g_gethostname(u64 buf, u64 n) {
    std::snprintf(gptr<char>(buf), n, "localhost");
    return 0;
}
struct GPasswd {
    u64 name, passwd;
    u32 uid, gid;
    u64 gecos, dir, shell;
};
GPasswd g_pw;
u64 g_getpwuid(u32) {
    static char name[] = "u0_a100", empty[] = "", dir[] = "/data", shell[] = "/system/bin/sh";
    g_pw = {gaddr(name), gaddr(empty), 10100, 10100, gaddr(empty), gaddr(dir), gaddr(shell)};
    return gaddr(&g_pw);
}
int g_getpwuid_r(u32 uid, u64 pw, u64, u64, u64 result) {
    std::memcpy(gptr<void>(pw), gptr<void>(g_getpwuid(uid)), sizeof(GPasswd));
    *gptr<u64>(result) = pw;
    return 0;
}

// ---- time ------------------------------------------------------------------------------------
struct GTm {
    s32 sec, min, hour, mday, mon, year, wday, yday, isdst, pad;
    s64 gmtoff;
    u64 zone;
};
char g_tz_utc[] = "UTC";
void to_gtm(const std::tm& t, GTm* g, s64 gmtoff) {
    g->sec = t.tm_sec; g->min = t.tm_min; g->hour = t.tm_hour; g->mday = t.tm_mday; g->mon = t.tm_mon;
    g->year = t.tm_year; g->wday = t.tm_wday; g->yday = t.tm_yday; g->isdst = t.tm_isdst;
    g->gmtoff = gmtoff;
    g->zone = gaddr(g_tz_utc);
}
std::tm from_gtm(const GTm* g) {
    std::tm t{};
    t.tm_sec = g->sec; t.tm_min = g->min; t.tm_hour = g->hour; t.tm_mday = g->mday; t.tm_mon = g->mon;
    t.tm_year = g->year; t.tm_wday = g->wday; t.tm_yday = g->yday; t.tm_isdst = g->isdst;
    return t;
}
u64 g_localtime_r(u64 tp, u64 out) {
    __time64_t t = *gptr<s64>(tp);
    std::tm tm{};
    if (_localtime64_s(&tm, &t)) return 0;
    long tz = 0;
    _get_timezone(&tz);
    to_gtm(tm, gptr<GTm>(out), -tz);
    return out;
}
u64 g_gmtime_r(u64 tp, u64 out) {
    __time64_t t = *gptr<s64>(tp);
    std::tm tm{};
    if (_gmtime64_s(&tm, &t)) return 0;
    to_gtm(tm, gptr<GTm>(out), 0);
    return out;
}
thread_local GTm tl_tm;
u64 g_localtime(u64 tp) { return g_localtime_r(tp, gaddr(&tl_tm)); }
u64 g_gmtime(u64 tp) { return g_gmtime_r(tp, gaddr(&tl_tm)); }
s64 g_mktime(u64 tmp) {
    std::tm t = from_gtm(gptr<GTm>(tmp));
    s64 r = _mktime64(&t);
    long tz = 0;
    _get_timezone(&tz);
    to_gtm(t, gptr<GTm>(tmp), -tz);
    return r;
}
s64 g_time(u64 out) {
    s64 t = clock_now_ns(0) / 1000000000ll;
    if (out) *gptr<s64>(out) = t;
    return t;
}
double g_difftime(s64 a, s64 b) { return static_cast<double>(a - b); }
int g_clock_gettime(int clk, u64 ts) {
    s64 ns;
    if (clk == 2 || clk == 3) {  // process/thread CPU time
        FILETIME c, e, k, u;
        if (clk == 2) GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u);
        else GetThreadTimes(GetCurrentThread(), &c, &e, &k, &u);
        u64 t = ((static_cast<u64>(u.dwHighDateTime) << 32) | u.dwLowDateTime) +
                ((static_cast<u64>(k.dwHighDateTime) << 32) | k.dwLowDateTime);
        ns = static_cast<s64>(t * 100);
    } else {
        ns = clock_now_ns(clk);
    }
    gptr<s64>(ts)[0] = ns / 1000000000ll;
    gptr<s64>(ts)[1] = ns % 1000000000ll;
    return 0;
}
int g_clock_getres(int, u64 ts) {
    if (ts) {
        gptr<s64>(ts)[0] = 0;
        gptr<s64>(ts)[1] = 1;
    }
    return 0;
}
int g_gettimeofday(u64 tv, u64 tz) {
    s64 ns = clock_now_ns(0);
    if (tv) {
        gptr<s64>(tv)[0] = ns / 1000000000ll;
        gptr<s64>(tv)[1] = (ns % 1000000000ll) / 1000;
    }
    if (tz) std::memset(gptr<void>(tz), 0, 8);
    return 0;
}
s64 g_clock() {
    FILETIME c, e, k, u;
    GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u);
    u64 t = ((static_cast<u64>(u.dwHighDateTime) << 32) | u.dwLowDateTime);
    return static_cast<s64>(t / 10);  // CLOCKS_PER_SEC = 1000000
}

// ---- syscall ----------------------------------------------------------------------------------
void h_syscall(cpu::Regs& r, void*) {
    s64 nr = static_cast<s64>(r.x(0));
    u64 a[6] = {r.x(1), r.x(2), r.x(3), r.x(4), r.x(5), r.x(6)};
    s64 res;
    switch (nr) {
    case 98: res = futex_syscall(a[0], static_cast<int>(a[1]), static_cast<u32>(a[2]), a[3], a[4], static_cast<u32>(a[5])); break;
    case 178: res = cpu::self()->tid; break;
    case 172: res = cpu::main_tid(); break;
    case 124: SwitchToThread(); res = 0; break;
    case 131: {  // tgkill
        auto* t = cpu::find_thread(static_cast<int>(a[1]));
        res = t ? cpu::post_signal(t, static_cast<int>(a[2])) : -G_ESRCH;
        break;
    }
    case 278: {  // getrandom
        u8* b = gptr<u8>(a[0]);
        for (u64 i = 0; i < a[1]; i++) b[i] = static_cast<u8>(clock_now_ns(1) * 2654435761ull >> (i % 24));
        res = static_cast<s64>(a[1]);
        break;
    }
    case 113: res = g_clock_gettime(static_cast<int>(a[0]), a[1]); break;
    case 123: {  // sched_getaffinity
        u64 n = std::min<u64>(a[1], 8);
        std::memset(gptr<void>(a[2]), 0, a[1]);
        u64 mask = (1ull << paths_cpu_count()) - 1;
        std::memcpy(gptr<void>(a[2]), &mask, n);
        res = static_cast<s64>(n);
        break;
    }
    case 122: res = 0; break;   // sched_setaffinity
    case 283: res = 0; break;   // membarrier
    case 167: res = g_prctl(static_cast<int>(a[0]), a[1], a[2], a[3], a[4]); break;
    case 233: res = mem::madvise(a[0], a[1], static_cast<int>(a[2])); break;
    default:
        ABR_TRACE("syscall", "[syscall] unsupported syscall %lld from %s\n", (long long)nr, cpu::describe_addr(r.lr()).c_str());
        res = -G_ENOSYS;
        break;
    }
    r.set_x(0, static_cast<u64>(sysret(res)));
}

// ---- dynamic linking ---------------------------------------------------------------------------
const char* kFakeLibs[] = {"libc.so", "libm.so", "libdl.so", "liblog.so", "libandroid.so", "libEGL.so",
                           "libGLESv1_CM.so", "libGLESv2.so", "libGLESv3.so", "libOpenSLES.so", "libaaudio.so",
                           "libmediandk.so", "libz.so", "libnativewindow.so", "libjnigraphics.so", "libc++_shared.so",
                           "libstdc++.so", "libsync.so", "libvulkan.so"};
u8 g_fake_handles[std::size(kFakeLibs)];
thread_local std::string tl_dlerror;
thread_local bool tl_dlerror_set = false;

std::string base_name(const std::string& n) {
    size_t s = n.find_last_of('/');
    return s == std::string::npos ? n : n.substr(s + 1);
}
u64 g_dlopen(u64 name, int) {
    if (!name) return gaddr(&g_fake_handles[0]);
    std::string n = base_name(gstr(name));
    if (n.find(".so") == std::string::npos) n = (n.rfind("lib", 0) == 0 ? n : "lib" + n) + ".so";
    for (elf::Module* m : loaded_modules())
        if (m->name == n) return gaddr(m);
    for (size_t i = 0; i < std::size(kFakeLibs); i++)
        if (n == kFakeLibs[i]) return gaddr(&g_fake_handles[i]);
    if (n == "__Internal.so" || n == "lib__Internal.so") return gaddr(&g_fake_handles[0]);
    ABR_TRACE("dl", "[dl] dlopen(%s) -> not found\n", gstr(name));
    tl_dlerror = std::string("dlopen failed: library \"") + gstr(name) + "\" not found";
    tl_dlerror_set = true;
    return 0;
}
elf::Module* module_of_handle(u64 h) {
    for (elf::Module* m : loaded_modules())
        if (gaddr(m) == h) return m;
    return nullptr;
}
u64 g_dlsym(u64 handle, u64 sym) {
    std::string s = gstr(sym);
    u64 r = 0;
    if (elf::Module* m = module_of_handle(handle)) r = m->lookup(s);
    if (!r) r = imports::resolve(s);
    if (!r && !module_of_handle(handle))
        for (elf::Module* m : loaded_modules())
            if ((r = m->lookup(s))) break;
    if (!r) r = aaudio_fallback(s);
    if (r && s == "il2cpp_add_internal_call" && !g_icall_filter.empty()) r = wrap_add_internal_call(r);
    if (!r) {
        tl_dlerror = "undefined symbol: " + s;
        tl_dlerror_set = true;
    }
    ABR_TRACE("dl", "[dl] dlsym(%s) -> %llx\n", s.c_str(), (unsigned long long)r);
    return r;
}
int g_dlclose(u64) { return 0; }
u64 g_dlerror() {
    if (!tl_dlerror_set) return 0;
    tl_dlerror_set = false;
    static thread_local char buf[512];
    std::snprintf(buf, sizeof buf, "%s", tl_dlerror.c_str());
    return gaddr(buf);
}
std::unordered_map<elf::Module*, char*> g_mod_paths;
std::mutex g_dl_mutex;
char* module_guest_path(elf::Module* m) {
    std::lock_guard lk(g_dl_mutex);
    auto& p = g_mod_paths[m];
    if (!p) p = mem::gstrdup((paths::apk_path().substr(0, paths::apk_path().rfind('/')) + "/lib/arm64/" + m->name).c_str());
    return p;
}
int g_dladdr(u64 addr, u64 info) {
    for (elf::Module* m : loaded_modules()) {
        if (!m->contains(addr)) continue;
        u64* d = gptr<u64>(info);
        d[0] = gaddr(module_guest_path(m));
        d[1] = m->base;
        const std::string* best = nullptr;
        u64 best_addr = 0;
        for (auto& [n, a] : m->exports)
            if (a <= addr && a > best_addr) { best_addr = a; best = &n; }
        d[2] = best ? gaddr(best->c_str()) : 0;
        d[3] = best_addr;
        return 1;
    }
    return 0;
}
struct GPhdrInfo {
    u64 addr, name, phdr;
    u16 phnum;
    u16 pad[3];
    u64 adds, subs, tls_modid, tls_data;
};
int g_dl_iterate_phdr(u64 cb, u64 data) {
    thread_local GPhdrInfo info;
    for (elf::Module* m : loaded_modules()) {
        std::memset(&info, 0, sizeof info);
        info.addr = m->base;
        info.name = gaddr(module_guest_path(m));
        info.phdr = m->phdr;
        info.phnum = m->phnum;
        info.adds = info.subs = loaded_modules().size();
        u64 r = cpu::call(cb, {gaddr(&info), sizeof info, data});
        if (static_cast<s32>(r) != 0) return static_cast<int>(r);
    }
    return 0;
}

// ---- setjmp / longjmp ----------------------------------------------------------------------------
void h_setjmp(cpu::Regs& r, void*) {
    u64* jb = gptr<u64>(r.x(0));
    for (int i = 19; i <= 30; i++) jb[i - 19] = r.x(i);
    jb[12] = r.sp();
    for (int i = 8; i <= 15; i++) {
        u64 lo, hi;
        r.get_v128(i, &lo, &hi);
        jb[13 + (i - 8)] = lo;
    }
    jb[21] = 0x5e7105e7;
    r.set_x(0, 0);
}
void h_longjmp(cpu::Regs& r, void*) {
    u64* jb = gptr<u64>(r.x(0));
    u64 val = r.x(1) & 0xffffffff;
    if (jb[21] != 0x5e7105e7) fatal("longjmp with corrupt jmp_buf");
    for (int i = 19; i <= 30; i++) r.set_x(i, jb[i - 19]);
    r.set_sp(jb[12]);
    for (int i = 8; i <= 15; i++) r.set_v128(i, jb[13 + (i - 8)], 0);
    r.set_x(0, val ? val : 1);
}

// ---- liblog ---------------------------------------------------------------------------------------
int g_log_write(int prio, u64 tag, u64 text) {
    guest_log(prio, tag ? gstr(tag) : "", text ? gstr(text) : "");
    return 1;
}
int g_log_buf_write(int, int prio, u64 tag, u64 text) { return g_log_write(prio, tag, text); }
void h_log_print(cpu::Regs& r, void*) {
    abi::ArgCursor c(r, 3);
    abi::RegVarArgs va(c);
    std::string s = guest_format(gstr(r.x(2)), va);
    guest_log(static_cast<int>(r.x(0)), r.x(1) ? gstr(r.x(1)) : "", s.c_str());
    r.set_x(0, 1);
}
void h_log_vprint(cpu::Regs& r, void*) {
    abi::GuestVaArgs va(r.x(3));
    std::string s = guest_format(gstr(r.x(2)), va);
    guest_log(static_cast<int>(r.x(0)), r.x(1) ? gstr(r.x(1)) : "", s.c_str());
    r.set_x(0, 1);
}
void h_syslog(cpu::Regs& r, void*) {
    abi::ArgCursor c(r, 2);
    abi::RegVarArgs va(c);
    std::string s = guest_format(gstr(r.x(1)), va);
    guest_log(4, "syslog", s.c_str());
}
void g_openlog(u64, int, int) {}
void g_closelog() {}

// ---- networking (offline) ------------------------------------------------------------------------
int g_socket(int, int, int) {
    set_errno(G_EACCES);
    return -1;
}
int g_sock_fail() {
    set_errno(G_EBADF);
    return -1;
}
int g_getaddrinfo(u64, u64, u64, u64 res) {
    if (res) *gptr<u64>(res) = 0;
    return 8;  // EAI_NONAME
}
void g_freeaddrinfo(u64) {}
int g_getnameinfo(u64, u32, u64, u64, u64, u64, int) { return 4; }
u64 g_null() { return 0; }
u32 g_inet_addr(u64) { return 0xffffffffu; }
int g_inet_pton(int, u64, u64) { return 0; }

// ---- zlib ----------------------------------------------------------------------------------------
// Guest z_stream (LP64) vs host z_stream (uLong is 32-bit on Windows).
struct GZStream {
    u64 next_in;
    u32 avail_in, pad0;
    u64 total_in;
    u64 next_out;
    u32 avail_out, pad1;
    u64 total_out;
    u64 msg;
    u64 state;
    u64 zalloc, zfree, opaque;
    s32 data_type, pad2;
    u64 adler;
    u64 reserved;
};
static_assert(sizeof(GZStream) == 112);
z_stream* host_zs(GZStream* g) { return gptr<z_stream>(g->state); }
void zs_in(GZStream* g, z_stream* h) {
    h->next_in = gptr<Bytef>(g->next_in);
    h->avail_in = g->avail_in;
    h->next_out = gptr<Bytef>(g->next_out);
    h->avail_out = g->avail_out;
}
void zs_out(GZStream* g, z_stream* h, u64 in0, u64 out0) {
    g->total_in += gaddr(h->next_in) - in0;
    g->total_out += gaddr(h->next_out) - out0;
    g->next_in = gaddr(h->next_in);
    g->avail_in = h->avail_in;
    g->next_out = gaddr(h->next_out);
    g->avail_out = h->avail_out;
    g->msg = gaddr(h->msg);
    g->adler = h->adler;
    g->data_type = h->data_type;
}
int g_inflateInit2_(u64 strm, int wbits, u64, int) {
    GZStream* g = gptr<GZStream>(strm);
    auto* h = new z_stream();
    int r = inflateInit2(h, wbits);
    if (r != Z_OK) {
        delete h;
        return r;
    }
    g->state = gaddr(h);
    g->total_in = g->total_out = 0;
    g->msg = 0;
    return r;
}
int g_inflate(u64 strm, int flush) {
    GZStream* g = gptr<GZStream>(strm);
    z_stream* h = host_zs(g);
    if (!h) return Z_STREAM_ERROR;
    zs_in(g, h);
    u64 in0 = gaddr(h->next_in), out0 = gaddr(h->next_out);
    int r = inflate(h, flush);
    zs_out(g, h, in0, out0);
    return r;
}
int g_inflateEnd(u64 strm) {
    GZStream* g = gptr<GZStream>(strm);
    z_stream* h = host_zs(g);
    if (!h) return Z_STREAM_ERROR;
    int r = inflateEnd(h);
    delete h;
    g->state = 0;
    return r;
}

}  // namespace

void init_environment() {
    g_environ_var = gaddr(mem::gcalloc(1, 8));
    for (int i = 0; i < 16; i++) g_random16[i] = static_cast<u8>(clock_now_ns(1) >> (i * 3));
    std::lock_guard lk(g_env_mutex);
    g_env = {
        {"PATH", "/product/bin:/apex/com.android.runtime/bin:/system/bin:/system/xbin"},
        {"ANDROID_ROOT", "/system"},
        {"ANDROID_DATA", "/data"},
        {"ANDROID_STORAGE", "/storage"},
        {"EXTERNAL_STORAGE", "/sdcard"},
        {"HOME", paths::files_dir()},
        {"TMPDIR", paths::cache_dir()},
    };
    rebuild_environ();
    auto add = [](const char* n, std::string v) { props().push_back(new Prop{n, std::move(v)}); };
    add("ro.build.version.sdk", "33");
    add("ro.build.version.release", "13");
    add("ro.build.version.codename", "REL");
    add("ro.build.type", "user");
    add("ro.build.tags", "release-keys");
    add("ro.build.fingerprint", "abreloaded/windows/windows:13/TQ3A/1:user/release-keys");
    add("ro.product.model", "Windows PC");
    add("ro.product.manufacturer", "abreloaded");
    add("ro.product.brand", "abreloaded");
    add("ro.product.device", "windows");
    add("ro.product.name", "windows");
    add("ro.product.board", "windows");
    add("ro.product.cpu.abi", "arm64-v8a");
    add("ro.product.cpu.abilist", "arm64-v8a");
    add("ro.product.cpu.abilist64", "arm64-v8a");
    add("ro.hardware", "windows");
    add("ro.board.platform", "windows");
    add("ro.kernel.qemu", "0");
    add("ro.debuggable", "0");
    add("ro.secure", "1");
    add("ro.opengles.version", "196610");
    add("ro.sf.lcd_density", "320");
    add("persist.sys.language", "en");
    add("persist.sys.country", "US");
    add("persist.sys.locale", "en-US");
    add("ro.product.locale", "en-US");
}

void register_libc_misc() {
    ABR_REG("malloc", g_malloc);
    ABR_REG("calloc", g_calloc);
    ABR_REG("realloc", g_realloc);
    ABR_REG("free", g_free);
    ABR_REG("memalign", g_memalign);
    ABR_REG("posix_memalign", g_posix_memalign);
    ABR_REG("mmap", g_mmap);
    ABR_REG("munmap", g_munmap);
    ABR_REG("mprotect", g_mprotect);
    ABR_REG("madvise", g_madvise);
    ABR_REG("msync", g_msync);
    ABR_REG("getpagesize", g_getpagesize);

    ABR_REG("__cxa_atexit", g_cxa_atexit);
    ABR_REG("__cxa_finalize", g_cxa_finalize);
    ABR_REG("__register_atfork", g_register_atfork);
    ABR_REG("exit", g_exit);
    ABR_REG("_exit", g__exit);
    ABR_REG("abort", g_abort);
    ABR_REG("__stack_chk_fail", g_stack_chk_fail);
    ABR_REG("__assert2", g_assert2);
    ABR_REG("android_set_abort_message", g_android_set_abort_message);
    ABR_REG("__errno", g_errno_loc);
    ABR_REG("getpid", g_getpid);
    ABR_REG("gettid", g_gettid);
    ABR_REG("getuid", g_getuid);
    ABR_REG("geteuid", g_getuid);
    ABR_REG("getegid", g_getuid);
    ABR_REG("fork", g_enosys);
    ABR_REG("execl", g_enosys);
    ABR_REG("ptrace", g_enosys);
    ABR_REG("process_vm_readv", g_enosys);
    ABR_REG("waitpid", g_waitpid);
    ABR_REG("getpriority", g_zero);
    ABR_REG("setpriority", g_zero);
    ABR_REG("prctl", g_prctl);

    imports::add_data("environ", 0);  // patched below once g_environ_var exists
    ABR_REG("getenv", g_getenv);
    ABR_REG("setenv", g_setenv);
    ABR_REG("unsetenv", g_unsetenv);
    ABR_REG("__system_property_get", g_prop_get);
    ABR_REG("__system_property_find", g_prop_find);
    ABR_REG("__system_property_read", g_prop_read);
    ABR_REG("getauxval", g_getauxval);
    ABR_REG("sysconf", g_sysconf);
    ABR_REG("uname", g_uname);
    ABR_REG("gethostname", g_gethostname);
    ABR_REG("getpwuid", g_getpwuid);
    ABR_REG("getpwuid_r", g_getpwuid_r);

    ABR_REG("localtime_r", g_localtime_r);
    ABR_REG("gmtime_r", g_gmtime_r);
    ABR_REG("localtime", g_localtime);
    ABR_REG("gmtime", g_gmtime);
    ABR_REG("mktime", g_mktime);
    ABR_REG("time", g_time);
    ABR_REG("difftime", g_difftime);
    ABR_REG("clock_gettime", g_clock_gettime);
    ABR_REG("clock_getres", g_clock_getres);
    ABR_REG("gettimeofday", g_gettimeofday);
    ABR_REG("clock", g_clock);
    imports::add("syscall", &h_syscall);

    ABR_REG("dlopen", g_dlopen);
    ABR_REG("dlsym", g_dlsym);
    ABR_REG("dlclose", g_dlclose);
    ABR_REG("dlerror", g_dlerror);
    ABR_REG("dladdr", g_dladdr);
    ABR_REG("dl_iterate_phdr", g_dl_iterate_phdr);
    imports::add("setjmp", &h_setjmp);
    imports::add("_setjmp", &h_setjmp);
    imports::add("longjmp", &h_longjmp);
    imports::add("_longjmp", &h_longjmp);

    ABR_REG("__android_log_write", g_log_write);
    ABR_REG("__android_log_buf_write", g_log_buf_write);
    imports::add("__android_log_print", &h_log_print);
    imports::add("__android_log_vprint", &h_log_vprint);
    imports::add("syslog", &h_syslog);
    ABR_REG("openlog", g_openlog);
    ABR_REG("closelog", g_closelog);

    ABR_REG("socket", g_socket);
    for (const char* n : {"accept", "bind", "connect", "listen", "recv", "recvfrom", "recvmsg", "send", "sendmsg",
                          "sendto", "setsockopt", "getsockopt", "shutdown", "getpeername", "getsockname"})
        ABR_REG(n, g_sock_fail);
    ABR_REG("getaddrinfo", g_getaddrinfo);
    ABR_REG("freeaddrinfo", g_freeaddrinfo);
    ABR_REG("getnameinfo", g_getnameinfo);
    ABR_REG("gethostbyname", g_null);
    ABR_REG("gethostbyaddr", g_null);
    ABR_REG("inet_ntop", g_null);
    ABR_REG("inet_addr", g_inet_addr);
    ABR_REG("inet_pton", g_inet_pton);
    ABR_REG("if_nametoindex", g_zero);

    ABR_REG("inflateInit2_", g_inflateInit2_);
    ABR_REG("inflate", g_inflate);
    ABR_REG("inflateEnd", g_inflateEnd);

    init_environment();
    imports::add_data("environ", g_environ_var);
}

}  // namespace abr

// libc: strings, memory, ctype, wide chars (32-bit), locale, stdlib conversions.
#include "bionic.h"
#include "memory.h"

#include <windows.h>

#include <algorithm>
#include <bit>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <ctime>
#include <cwctype>
#include <mutex>
#include <vector>

namespace abr {

using gwchar = u32;  // bionic wchar_t is 32-bit

namespace {

// ---- memory/string pass-throughs (u64 = guest pointer) ----------------------
u64 g_memcpy(u64 d, u64 s, u64 n) { std::memcpy(gptr<void>(d), gptr<void>(s), n); return d; }
u64 g_memmove(u64 d, u64 s, u64 n) { std::memmove(gptr<void>(d), gptr<void>(s), n); return d; }
u64 g_memmove_chk(u64 d, u64 s, u64 n, u64 dn) {
    if (n > dn) fatal("__memmove_chk: buffer overflow (%llu > %llu)", (unsigned long long)n, (unsigned long long)dn);
    return g_memmove(d, s, n);
}
u64 g_memset(u64 d, int c, u64 n) { std::memset(gptr<void>(d), c, n); return d; }
int g_memcmp(u64 a, u64 b, u64 n) { return std::memcmp(gptr<void>(a), gptr<void>(b), n); }
u64 g_memchr(u64 s, int c, u64 n) { return gaddr(std::memchr(gptr<void>(s), c, n)); }
u64 g_memrchr(u64 s, int c, u64 n) {
    const u8* p = gptr<u8>(s);
    for (u64 i = n; i > 0; i--)
        if (p[i - 1] == static_cast<u8>(c)) return s + i - 1;
    return 0;
}
u64 g_strlen(u64 s) { return std::strlen(gstr(s)); }
u64 g_strlen_chk(u64 s, u64 max) {
    u64 n = std::strlen(gstr(s));
    if (n >= max) fatal("__strlen_chk: read overflow");
    return n;
}
u64 g_strnlen(u64 s, u64 n) { return strnlen(gstr(s), n); }
int g_strcmp(u64 a, u64 b) { return std::strcmp(gstr(a), gstr(b)); }
int g_strncmp(u64 a, u64 b, u64 n) { return std::strncmp(gstr(a), gstr(b), n); }
int g_strcasecmp(u64 a, u64 b) { return _stricmp(gstr(a), gstr(b)); }
u64 g_strcpy(u64 d, u64 s) { std::strcpy(gptr<char>(d), gstr(s)); return d; }
u64 g_strncpy(u64 d, u64 s, u64 n) { std::strncpy(gptr<char>(d), gstr(s), n); return d; }
u64 g_strcat(u64 d, u64 s) { std::strcat(gptr<char>(d), gstr(s)); return d; }
u64 g_strncat(u64 d, u64 s, u64 n) { std::strncat(gptr<char>(d), gstr(s), n); return d; }
u64 g_strlcpy(u64 d, u64 s, u64 n) {
    u64 len = std::strlen(gstr(s));
    if (n) {
        u64 c = std::min(len, n - 1);
        std::memcpy(gptr<char>(d), gstr(s), c);
        gptr<char>(d)[c] = 0;
    }
    return len;
}
u64 g_strchr(u64 s, int c) { return gaddr(std::strchr(gptr<char>(s), c)); }
u64 g_strrchr(u64 s, int c) { return gaddr(std::strrchr(gptr<char>(s), c)); }
u64 g_strstr(u64 h, u64 n) { return gaddr(std::strstr(gptr<char>(h), gstr(n))); }
u64 g_strcasestr(u64 h, u64 n) {
    const char* hs = gstr(h);
    const char* ns = gstr(n);
    size_t nl = std::strlen(ns);
    for (const char* p = hs; *p; p++)
        if (_strnicmp(p, ns, nl) == 0) return gaddr(p);
    return nl == 0 ? h : 0;
}
u64 g_strspn(u64 s, u64 a) { return std::strspn(gstr(s), gstr(a)); }
u64 g_strcspn(u64 s, u64 a) { return std::strcspn(gstr(s), gstr(a)); }
u64 g_strdup(u64 s) { return gaddr(mem::gstrdup(gstr(s))); }
u64 g_strtok_r(u64 s, u64 delim, u64 saveptr) {
    char** save = gptr<char*>(saveptr);
    char* str = s ? gptr<char>(s) : *save;
    if (!str) return 0;
    str += std::strspn(str, gstr(delim));
    if (!*str) {
        *save = str;
        return 0;
    }
    char* end = str + std::strcspn(str, gstr(delim));
    if (*end) *end++ = 0;
    *save = end;
    return gaddr(str);
}
u64 g_basename(u64 s) {
    const char* p = gstr(s);
    const char* slash = std::strrchr(p, '/');
    return slash ? gaddr(slash + 1) : s;
}
int g_strcoll_l(u64 a, u64 b, u64) { return std::strcmp(gstr(a), gstr(b)); }
u64 g_strxfrm_l(u64 d, u64 s, u64 n, u64) { return g_strlcpy(d, s, n); }

// ---- errors ------------------------------------------------------------------
const char* linux_strerror(int e) {
    static const char* msgs[] = {
        "Success", "Operation not permitted", "No such file or directory", "No such process",
        "Interrupted system call", "I/O error", "No such device or address", "Argument list too long",
        "Exec format error", "Bad file descriptor", "No child processes", "Try again", "Out of memory",
        "Permission denied", "Bad address", "Block device required", "Device or resource busy",
        "File exists", "Cross-device link", "No such device", "Not a directory", "Is a directory",
        "Invalid argument", "File table overflow", "Too many open files", "Not a typewriter",
        "Text file busy", "File too large", "No space left on device", "Illegal seek",
        "Read-only file system", "Too many links", "Broken pipe", "Math argument out of domain",
        "Math result not representable", "Resource deadlock would occur", "File name too long",
        "No record locks available", "Function not implemented", "Directory not empty"};
    if (e >= 0 && e < static_cast<int>(std::size(msgs))) return msgs[e];
    if (e == G_ETIMEDOUT) return "Connection timed out";
    if (e == G_ENOTSUP) return "Operation not supported";
    return "Unknown error";
}
u64 g_strerror(int e) {
    thread_local char buf[96];
    std::snprintf(buf, sizeof buf, "%s", linux_strerror(e));
    return gaddr(buf);
}
int g_strerror_r(int e, u64 buf, u64 n) {
    if (n) {
        std::snprintf(gptr<char>(buf), n, "%s", linux_strerror(e));
    }
    return 0;
}
u64 g_gnu_strerror_r(int e, u64 buf, u64 n) {
    g_strerror_r(e, buf, n);
    return buf;
}

// ---- ctype -------------------------------------------------------------------
int c_isspace(int c) { return c >= 0 && c < 256 && std::isspace(c); }
int c_isdigit_l(int c, u64) { return c >= '0' && c <= '9'; }
int c_isxdigit_l(int c, u64) { return c >= 0 && c < 256 && std::isxdigit(c); }
int c_islower_l(int c, u64) { return c >= 'a' && c <= 'z'; }
int c_isupper_l(int c, u64) { return c >= 'A' && c <= 'Z'; }
int c_tolower_l(int c, u64) { return (c >= 'A' && c <= 'Z') ? c + 32 : c; }
int c_toupper_l(int c, u64) { return (c >= 'a' && c <= 'z') ? c - 32 : c; }

int w_isalpha_l(u32 c, u64) { return c < 0x10000 ? iswalpha(static_cast<wint_t>(c)) != 0 : 1; }
int w_isblank_l(u32 c, u64) { return c == ' ' || c == '\t'; }
int w_iscntrl_l(u32 c, u64) { return c < 0x20 || c == 0x7f; }
int w_isdigit_l(u32 c, u64) { return c >= '0' && c <= '9'; }
int w_islower_l(u32 c, u64) { return c < 0x10000 ? iswlower(static_cast<wint_t>(c)) != 0 : 0; }
int w_isprint_l(u32 c, u64) { return c >= 0x20 && c != 0x7f; }
int w_ispunct_l(u32 c, u64) { return c < 0x80 ? std::ispunct(static_cast<int>(c)) != 0 : 0; }
int w_isspace_l(u32 c, u64) { return c == ' ' || (c >= 9 && c <= 13) || c == 0x85 || c == 0x2028; }
int w_isupper_l(u32 c, u64) { return c < 0x10000 ? iswupper(static_cast<wint_t>(c)) != 0 : 0; }
int w_isxdigit_l(u32 c, u64) { return c < 0x80 && std::isxdigit(static_cast<int>(c)); }
u32 w_towlower(u32 c) { return c < 0x10000 ? towlower(static_cast<wint_t>(c)) : c; }
u32 w_towupper(u32 c) { return c < 0x10000 ? towupper(static_cast<wint_t>(c)) : c; }
u32 w_towlower_l(u32 c, u64) { return w_towlower(c); }
u32 w_towupper_l(u32 c, u64) { return w_towupper(c); }

// ---- UTF-8 <-> UTF-32 ------------------------------------------------------
// Decode one UTF-8 sequence; returns bytes consumed, 0 for NUL, -1 invalid, -2 incomplete.
s64 utf8_decode(const u8* s, u64 n, u32* out) {
    if (n == 0) return -2;
    u8 c = s[0];
    if (c < 0x80) {
        *out = c;
        return c ? 1 : 0;
    }
    int len = (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : 0;
    if (!len) return -1;
    if (n < static_cast<u64>(len)) return -2;
    u32 v = c & (0x7F >> len);
    for (int i = 1; i < len; i++) {
        if ((s[i] & 0xC0) != 0x80) return -1;
        v = (v << 6) | (s[i] & 0x3F);
    }
    *out = v;
    return len;
}
int utf8_encode(u32 c, char* out) {
    if (c < 0x80) { out[0] = static_cast<char>(c); return 1; }
    if (c < 0x800) { out[0] = static_cast<char>(0xC0 | (c >> 6)); out[1] = static_cast<char>(0x80 | (c & 0x3F)); return 2; }
    if (c < 0x10000) {
        out[0] = static_cast<char>(0xE0 | (c >> 12)); out[1] = static_cast<char>(0x80 | ((c >> 6) & 0x3F));
        out[2] = static_cast<char>(0x80 | (c & 0x3F)); return 3;
    }
    if (c < 0x110000) {
        out[0] = static_cast<char>(0xF0 | (c >> 18)); out[1] = static_cast<char>(0x80 | ((c >> 12) & 0x3F));
        out[2] = static_cast<char>(0x80 | ((c >> 6) & 0x3F)); out[3] = static_cast<char>(0x80 | (c & 0x3F)); return 4;
    }
    return -1;
}

u64 g_mbrtowc(u64 pwc, u64 s, u64 n, u64) {
    if (!s) return 0;
    u32 c = 0;
    s64 r = utf8_decode(gptr<u8>(s), n, &c);
    if (r == -1) { set_errno(84 /*EILSEQ*/); return static_cast<u64>(-1); }
    if (r == -2) return static_cast<u64>(-2);
    if (pwc) *gptr<u32>(pwc) = c;
    return static_cast<u64>(r);
}
u64 g_mbrlen(u64 s, u64 n, u64 ps) { return g_mbrtowc(0, s, n, ps); }
int g_mbtowc(u64 pwc, u64 s, u64 n) {
    if (!s) return 0;
    s64 r = static_cast<s64>(g_mbrtowc(pwc, s, n, 0));
    return r < 0 ? -1 : static_cast<int>(r);
}
u64 g_wcrtomb(u64 s, u32 wc, u64) {
    char buf[4];
    if (!s) return 1;
    int n = utf8_encode(wc, buf);
    if (n < 0) { set_errno(84); return static_cast<u64>(-1); }
    std::memcpy(gptr<char>(s), buf, n);
    return n;
}
u32 g_btowc(int c) { return (c >= 0 && c < 0x80) ? static_cast<u32>(c) : 0xFFFFFFFFu; }
int g_wctob(u32 c) { return c < 0x80 ? static_cast<int>(c) : -1; }
u64 g_mbsnrtowcs(u64 dst, u64 srcp, u64 nms, u64 len, u64) {
    const u8* s = *gptr<const u8*>(srcp);
    u64 written = 0, used = 0;
    while (used < nms && (!dst || written < len)) {
        u32 c;
        s64 r = utf8_decode(s + used, nms - used, &c);
        if (r == -1) { set_errno(84); return static_cast<u64>(-1); }
        if (r == -2) break;
        if (r == 0) {
            if (dst) { gptr<u32>(dst)[written] = 0; *gptr<const u8*>(srcp) = nullptr; }
            return written;
        }
        if (dst) gptr<u32>(dst)[written] = c;
        written++;
        used += r;
    }
    if (dst) *gptr<const u8*>(srcp) = s + used;
    return written;
}
u64 g_mbsrtowcs(u64 dst, u64 srcp, u64 len, u64 ps) { return g_mbsnrtowcs(dst, srcp, ~0ull, len, ps); }
u64 g_wcsnrtombs(u64 dst, u64 srcp, u64 nwc, u64 len, u64) {
    const u32* s = *gptr<const u32*>(srcp);
    u64 written = 0;
    u64 i = 0;
    for (; i < nwc; i++) {
        char buf[4];
        if (s[i] == 0) {
            if (dst) { if (written < len) gptr<char>(dst)[written] = 0; *gptr<const u32*>(srcp) = nullptr; }
            return written;
        }
        int n = utf8_encode(s[i], buf);
        if (n < 0) { set_errno(84); return static_cast<u64>(-1); }
        if (dst) {
            if (written + n > len) break;
            std::memcpy(gptr<char>(dst) + written, buf, n);
        }
        written += n;
    }
    if (dst) *gptr<const u32*>(srcp) = s + i;
    return written;
}
u64 g_ctype_get_mb_cur_max() { return 4; }

// ---- wide strings (32-bit) ---------------------------------------------------
u64 g_wcslen(u64 s) { const u32* p = gptr<u32>(s); u64 n = 0; while (p[n]) n++; return n; }
u64 g_wmemchr(u64 s, u32 c, u64 n) { const u32* p = gptr<u32>(s); for (u64 i = 0; i < n; i++) if (p[i] == c) return s + i * 4; return 0; }
int g_wmemcmp(u64 a, u64 b, u64 n) {
    const u32* x = gptr<u32>(a); const u32* y = gptr<u32>(b);
    for (u64 i = 0; i < n; i++) if (x[i] != y[i]) return static_cast<s32>(x[i]) < static_cast<s32>(y[i]) ? -1 : 1;
    return 0;
}
u64 g_wmemcpy(u64 d, u64 s, u64 n) { std::memcpy(gptr<void>(d), gptr<void>(s), n * 4); return d; }
u64 g_wmemmove(u64 d, u64 s, u64 n) { std::memmove(gptr<void>(d), gptr<void>(s), n * 4); return d; }
u64 g_wmemset(u64 d, u32 c, u64 n) { u32* p = gptr<u32>(d); for (u64 i = 0; i < n; i++) p[i] = c; return d; }
int g_wcscoll_l(u64 a, u64 b, u64) {
    const u32* x = gptr<u32>(a); const u32* y = gptr<u32>(b);
    while (*x && *x == *y) { x++; y++; }
    return *x < *y ? -1 : *x > *y ? 1 : 0;
}
u64 g_wcsxfrm_l(u64 d, u64 s, u64 n, u64) {
    u64 len = g_wcslen(s);
    if (n) { u64 c = std::min(len, n - 1); std::memcpy(gptr<u32>(d), gptr<u32>(s), c * 4); gptr<u32>(d)[c] = 0; }
    return len;
}

// Convert a guest wide string prefix to narrow ASCII/UTF-8 for number parsing.
std::string narrow(u64 ws, std::vector<u64>* offsets = nullptr) {
    std::string out;
    const u32* p = gptr<u32>(ws);
    for (u64 i = 0; p[i]; i++) {
        if (p[i] >= 0x80) break;
        out.push_back(static_cast<char>(p[i]));
        if (offsets) offsets->push_back(i);
    }
    return out;
}

// ---- number parsing ------------------------------------------------------------
s64 g_strtoll(u64 s, u64 end, int base) {
    char* e = nullptr;
    errno = 0;
    long long v = std::strtoll(gstr(s), &e, base);
    if (errno == ERANGE) set_errno(G_ERANGE);
    if (end) *gptr<u64>(end) = gaddr(e);
    return v;
}
u64 g_strtoull(u64 s, u64 end, int base) {
    char* e = nullptr;
    errno = 0;
    unsigned long long v = std::strtoull(gstr(s), &e, base);
    if (errno == ERANGE) set_errno(G_ERANGE);
    if (end) *gptr<u64>(end) = gaddr(e);
    return v;
}
s64 g_strtoll_l(u64 s, u64 e, int b, u64) { return g_strtoll(s, e, b); }
u64 g_strtoull_l(u64 s, u64 e, int b, u64) { return g_strtoull(s, e, b); }
double g_strtod(u64 s, u64 end) {
    char* e = nullptr;
    errno = 0;
    double v = std::strtod(gstr(s), &e);
    if (errno == ERANGE) set_errno(G_ERANGE);
    if (end) *gptr<u64>(end) = gaddr(e);
    return v;
}
float g_strtof(u64 s, u64 end) {
    char* e = nullptr;
    float v = std::strtof(gstr(s), &e);
    if (end) *gptr<u64>(end) = gaddr(e);
    return v;
}
int g_atoi(u64 s) { return std::atoi(gstr(s)); }
s64 g_atol(u64 s) { return std::atoll(gstr(s)); }

// IEEE binary64 -> binary128 (AArch64 long double), returned in V0.
void set_quad(cpu::Regs& r, double d) {
    u64 bits = std::bit_cast<u64>(d);
    u64 sign = bits >> 63;
    s64 exp = static_cast<s64>((bits >> 52) & 0x7ff);
    u64 mant = bits & ((1ull << 52) - 1);
    u64 hi = 0, lo = 0;
    if (exp == 0x7ff) {
        hi = (sign << 63) | (0x7fffull << 48) | (mant >> 4);
        lo = mant << 60;
    } else if (exp == 0 && mant == 0) {
        hi = sign << 63;
    } else {
        if (exp == 0) {  // subnormal: normalise
            int shift = std::countl_zero(mant) - 11;
            mant = (mant << shift) & ((1ull << 52) - 1);
            exp = 1 - shift;
        }
        u64 qexp = static_cast<u64>(exp - 1023 + 16383);
        hi = (sign << 63) | (qexp << 48) | (mant >> 4);
        lo = mant << 60;
    }
    r.set_v128(0, lo, hi);
}

void h_strtold(cpu::Regs& r, void*) {
    char* e = nullptr;
    double v = std::strtod(gstr(r.x(0)), &e);
    if (r.x(1)) *gptr<u64>(r.x(1)) = gaddr(e);
    set_quad(r, v);
}

template <typename T, T (*Conv)(const char*, char**, int)>
T wconv_int(u64 s, u64 end, int base) {
    std::vector<u64> offs;
    std::string n = narrow(s, &offs);
    char* e = nullptr;
    T v = Conv(n.c_str(), &e, base);
    if (end) {
        u64 used = static_cast<u64>(e - n.c_str());
        *gptr<u64>(end) = s + 4 * used;
    }
    return v;
}
s64 g_wcstol(u64 s, u64 e, int b) { return wconv_int<long long, std::strtoll>(s, e, b); }
u64 g_wcstoul(u64 s, u64 e, int b) { return wconv_int<unsigned long long, std::strtoull>(s, e, b); }
double g_wcstod(u64 s, u64 end) {
    std::string n = narrow(s);
    char* e = nullptr;
    double v = std::strtod(n.c_str(), &e);
    if (end) *gptr<u64>(end) = s + 4 * static_cast<u64>(e - n.c_str());
    return v;
}
float g_wcstof(u64 s, u64 end) { return static_cast<float>(g_wcstod(s, end)); }
void h_wcstold(cpu::Regs& r, void*) { set_quad(r, g_wcstod(r.x(0), r.x(1))); }

// ---- stdlib misc --------------------------------------------------------------
u64 g_div(int a, int b) {
    int q = b ? a / b : 0, rm = b ? a % b : 0;
    return static_cast<u32>(q) | (static_cast<u64>(static_cast<u32>(rm)) << 32);
}

std::mutex g_rand_mutex;
u64 g_rand48 = 0x1234ABCD330Eull;
s64 g_lrand48() {
    std::lock_guard lk(g_rand_mutex);
    g_rand48 = (g_rand48 * 0x5DEECE66Dull + 0xB) & ((1ull << 48) - 1);
    return static_cast<s64>(g_rand48 >> 17);
}
void g_srand48(s64 seed) {
    std::lock_guard lk(g_rand_mutex);
    g_rand48 = ((static_cast<u64>(seed) & 0xffffffffull) << 16) | 0x330E;
}

// qsort/bsearch call back into guest comparators.
void h_qsort(cpu::Regs& r, void*) {
    u64 base = r.x(0), n = r.x(1), size = r.x(2), cmp = r.x(3);
    if (n < 2 || size == 0) return;
    std::vector<u8> copy(n * size);
    std::memcpy(copy.data(), gptr<void>(base), n * size);
    std::vector<u64> idx(n);
    for (u64 i = 0; i < n; i++) idx[i] = i;
    u8* cbase = copy.data();
    std::stable_sort(idx.begin(), idx.end(), [&](u64 a, u64 b) {
        return static_cast<s32>(cpu::call(cmp, {gaddr(cbase + a * size), gaddr(cbase + b * size)})) < 0;
    });
    for (u64 i = 0; i < n; i++) std::memcpy(gptr<u8>(base) + i * size, cbase + idx[i] * size, size);
}
void h_bsearch(cpu::Regs& r, void*) {
    u64 key = r.x(0), base = r.x(1), n = r.x(2), size = r.x(3), cmp = r.x(4);
    u64 lo = 0, hi = n;
    while (lo < hi) {
        u64 mid = (lo + hi) / 2;
        s32 c = static_cast<s32>(cpu::call(cmp, {key, base + mid * size}));
        if (c == 0) { r.set_x(0, base + mid * size); return; }
        if (c < 0) hi = mid; else lo = mid + 1;
    }
    r.set_x(0, 0);
}

// ---- locale ---------------------------------------------------------------------
struct GLconv {
    u64 ptrs[10];
    char chars[14];
};
GLconv* g_lconv = nullptr;
u64 g_newlocale(int, u64, u64) { return 0x10c0ffee; }
void g_freelocale(u64) {}
u64 g_uselocale(u64) { return 0x10c0ffee; }
u64 g_setlocale(int, u64 l) {
    static char c_locale[] = "C.UTF-8";
    (void)l;
    return gaddr(c_locale);
}
u64 g_localeconv() {
    if (!g_lconv) {
        static char dot[] = ".", empty[] = "";
        g_lconv = new GLconv();
        for (auto& p : g_lconv->ptrs) p = gaddr(empty);
        g_lconv->ptrs[0] = gaddr(dot);
        std::memset(g_lconv->chars, 127, sizeof g_lconv->chars);
    }
    return gaddr(g_lconv);
}

// ---- strftime -------------------------------------------------------------------
struct GTm {
    s32 sec, min, hour, mday, mon, year, wday, yday, isdst, pad;
    s64 gmtoff;
    u64 zone;
};
u64 g_strftime(u64 s, u64 max, u64 fmt, u64 tmp) {
    const GTm* g = gptr<GTm>(tmp);
    std::tm t{};
    t.tm_sec = g->sec; t.tm_min = g->min; t.tm_hour = g->hour; t.tm_mday = g->mday;
    t.tm_mon = g->mon; t.tm_year = g->year; t.tm_wday = g->wday; t.tm_yday = g->yday; t.tm_isdst = g->isdst;
    // Strip GNU/BSD-only flags (%-d, %e on Windows works) conservatively.
    std::string f = gstr(fmt);
    std::string cleaned;
    for (size_t i = 0; i < f.size(); i++) {
        if (f[i] == '%' && i + 1 < f.size() && (f[i + 1] == '-' || f[i + 1] == '_')) { cleaned += '%'; i++; continue; }
        if (f[i] == '%' && i + 1 < f.size() && f[i + 1] == 'z') { cleaned += "+0000"; i++; continue; }
        if (f[i] == '%' && i + 1 < f.size() && f[i + 1] == 'Z') { cleaned += "UTC"; i++; continue; }
        if (f[i] == '%' && i + 1 < f.size() && f[i + 1] == 's') { cleaned += "0"; i++; continue; }
        cleaned += f[i];
    }
    if (max == 0) return 0;
    return std::strftime(gptr<char>(s), max, cleaned.c_str(), &t);
}
u64 g_strftime_l(u64 s, u64 max, u64 fmt, u64 tmp, u64) { return g_strftime(s, max, fmt, tmp); }

// ---- swprintf (32-bit wide) --------------------------------------------------
void h_swprintf(cpu::Regs& r, void*) {
    u64 dst = r.x(0), n = r.x(1);
    std::string fmt;
    {
        const u32* f = gptr<u32>(r.x(2));
        for (u64 i = 0; f[i]; i++) {
            char b[4];
            int k = utf8_encode(f[i], b);
            if (k > 0) fmt.append(b, k);
        }
    }
    abi::ArgCursor c(r, 3);
    abi::RegVarArgs va(c);
    std::string out = guest_format(fmt.c_str(), va);
    u64 w = 0;
    const u8* p = reinterpret_cast<const u8*>(out.data());
    u64 i = 0;
    while (i < out.size() && w + 1 < n) {
        u32 ch;
        s64 k = utf8_decode(p + i, out.size() - i, &ch);
        if (k <= 0) break;
        gptr<u32>(dst)[w++] = ch;
        i += k;
    }
    if (n) gptr<u32>(dst)[w] = 0;
    r.set_x(0, i < out.size() ? static_cast<u64>(-1) : w);
}

}  // namespace

const char* abr_linux_strerror(int e) { return linux_strerror(e); }

void register_libc_string() {
    ABR_REG("memcpy", g_memcpy);
    ABR_REG("memmove", g_memmove);
    ABR_REG("__memmove_chk", g_memmove_chk);
    ABR_REG("memset", g_memset);
    ABR_REG("memcmp", g_memcmp);
    ABR_REG("memchr", g_memchr);
    ABR_REG("memrchr", g_memrchr);
    ABR_REG("strlen", g_strlen);
    ABR_REG("__strlen_chk", g_strlen_chk);
    ABR_REG("strnlen", g_strnlen);
    ABR_REG("strcmp", g_strcmp);
    ABR_REG("strncmp", g_strncmp);
    ABR_REG("strcasecmp", g_strcasecmp);
    ABR_REG("strcpy", g_strcpy);
    ABR_REG("strncpy", g_strncpy);
    ABR_REG("strcat", g_strcat);
    ABR_REG("strncat", g_strncat);
    ABR_REG("strlcpy", g_strlcpy);
    ABR_REG("strchr", g_strchr);
    ABR_REG("strrchr", g_strrchr);
    ABR_REG("strstr", g_strstr);
    ABR_REG("strcasestr", g_strcasestr);
    ABR_REG("strspn", g_strspn);
    ABR_REG("strcspn", g_strcspn);
    ABR_REG("strdup", g_strdup);
    ABR_REG("strtok_r", g_strtok_r);
    ABR_REG("basename", g_basename);
    ABR_REG("strcoll_l", g_strcoll_l);
    ABR_REG("strxfrm_l", g_strxfrm_l);
    ABR_REG("strerror", g_strerror);
    ABR_REG("strerror_r", g_strerror_r);
    ABR_REG("__gnu_strerror_r", g_gnu_strerror_r);

    ABR_REG("isspace", c_isspace);
    ABR_REG("isdigit_l", c_isdigit_l);
    ABR_REG("isxdigit_l", c_isxdigit_l);
    ABR_REG("islower_l", c_islower_l);
    ABR_REG("isupper_l", c_isupper_l);
    ABR_REG("tolower_l", c_tolower_l);
    ABR_REG("toupper_l", c_toupper_l);
    ABR_REG("iswalpha_l", w_isalpha_l);
    ABR_REG("iswblank_l", w_isblank_l);
    ABR_REG("iswcntrl_l", w_iscntrl_l);
    ABR_REG("iswdigit_l", w_isdigit_l);
    ABR_REG("iswlower_l", w_islower_l);
    ABR_REG("iswprint_l", w_isprint_l);
    ABR_REG("iswpunct_l", w_ispunct_l);
    ABR_REG("iswspace_l", w_isspace_l);
    ABR_REG("iswupper_l", w_isupper_l);
    ABR_REG("iswxdigit_l", w_isxdigit_l);
    ABR_REG("towlower", w_towlower);
    ABR_REG("towupper_l", w_towupper_l);
    ABR_REG("towlower_l", w_towlower_l);

    ABR_REG("mbrtowc", g_mbrtowc);
    ABR_REG("mbrlen", g_mbrlen);
    ABR_REG("mbtowc", g_mbtowc);
    ABR_REG("wcrtomb", g_wcrtomb);
    ABR_REG("btowc", g_btowc);
    ABR_REG("wctob", g_wctob);
    ABR_REG("mbsnrtowcs", g_mbsnrtowcs);
    ABR_REG("mbsrtowcs", g_mbsrtowcs);
    ABR_REG("wcsnrtombs", g_wcsnrtombs);
    ABR_REG("__ctype_get_mb_cur_max", g_ctype_get_mb_cur_max);
    ABR_REG("wcslen", g_wcslen);
    ABR_REG("wmemchr", g_wmemchr);
    ABR_REG("wmemcmp", g_wmemcmp);
    ABR_REG("wmemcpy", g_wmemcpy);
    ABR_REG("wmemmove", g_wmemmove);
    ABR_REG("wmemset", g_wmemset);
    ABR_REG("wcscoll_l", g_wcscoll_l);
    ABR_REG("wcsxfrm_l", g_wcsxfrm_l);

    ABR_REG("strtol", g_strtoll);
    ABR_REG("strtoll", g_strtoll);
    ABR_REG("strtoul", g_strtoull);
    ABR_REG("strtoull", g_strtoull);
    ABR_REG("strtoll_l", g_strtoll_l);
    ABR_REG("strtoull_l", g_strtoull_l);
    ABR_REG("strtod", g_strtod);
    ABR_REG("strtof", g_strtof);
    imports::add("strtold", &h_strtold);
    imports::add("strtold_l", &h_strtold);
    ABR_REG("atoi", g_atoi);
    ABR_REG("atol", g_atol);
    ABR_REG("wcstol", g_wcstol);
    ABR_REG("wcstoll", g_wcstol);
    ABR_REG("wcstoul", g_wcstoul);
    ABR_REG("wcstoull", g_wcstoul);
    ABR_REG("wcstod", g_wcstod);
    ABR_REG("wcstof", g_wcstof);
    imports::add("wcstold", &h_wcstold);

    ABR_REG("div", g_div);
    ABR_REG("lrand48", g_lrand48);
    ABR_REG("srand48", g_srand48);
    imports::add("qsort", &h_qsort);
    imports::add("bsearch", &h_bsearch);

    ABR_REG("newlocale", g_newlocale);
    ABR_REG("freelocale", g_freelocale);
    ABR_REG("uselocale", g_uselocale);
    ABR_REG("setlocale", g_setlocale);
    ABR_REG("localeconv", g_localeconv);
    ABR_REG("strftime", g_strftime);
    ABR_REG("strftime_l", g_strftime_l);
    imports::add("swprintf", &h_swprintf);
}

}  // namespace abr

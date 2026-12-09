// libc stdio: FILE streams over the emulated fd table, printf/scanf engines.
#include "bionic.h"
#include "memory.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <map>
#include <mutex>
#include <vector>

namespace abr {

namespace fs {
int open_guest(const std::string& gpath, int flags);
int close_fd(int fd);
s64 write_fd(int fd, const void* buf, u64 len);
s64 read_fd(int fd, void* buf, u64 len);
s64 lseek_fd(int fd, s64 off, int whence);
}  // namespace fs

// =============================================================================
// printf engine
std::string guest_format(const char* fmt, abi::VarArgs& va) {
    std::string out;
    char spec[64], tmp[512];
    for (const char* p = fmt; *p; p++) {
        if (*p != '%') {
            out.push_back(*p);
            continue;
        }
        const char* start = p++;
        if (*p == '%') {
            out.push_back('%');
            continue;
        }
        std::string flags;
        while (*p && std::strchr("-+ #0'", *p)) {
            if (*p != '\'') flags.push_back(*p);
            p++;
        }
        int width = -1, prec = -1;
        if (*p == '*') {
            width = static_cast<int>(va.next_int());
            if (width < 0) {
                flags.push_back('-');
                width = -width;
            }
            p++;
        } else {
            while (*p >= '0' && *p <= '9') width = (width < 0 ? 0 : width * 10) + (*p++ - '0');
        }
        if (*p == '.') {
            p++;
            prec = 0;
            if (*p == '*') {
                prec = static_cast<int>(va.next_int());
                p++;
            } else {
                while (*p >= '0' && *p <= '9') prec = prec * 10 + (*p++ - '0');
            }
        }
        int len = 0;  // 0 int, -1 short, -2 char, 1 long, 2 long long, 3 long double
        for (;;) {
            if (*p == 'h') { len = (len == -1) ? -2 : -1; p++; }
            else if (*p == 'l') { len = (len == 1) ? 2 : 1; p++; }
            else if (*p == 'q' || *p == 'j' || *p == 'z' || *p == 't') { len = 2; p++; }
            else if (*p == 'L') { len = 3; p++; }
            else break;
        }
        char conv = *p;
        if (!conv) break;
        auto make_spec = [&](const char* lenmod, char c) {
            std::string s = "%" + flags;
            if (width >= 0) s += std::to_string(width);
            if (prec >= 0) s += "." + std::to_string(prec);
            s += lenmod;
            s.push_back(c);
            std::snprintf(spec, sizeof spec, "%s", s.c_str());
        };
        switch (conv) {
        case 'd':
        case 'i': {
            s64 v = static_cast<s64>(va.next_int());
            if (len == 0) v = static_cast<s32>(v);
            else if (len == -1) v = static_cast<s16>(v);
            else if (len == -2) v = static_cast<s8>(v);
            make_spec("ll", 'd');
            std::snprintf(tmp, sizeof tmp, spec, static_cast<long long>(v));
            out += tmp;
            break;
        }
        case 'u':
        case 'o':
        case 'x':
        case 'X': {
            u64 v = va.next_int();
            if (len == 0) v = static_cast<u32>(v);
            else if (len == -1) v = static_cast<u16>(v);
            else if (len == -2) v = static_cast<u8>(v);
            make_spec("ll", conv);
            std::snprintf(tmp, sizeof tmp, spec, static_cast<unsigned long long>(v));
            out += tmp;
            break;
        }
        case 'p': {
            u64 v = va.next_int();
            std::snprintf(tmp, sizeof tmp, "0x%llx", static_cast<unsigned long long>(v));
            if (width > static_cast<int>(std::strlen(tmp))) {
                std::string pad(width - std::strlen(tmp), ' ');
                out += flags.find('-') != std::string::npos ? std::string(tmp) + pad : pad + tmp;
            } else {
                out += tmp;
            }
            break;
        }
        case 'c': {
            int v = static_cast<int>(va.next_int());
            make_spec("", 'c');
            std::snprintf(tmp, sizeof tmp, spec, v);
            out += tmp;
            break;
        }
        case 's': {
            u64 v = va.next_int();
            std::string s;
            if (!v) s = "(null)";
            else if (len >= 1) {  // %ls: 32-bit wide
                const u32* w = gptr<u32>(v);
                for (u64 i = 0; w[i] && (prec < 0 || static_cast<int>(i) < prec); i++)
                    s.push_back(w[i] < 0x80 ? static_cast<char>(w[i]) : '?');
            } else {
                const char* c = gstr(v);
                s = prec >= 0 ? std::string(c, strnlen(c, prec)) : std::string(c);
            }
            if (width > static_cast<int>(s.size())) {
                std::string pad(width - s.size(), ' ');
                s = flags.find('-') != std::string::npos ? s + pad : pad + s;
            }
            out += s;
            break;
        }
        case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': case 'a': case 'A': {
            double v = va.next_double();
            make_spec("", conv);
            int n = std::snprintf(tmp, sizeof tmp, spec, v);
            if (n >= static_cast<int>(sizeof tmp)) {
                std::vector<char> big(n + 1);
                std::snprintf(big.data(), big.size(), spec, v);
                out += big.data();
            } else if (n > 0) {
                out += tmp;
            }
            break;
        }
        case 'n': {
            u64 ptr = va.next_int();
            if (ptr) *gptr<s32>(ptr) = static_cast<s32>(out.size());
            break;
        }
        case 'm': {
            out += abr_linux_strerror(get_errno());
            break;
        }
        default:
            out.append(start, p + 1);
            break;
        }
    }
    return out;
}

// =============================================================================
// scanf engine
int guest_scan(const char* in, const char* fmt, abi::VarArgs& va, int* consumed) {
    const char* s = in;
    int assigned = 0;
    bool any_input = false;
    for (const char* f = fmt; *f; f++) {
        if (std::isspace(static_cast<u8>(*f))) {
            while (std::isspace(static_cast<u8>(*s))) s++;
            continue;
        }
        if (*f != '%') {
            if (*s != *f) break;
            s++;
            continue;
        }
        f++;
        if (*f == '%') {
            while (std::isspace(static_cast<u8>(*s))) s++;
            if (*s != '%') break;
            s++;
            continue;
        }
        bool suppress = false;
        if (*f == '*') {
            suppress = true;
            f++;
        }
        int width = 0;
        while (*f >= '0' && *f <= '9') width = width * 10 + (*f++ - '0');
        int len = 0;
        for (;;) {
            if (*f == 'h') { len = len == -1 ? -2 : -1; f++; }
            else if (*f == 'l') { len = len == 1 ? 2 : 1; f++; }
            else if (*f == 'z' || *f == 'j' || *f == 't' || *f == 'q') { len = 2; f++; }
            else if (*f == 'L') { len = 3; f++; }
            else break;
        }
        char c = *f;
        if (!c) break;
        if (c == 'n') {
            if (!suppress) {
                u64 p = va.next_int();
                *gptr<s32>(p) = static_cast<s32>(s - in);
            }
            continue;
        }
        if (c != 'c' && c != '[') while (std::isspace(static_cast<u8>(*s))) s++;
        if (!*s) {
            if (!any_input && assigned == 0) assigned = -1;
            break;
        }
        std::string field;
        auto take = [&](auto pred) {
            int lim = width ? width : 1 << 30;
            while (*s && lim-- > 0 && pred(*s)) field.push_back(*s++);
        };
        if (c == 'd' || c == 'i' || c == 'u' || c == 'x' || c == 'X' || c == 'o' || c == 'p') {
            int base = (c == 'd' || c == 'u') ? 10 : (c == 'o') ? 8 : (c == 'i') ? 0 : 16;
            bool first = true;
            take([&](char ch) {
                bool ok = std::isxdigit(static_cast<u8>(ch)) || ((ch == '-' || ch == '+') && first) ||
                          ((ch == 'x' || ch == 'X') && (field == "0" || field == "-0" || field == "+0"));
                if (base == 10 && std::isalpha(static_cast<u8>(ch))) ok = false;
                first = false;
                return ok;
            });
            if (field.empty() || field == "-" || field == "+") break;
            any_input = true;
            if (!suppress) {
                u64 p = va.next_int();
                u64 v = (c == 'd' || c == 'i') ? static_cast<u64>(std::strtoll(field.c_str(), nullptr, base))
                                               : std::strtoull(field.c_str(), nullptr, base);
                if (c == 'p' || len >= 1) *gptr<u64>(p) = v;
                else if (len == -1) *gptr<u16>(p) = static_cast<u16>(v);
                else if (len == -2) *gptr<u8>(p) = static_cast<u8>(v);
                else *gptr<u32>(p) = static_cast<u32>(v);
                assigned++;
            }
        } else if (std::strchr("fFeEgGaA", c)) {
            take([](char ch) { return std::isdigit(static_cast<u8>(ch)) || std::strchr("+-.eEinfatyINFATYxXpP", ch); });
            char* end = nullptr;
            double v = std::strtod(field.c_str(), &end);
            if (field.empty() || end == field.c_str()) break;
            s -= field.size() - (end - field.c_str());
            any_input = true;
            if (!suppress) {
                u64 p = va.next_int();
                if (len >= 1) *gptr<double>(p) = v;
                else *gptr<float>(p) = static_cast<float>(v);
                assigned++;
            }
        } else if (c == 's') {
            take([](char ch) { return !std::isspace(static_cast<u8>(ch)); });
            if (field.empty()) break;
            any_input = true;
            if (!suppress) {
                u64 p = va.next_int();
                std::memcpy(gptr<char>(p), field.c_str(), field.size() + 1);
                assigned++;
            }
        } else if (c == 'c') {
            int n = width ? width : 1;
            for (int i = 0; i < n && *s; i++) field.push_back(*s++);
            if (static_cast<int>(field.size()) < n) break;
            any_input = true;
            if (!suppress) {
                u64 p = va.next_int();
                std::memcpy(gptr<char>(p), field.data(), field.size());
                assigned++;
            }
        } else if (c == '[') {
            f++;
            bool neg = false;
            if (*f == '^') {
                neg = true;
                f++;
            }
            std::string set;
            if (*f == ']') set.push_back(*f++);
            while (*f && *f != ']') set.push_back(*f++);
            auto in_set = [&](char ch) {
                for (size_t i = 0; i < set.size(); i++) {
                    if (i + 2 < set.size() && set[i + 1] == '-') {
                        if (ch >= set[i] && ch <= set[i + 2]) return true;
                        i += 2;
                    } else if (set[i] == ch) {
                        return true;
                    }
                }
                return false;
            };
            take([&](char ch) { return in_set(ch) != neg; });
            if (field.empty()) break;
            any_input = true;
            if (!suppress) {
                u64 p = va.next_int();
                std::memcpy(gptr<char>(p), field.c_str(), field.size() + 1);
                assigned++;
            }
        } else {
            break;
        }
    }
    if (consumed) *consumed = static_cast<int>(s - in);
    return assigned;
}

// =============================================================================
// FILE emulation
namespace {

constexpr u32 kFileMagic = 0xF11EF11E;
constexpr u64 kSfSize = 152;

struct GFile {
    u32 magic = kFileMagic;
    int fd = -1;
    bool eof = false, err = false;
    bool is_std = false;
    std::vector<u8> rbuf;
    size_t rpos = 0, rlen = 0;
    std::string line;  // pending output for std streams
    std::mutex m;
};

u8* g_sF = nullptr;  // bionic __sF[3]
GFile* g_std[3] = {};
u64 g_stdout_var = 0, g_stderr_var = 0, g_stdin_var = 0;

GFile* file_of(u64 p) {
    if (g_sF && p >= gaddr(g_sF) && p < gaddr(g_sF) + 3 * kSfSize) return g_std[(p - gaddr(g_sF)) / kSfSize];
    GFile* f = gptr<GFile>(p);
    if (!f || f->magic != kFileMagic) return nullptr;
    return f;
}

void flush_read(GFile& f) {
    if (f.rlen > f.rpos) fs::lseek_fd(f.fd, -static_cast<s64>(f.rlen - f.rpos), 1);
    f.rpos = f.rlen = 0;
}

s64 file_write(GFile& f, const void* data, u64 n) {
    if (f.is_std) {
        f.line.append(static_cast<const char*>(data), n);
        size_t nl;
        while ((nl = f.line.find('\n')) != std::string::npos) {
            guest_log(f.fd == 2 ? 6 : 4, f.fd == 2 ? "stderr" : "stdout", f.line.substr(0, nl).c_str());
            f.line.erase(0, nl + 1);
        }
        return static_cast<s64>(n);
    }
    flush_read(f);
    s64 r = fs::write_fd(f.fd, data, n);
    if (r < 0) f.err = true;
    return r;
}

bool fill(GFile& f) {
    if (f.rpos < f.rlen) return true;
    if (f.rbuf.empty()) f.rbuf.resize(64 * 1024);
    s64 r = fs::read_fd(f.fd, f.rbuf.data(), f.rbuf.size());
    if (r <= 0) {
        if (r == 0) f.eof = true;
        else f.err = true;
        f.rpos = f.rlen = 0;
        return false;
    }
    f.rpos = 0;
    f.rlen = static_cast<size_t>(r);
    return true;
}

u64 file_read(GFile& f, void* out, u64 n) {
    u64 got = 0;
    u8* o = static_cast<u8*>(out);
    while (got < n) {
        if (f.rpos >= f.rlen) {
            // Large reads bypass the buffer.
            if (n - got >= 64 * 1024) {
                s64 r = fs::read_fd(f.fd, o + got, n - got);
                if (r <= 0) {
                    if (r == 0) f.eof = true; else f.err = true;
                    break;
                }
                got += r;
                continue;
            }
            if (!fill(f)) break;
        }
        u64 c = std::min<u64>(n - got, f.rlen - f.rpos);
        std::memcpy(o + got, f.rbuf.data() + f.rpos, c);
        f.rpos += c;
        got += c;
    }
    return got;
}

int parse_mode(const char* mode) {
    int fl = 0;
    bool plus = std::strchr(mode, '+') != nullptr;
    switch (mode[0]) {
    case 'r': fl = plus ? 2 : 0; break;
    case 'w': fl = (plus ? 2 : 1) | 0x40 | 0x200; break;
    case 'a': fl = (plus ? 2 : 1) | 0x40 | 0x400; break;
    default: return -1;
    }
    return fl;
}

u64 make_file(int fd) {
    auto* f = new GFile();
    f->fd = fd;
    return gaddr(f);
}

u64 g_fopen(u64 path, u64 mode) {
    int fl = parse_mode(gstr(mode));
    if (fl < 0) {
        set_errno(G_EINVAL);
        return 0;
    }
    int fd = fs::open_guest(gstr(path), fl);
    if (fd < 0) {
        set_errno(-fd);
        ABR_TRACE("io", "[io] fopen %s (%s) failed errno %d\n", gstr(path), gstr(mode), -fd);
        return 0;
    }
    return make_file(fd);
}
u64 g_fdopen(int fd, u64) { return make_file(fd); }
int g_fclose(u64 fp) {
    GFile* f = file_of(fp);
    if (!f) return -1;
    if (f->is_std) return 0;
    fs::close_fd(f->fd);
    f->magic = 0;
    delete f;
    return 0;
}
int g_fileno(u64 fp) {
    GFile* f = file_of(fp);
    return f ? f->fd : -1;
}
u64 g_fread(u64 buf, u64 size, u64 n, u64 fp) {
    GFile* f = file_of(fp);
    if (!f || size == 0) return 0;
    std::lock_guard lk(f->m);
    return file_read(*f, gptr<void>(buf), size * n) / size;
}
u64 g_fwrite(u64 buf, u64 size, u64 n, u64 fp) {
    GFile* f = file_of(fp);
    if (!f || size == 0) return 0;
    std::lock_guard lk(f->m);
    s64 r = file_write(*f, gptr<void>(buf), size * n);
    return r < 0 ? 0 : static_cast<u64>(r) / size;
}
int g_fgetc(u64 fp) {
    GFile* f = file_of(fp);
    if (!f) return -1;
    std::lock_guard lk(f->m);
    u8 c;
    return file_read(*f, &c, 1) == 1 ? c : -1;
}
u64 g_fgets(u64 buf, int n, u64 fp) {
    GFile* f = file_of(fp);
    if (!f || n <= 0) return 0;
    std::lock_guard lk(f->m);
    char* b = gptr<char>(buf);
    int i = 0;
    while (i < n - 1) {
        u8 c;
        if (file_read(*f, &c, 1) != 1) break;
        b[i++] = static_cast<char>(c);
        if (c == '\n') break;
    }
    if (i == 0) return 0;
    b[i] = 0;
    return buf;
}
int g_fputc(int c, u64 fp) {
    GFile* f = file_of(fp);
    if (!f) return -1;
    std::lock_guard lk(f->m);
    char ch = static_cast<char>(c);
    return file_write(*f, &ch, 1) == 1 ? static_cast<u8>(c) : -1;
}
int g_fputs(u64 s, u64 fp) {
    GFile* f = file_of(fp);
    if (!f) return -1;
    std::lock_guard lk(f->m);
    return file_write(*f, gptr<char>(s), std::strlen(gstr(s))) < 0 ? -1 : 1;
}
int g_puts(u64 s) {
    std::string line = std::string(gstr(s)) + "\n";
    std::lock_guard lk(g_std[1]->m);
    file_write(*g_std[1], line.data(), line.size());
    return 1;
}
int g_fflush(u64 fp) {
    if (!fp) return 0;
    GFile* f = file_of(fp);
    if (f && !f->is_std) {
        std::lock_guard lk(f->m);
        flush_read(*f);
    }
    return 0;
}
int g_feof(u64 fp) {
    GFile* f = file_of(fp);
    return f && f->eof;
}
int g_ferror(u64 fp) {
    GFile* f = file_of(fp);
    return f && f->err;
}
void g_clearerr(u64 fp) {
    if (GFile* f = file_of(fp)) f->eof = f->err = false;
}
int g_fseek(u64 fp, s64 off, int whence) {
    GFile* f = file_of(fp);
    if (!f) return -1;
    std::lock_guard lk(f->m);
    flush_read(*f);
    f->eof = false;
    s64 r = fs::lseek_fd(f->fd, off, whence);
    if (r < 0) {
        set_errno(static_cast<int>(-r));
        return -1;
    }
    return 0;
}
s64 g_ftell(u64 fp) {
    GFile* f = file_of(fp);
    if (!f) return -1;
    std::lock_guard lk(f->m);
    s64 pos = fs::lseek_fd(f->fd, 0, 1);
    return pos < 0 ? -1 : pos - static_cast<s64>(f->rlen - f->rpos);
}
void g_setbuf(u64, u64) {}

// ---- formatted output -------------------------------------------------------------
void out_to_file(u64 fp, const std::string& s, cpu::Regs& r) {
    GFile* f = file_of(fp);
    if (!f) {
        r.set_x(0, static_cast<u64>(-1));
        return;
    }
    std::lock_guard lk(f->m);
    file_write(*f, s.data(), s.size());
    r.set_x(0, s.size());
}
u64 store_snprintf(u64 buf, u64 n, const std::string& s) {
    if (n) {
        u64 c = std::min<u64>(n - 1, s.size());
        std::memcpy(gptr<char>(buf), s.data(), c);
        gptr<char>(buf)[c] = 0;
    }
    return s.size();
}

void h_printf(cpu::Regs& r, void*) {
    abi::ArgCursor c(r, 1);
    abi::RegVarArgs va(c);
    out_to_file(gaddr(g_sF) + kSfSize, guest_format(gstr(r.x(0)), va), r);
}
void h_vprintf(cpu::Regs& r, void*) {
    abi::GuestVaArgs va(r.x(1));
    out_to_file(gaddr(g_sF) + kSfSize, guest_format(gstr(r.x(0)), va), r);
}
void h_fprintf(cpu::Regs& r, void*) {
    abi::ArgCursor c(r, 2);
    abi::RegVarArgs va(c);
    out_to_file(r.x(0), guest_format(gstr(r.x(1)), va), r);
}
void h_vfprintf(cpu::Regs& r, void*) {
    abi::GuestVaArgs va(r.x(2));
    out_to_file(r.x(0), guest_format(gstr(r.x(1)), va), r);
}
void h_sprintf(cpu::Regs& r, void*) {
    abi::ArgCursor c(r, 2);
    abi::RegVarArgs va(c);
    std::string s = guest_format(gstr(r.x(1)), va);
    std::memcpy(gptr<char>(r.x(0)), s.c_str(), s.size() + 1);
    r.set_x(0, s.size());
}
void h_snprintf(cpu::Regs& r, void*) {
    abi::ArgCursor c(r, 3);
    abi::RegVarArgs va(c);
    r.set_x(0, store_snprintf(r.x(0), r.x(1), guest_format(gstr(r.x(2)), va)));
}
void h_vsnprintf(cpu::Regs& r, void*) {
    abi::GuestVaArgs va(r.x(3));
    r.set_x(0, store_snprintf(r.x(0), r.x(1), guest_format(gstr(r.x(2)), va)));
}
void h_vsnprintf_chk(cpu::Regs& r, void*) {
    abi::GuestVaArgs va(r.x(5));
    r.set_x(0, store_snprintf(r.x(0), r.x(1), guest_format(gstr(r.x(4)), va)));
}
void h_vasprintf(cpu::Regs& r, void*) {
    abi::GuestVaArgs va(r.x(2));
    std::string s = guest_format(gstr(r.x(1)), va);
    char* d = static_cast<char*>(mem::gmalloc(s.size() + 1));
    std::memcpy(d, s.c_str(), s.size() + 1);
    *gptr<u64>(r.x(0)) = gaddr(d);
    r.set_x(0, s.size());
}
void h_sscanf(cpu::Regs& r, void*) {
    abi::ArgCursor c(r, 2);
    abi::RegVarArgs va(c);
    r.set_x(0, static_cast<u64>(static_cast<s64>(guest_scan(gstr(r.x(0)), gstr(r.x(1)), va))));
}
void h_vsscanf(cpu::Regs& r, void*) {
    abi::GuestVaArgs va(r.x(2));
    r.set_x(0, static_cast<u64>(static_cast<s64>(guest_scan(gstr(r.x(0)), gstr(r.x(1)), va))));
}
void h_fscanf(cpu::Regs& r, void*) {
    GFile* f = file_of(r.x(0));
    if (!f) {
        r.set_x(0, static_cast<u64>(-1));
        return;
    }
    std::lock_guard lk(f->m);
    flush_read(*f);
    s64 pos = fs::lseek_fd(f->fd, 0, 1);
    std::string buf(16384, '\0');
    s64 got = fs::read_fd(f->fd, buf.data(), buf.size() - 1);
    if (got <= 0) {
        f->eof = true;
        r.set_x(0, static_cast<u64>(-1));
        return;
    }
    buf.resize(static_cast<size_t>(got));
    abi::ArgCursor c(r, 2);
    abi::RegVarArgs va(c);
    int used = 0;
    int n = guest_scan(buf.c_str(), gstr(r.x(1)), va, &used);
    fs::lseek_fd(f->fd, pos + used, 0);
    r.set_x(0, static_cast<u64>(static_cast<s64>(n)));
}

}  // namespace

void guest_log(int prio, const char* tag, const char* msg) {
    static const char kPrio[] = "??VDIWEF";
    char p = (prio >= 0 && prio < 8) ? kPrio[prio] : '?';
    if (prio < 3 && !trace_enabled("verbose")) return;
    logf("[%c/%s] %s\n", p, tag ? tag : "", msg ? msg : "");
}

void register_libc_stdio() {
    g_sF = static_cast<u8*>(mem::gcalloc(3, kSfSize));
    for (int i = 0; i < 3; i++) {
        g_std[i] = new GFile();
        g_std[i]->fd = i;
        g_std[i]->is_std = true;
    }
    static u64 vars[3];
    for (int i = 0; i < 3; i++) vars[i] = gaddr(g_sF) + i * kSfSize;
    imports::add_data("__sF", gaddr(g_sF));
    imports::add_data("stdin", gaddr(&vars[0]));
    imports::add_data("stdout", gaddr(&vars[1]));
    imports::add_data("stderr", gaddr(&vars[2]));

    ABR_REG("fopen", g_fopen);
    ABR_REG("fdopen", g_fdopen);
    ABR_REG("fclose", g_fclose);
    ABR_REG("fileno", g_fileno);
    ABR_REG("fread", g_fread);
    ABR_REG("fwrite", g_fwrite);
    ABR_REG("fgetc", g_fgetc);
    ABR_REG("getc", g_fgetc);
    ABR_REG("fgets", g_fgets);
    ABR_REG("fputc", g_fputc);
    ABR_REG("putc", g_fputc);
    ABR_REG("fputs", g_fputs);
    ABR_REG("puts", g_puts);
    ABR_REG("fflush", g_fflush);
    ABR_REG("feof", g_feof);
    ABR_REG("ferror", g_ferror);
    ABR_REG("clearerr", g_clearerr);
    ABR_REG("fseek", g_fseek);
    ABR_REG("fseeko", g_fseek);
    ABR_REG("ftell", g_ftell);
    ABR_REG("ftello", g_ftell);
    ABR_REG("setbuf", g_setbuf);
    imports::add("printf", &h_printf);
    imports::add("vprintf", &h_vprintf);
    imports::add("fprintf", &h_fprintf);
    imports::add("vfprintf", &h_vfprintf);
    imports::add("sprintf", &h_sprintf);
    imports::add("snprintf", &h_snprintf);
    imports::add("vsnprintf", &h_vsnprintf);
    imports::add("__vsnprintf_chk", &h_vsnprintf_chk);
    imports::add("vasprintf", &h_vasprintf);
    imports::add("sscanf", &h_sscanf);
    imports::add("vsscanf", &h_vsscanf);
    imports::add("fscanf", &h_fscanf);
}

}  // namespace abr

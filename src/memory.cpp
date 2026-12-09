#include "memory.h"

#include <windows.h>

#include <algorithm>
#include <map>
#include <mutex>

namespace abr::fs {
s64 pread_fd(int fd, void* buf, u64 len, s64 off);
}

namespace abr::mem {

namespace {

constexpr u64 kPage = 0x1000;
constexpr u64 kGran = 0x10000;  // VirtualAlloc reservation granularity

struct Reservation {
    u64 size;
};

std::mutex g_mutex;
std::map<u64, Reservation> g_res;  // base -> reservation we own
HANDLE g_heap = nullptr;

u64 page_up(u64 v) { return (v + kPage - 1) & ~(kPage - 1); }
u64 page_down(u64 v) { return v & ~(kPage - 1); }

// Find reservation containing addr; returns g_res.end() if none.
std::map<u64, Reservation>::iterator find_res(u64 addr) {
    auto it = g_res.upper_bound(addr);
    if (it == g_res.begin()) return g_res.end();
    --it;
    if (addr >= it->first && addr < it->first + it->second.size) return it;
    return g_res.end();
}

bool commit_rw(u64 addr, u64 len) {
    return VirtualAlloc(gptr<void>(addr), len, MEM_COMMIT, PAGE_READWRITE) != nullptr;
}

// Apply fn(base, len) to each sub-range of [addr, addr+len) split on Windows allocation boundaries.
template <typename F>
bool for_each_alloc(u64 addr, u64 len, F&& fn) {
    u64 end = addr + len;
    bool ok = true;
    while (addr < end) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery(gptr<void>(addr), &mbi, sizeof mbi)) return false;
        u64 rend = gaddr(mbi.BaseAddress) + mbi.RegionSize;
        u64 chunk = std::min(end, rend) - addr;
        if (!fn(addr, chunk, mbi)) ok = false;
        addr += chunk;
    }
    return ok;
}

}  // namespace

void init() {
    g_heap = GetProcessHeap();
}

u64 mmap(u64 addr, u64 len, int prot, int flags, int fd, s64 off, int* err) {
    *err = 0;
    if (len == 0) {
        *err = 22;  // EINVAL
        return GMAP_FAILED;
    }
    len = page_up(len);
    const bool anon = (flags & GMAP_ANONYMOUS) || fd < 0;
    const bool fixed = (flags & (GMAP_FIXED | GMAP_FIXED_NOREPLACE)) != 0;
    u64 result = 0;
    {
        std::lock_guard lk(g_mutex);
        if (fixed) {
            if (addr & (kPage - 1)) {
                *err = 22;
                return GMAP_FAILED;
            }
            auto it = find_res(addr);
            if (it != g_res.end() && addr + len <= it->first + it->second.size) {
                // Replace pages inside our own reservation: discard, then commit fresh zero pages.
                VirtualFree(gptr<void>(addr), len, MEM_DECOMMIT);
                if (prot != GPROT_NONE && !commit_rw(addr, len)) {
                    *err = 12;
                    return GMAP_FAILED;
                }
                result = addr;
            } else if ((addr & (kGran - 1)) == 0) {
                u64 rlen = (len + kGran - 1) & ~(kGran - 1);
                void* p = VirtualAlloc(gptr<void>(addr), rlen,
                                       MEM_RESERVE | (prot != GPROT_NONE ? MEM_COMMIT : 0),
                                       prot != GPROT_NONE ? PAGE_READWRITE : PAGE_NOACCESS);
                if (!p) {
                    *err = 12;
                    return GMAP_FAILED;
                }
                g_res[addr] = {rlen};
                result = addr;
            } else {
                *err = 12;
                return GMAP_FAILED;
            }
        } else {
            u64 rlen = (len + kGran - 1) & ~(kGran - 1);
            DWORD type = MEM_RESERVE | (prot != GPROT_NONE ? MEM_COMMIT : 0);
            DWORD wprot = prot != GPROT_NONE ? PAGE_READWRITE : PAGE_NOACCESS;
            void* p = nullptr;
            if (addr && (addr & (kGran - 1)) == 0) p = VirtualAlloc(gptr<void>(addr), rlen, type, wprot);
            if (!p) p = VirtualAlloc(nullptr, rlen, type, wprot);
            if (!p) {
                *err = 12;
                return GMAP_FAILED;
            }
            result = gaddr(p);
            g_res[result] = {rlen};
        }
    }
    if (!anon) {
        s64 got = abr::fs::pread_fd(fd, gptr<void>(result), len, off);
        if (got < 0) {
            munmap(result, len);
            *err = 9;  // EBADF
            return GMAP_FAILED;
        }
    }
    return result;
}

int munmap(u64 addr, u64 len) {
    if (addr & (kPage - 1)) return -22;
    len = page_up(len);
    std::lock_guard lk(g_mutex);
    u64 end = addr + len;
    auto it = g_res.upper_bound(addr);
    if (it != g_res.begin()) --it;
    while (it != g_res.end() && it->first < end) {
        u64 rb = it->first, re = rb + it->second.size;
        if (re <= addr) {
            ++it;
            continue;
        }
        u64 b = std::max(addr, rb), e = std::min(end, re);
        if (b == rb && e == re) {
            VirtualFree(gptr<void>(rb), 0, MEM_RELEASE);
            it = g_res.erase(it);
            continue;
        }
        VirtualFree(gptr<void>(b), e - b, MEM_DECOMMIT);
        ++it;
    }
    return 0;
}

int mprotect(u64 addr, u64 len, int prot) {
    u64 b = page_down(addr), e = page_up(addr + len);
    if (e <= b) return 0;
    bool ok = for_each_alloc(b, e - b, [&](u64 a, u64 n, const MEMORY_BASIC_INFORMATION& mbi) {
        if (mbi.State == MEM_FREE) return false;
        if (prot == GPROT_NONE) {
            if (mbi.State != MEM_COMMIT) return true;
            DWORD old;
            return VirtualProtect(gptr<void>(a), n, PAGE_NOACCESS, &old) != 0;
        }
        if (mbi.State == MEM_RESERVE) return commit_rw(a, n);
        DWORD old;
        if (mbi.Protect == PAGE_READWRITE) return true;
        if (mbi.Protect == PAGE_EXECUTE_READWRITE) return true;
        return VirtualProtect(gptr<void>(a), n, PAGE_READWRITE, &old) != 0;
    });
    return ok ? 0 : -12;
}

int madvise(u64 addr, u64 len, int advice) {
    constexpr int MADV_DONTNEED = 4, MADV_FREE = 8;
    if (advice != MADV_DONTNEED && advice != MADV_FREE) return 0;
    u64 b = page_down(addr), e = page_up(addr + len);
    std::lock_guard lk(g_mutex);
    auto it = find_res(b);
    if (it == g_res.end() || e > it->first + it->second.size) return 0;
    // Linux zero-fills private anonymous pages after MADV_DONTNEED. Only touch committed pages.
    for_each_alloc(b, e - b, [&](u64 a, u64 n, const MEMORY_BASIC_INFORMATION& mbi) {
        if (mbi.State == MEM_COMMIT && mbi.Protect == PAGE_READWRITE) {
            VirtualFree(gptr<void>(a), n, MEM_DECOMMIT);
            commit_rw(a, n);
        }
        return true;
    });
    return 0;
}

u64 mremap(u64 old_addr, u64 old_len, u64 new_len, int flags, u64, int* err) {
    constexpr int MREMAP_MAYMOVE = 1;
    old_len = page_up(old_len);
    new_len = page_up(new_len);
    if (new_len <= old_len) {
        if (new_len < old_len) munmap(old_addr + new_len, old_len - new_len);
        return old_addr;
    }
    if (!(flags & MREMAP_MAYMOVE)) {
        *err = 12;
        return GMAP_FAILED;
    }
    u64 n = mmap(0, new_len, GPROT_READ | GPROT_WRITE, GMAP_PRIVATE | GMAP_ANONYMOUS, -1, 0, err);
    if (n == GMAP_FAILED) return n;
    std::memcpy(gptr<void>(n), gptr<void>(old_addr), old_len);
    munmap(old_addr, old_len);
    return n;
}

u64 map_image(u64 size) {
    int err;
    return mmap(0, size, GPROT_READ | GPROT_WRITE, GMAP_PRIVATE | GMAP_ANONYMOUS, -1, 0, &err);
}

// ---- guest heap -------------------------------------------------------------
// Each block is preceded by a 16-byte header {offset to raw HeapAlloc block, user size}.
namespace {
struct HeapHdr {
    u64 offset;
    u64 size;
};
inline HeapHdr* hdr_of(const void* p) { return reinterpret_cast<HeapHdr*>(const_cast<u8*>(static_cast<const u8*>(p)) - sizeof(HeapHdr)); }
}  // namespace

void* gmemalign(u64 align, u64 size) {
    if (align < 16) align = 16;
    if (align & (align - 1)) return nullptr;
    u64 total = size + align + sizeof(HeapHdr);
    u8* raw = static_cast<u8*>(HeapAlloc(g_heap, 0, total));
    if (!raw) return nullptr;
    u64 user = (gaddr(raw) + sizeof(HeapHdr) + align - 1) & ~(align - 1);
    HeapHdr* h = hdr_of(gptr<void>(user));
    h->offset = user - gaddr(raw);
    h->size = size;
    return gptr<void>(user);
}

void* gmalloc(u64 size) {
    u8* raw = static_cast<u8*>(HeapAlloc(g_heap, 0, size + sizeof(HeapHdr)));
    if (!raw) return nullptr;
    HeapHdr* h = reinterpret_cast<HeapHdr*>(raw);
    h->offset = sizeof(HeapHdr);
    h->size = size;
    return raw + sizeof(HeapHdr);
}

void* gcalloc(u64 n, u64 size) {
    if (size && n > ~0ull / size) return nullptr;
    u64 total = n * size;
    u8* raw = static_cast<u8*>(HeapAlloc(g_heap, HEAP_ZERO_MEMORY, total + sizeof(HeapHdr)));
    if (!raw) return nullptr;
    HeapHdr* h = reinterpret_cast<HeapHdr*>(raw);
    h->offset = sizeof(HeapHdr);
    h->size = total;
    return raw + sizeof(HeapHdr);
}

void gfree(void* p) {
    if (!p) return;
    HeapHdr* h = hdr_of(p);
    HeapFree(g_heap, 0, static_cast<u8*>(p) - h->offset);
}

void* grealloc(void* p, u64 size) {
    if (!p) return gmalloc(size);
    if (size == 0) {
        gfree(p);
        return nullptr;
    }
    HeapHdr* h = hdr_of(p);
    if (h->offset == sizeof(HeapHdr)) {
        u8* raw = static_cast<u8*>(HeapReAlloc(g_heap, 0, reinterpret_cast<u8*>(h), size + sizeof(HeapHdr)));
        if (!raw) return nullptr;
        reinterpret_cast<HeapHdr*>(raw)->size = size;
        return raw + sizeof(HeapHdr);
    }
    void* n = gmalloc(size);
    if (!n) return nullptr;
    std::memcpy(n, p, std::min<u64>(size, h->size));
    gfree(p);
    return n;
}

u64 gusable_size(const void* p) { return p ? hdr_of(p)->size : 0; }

char* gstrdup(const char* s) {
    size_t n = std::strlen(s) + 1;
    char* d = static_cast<char*>(gmalloc(n));
    if (d) std::memcpy(d, s, n);
    return d;
}

bool readable(u64 addr, u64 len) {
    if (len == 0) return true;
    return for_each_alloc(addr, len, [](u64, u64, const MEMORY_BASIC_INFORMATION& mbi) {
        if (mbi.State != MEM_COMMIT) return false;
        DWORD p = mbi.Protect & 0xff;
        return p != PAGE_NOACCESS && p != 0 && !(mbi.Protect & PAGE_GUARD);
    });
}

}  // namespace abr::mem

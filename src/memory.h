// Guest memory services. Guest virtual addresses are host virtual addresses
// (dynarmic fastmem base 0), so everything here hands out plain host memory.
#pragma once

#include "common.h"

namespace abr::mem {

constexpr int GPROT_NONE = 0, GPROT_READ = 1, GPROT_WRITE = 2, GPROT_EXEC = 4;
constexpr int GMAP_SHARED = 0x01, GMAP_PRIVATE = 0x02, GMAP_FIXED = 0x10, GMAP_ANONYMOUS = 0x20,
              GMAP_NORESERVE = 0x4000, GMAP_FIXED_NOREPLACE = 0x100000;
constexpr u64 GMAP_FAILED = ~0ull;

void init();

// mmap emulation. Returns GMAP_FAILED and sets *err (Linux errno) on failure.
u64 mmap(u64 addr, u64 len, int prot, int flags, int fd, s64 off, int* err);
int munmap(u64 addr, u64 len);
int mprotect(u64 addr, u64 len, int prot);
int madvise(u64 addr, u64 len, int advice);
u64 mremap(u64 old_addr, u64 old_len, u64 new_len, int flags, u64 new_addr, int* err);

// Reserve an address range for an ELF image (all committed RW).
u64 map_image(u64 size);

// Guest heap (malloc family). Thread-safe.
void* gmalloc(u64 size);
void* gcalloc(u64 n, u64 size);
void* grealloc(void* p, u64 size);
void* gmemalign(u64 align, u64 size);
void gfree(void* p);
u64 gusable_size(const void* p);
char* gstrdup(const char* s);

// Is [addr, addr+len) readable host memory? (Slow; for diagnostics only.)
bool readable(u64 addr, u64 len);

}  // namespace abr::mem

// Shared types and logging for the Windows wrapper.
#pragma once

#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>

namespace abr {

using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using s8 = std::int8_t;
using s16 = std::int16_t;
using s32 = std::int32_t;
using s64 = std::int64_t;

void log_open(const std::string& path);
void logf(const char* fmt, ...);
void logv(const char* fmt, va_list ap);
[[noreturn]] void fatal(const char* fmt, ...);

// Verbose trace categories toggled from the command line (--trace=a,b,...).
bool trace_enabled(const char* category);
void trace_enable(const std::string& list);

#define ABR_TRACE(cat, ...)                 \
    do {                                    \
        if (::abr::trace_enabled(cat))      \
            ::abr::logf(__VA_ARGS__);       \
    } while (0)

template <typename T>
inline T* gptr(u64 addr) { return reinterpret_cast<T*>(static_cast<uintptr_t>(addr)); }
inline u64 gaddr(const void* p) { return static_cast<u64>(reinterpret_cast<uintptr_t>(p)); }

}  // namespace abr

/* Replacement for dynarmic's backend/x64/perf_map.cpp (copied over it at configure time by
 * windows/CMakeLists.txt). Upstream only implements perf maps on Linux; this version forwards
 * block registrations to an optional hook so the wrapper's --profile can attribute samples in
 * JIT code to guest addresses. With no hook installed it does nothing.
 *
 * Based on the dynarmic project, Copyright (c) 2018 MerryMage, SPDX-License-Identifier: 0BSD
 */

#include "dynarmic/backend/x64/perf_map.h"

#include <atomic>
#include <cstddef>

extern "C" {
using abr_perf_map_fn = void (*)(const void* start, const void* end, const char* name, std::size_t name_len);
std::atomic<abr_perf_map_fn> abr_perf_map_hook{nullptr};
}

namespace Dynarmic::Backend::X64 {

namespace detail {
void PerfMapRegister(const void* start, const void* end, std::string_view friendly_name) {
    if (abr_perf_map_fn fn = abr_perf_map_hook.load(std::memory_order_relaxed))
        fn(start, end, friendly_name.data(), friendly_name.size());
}
}  // namespace detail

void PerfMapClear() {}

}  // namespace Dynarmic::Backend::X64

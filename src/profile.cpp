// --profile: sampling profiler for performance work. A host thread periodically
// suspends every guest thread, records its host RIP and attributes it to JIT code
// (anything outside a loaded image), a symbol in this executable, or a system
// module. A report is logged for every window of samples.
#include "common.h"
#include "cpu.h"

#include <windows.h>
#include <dbghelp.h>
#include <timeapi.h>

#include <algorithm>
#include <atomic>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace abr {

namespace {

// JIT block map filled through dynarmic's perf-map hook (windows/patches/dynarmic_perf_map.cpp).
struct JitBlock {
    uintptr_t end;
    u64 guest_pc;      // 0 for dynarmic's own helper routines
    std::string name;  // helper name when guest_pc == 0
};
std::mutex g_blocks_mutex;
std::map<uintptr_t, JitBlock> g_blocks;

void on_jit_block(const void* start, const void* end, const char* name, size_t len) {
    std::string n(name, len);
    u64 pc = 0;
    if (n.rfind("a64_", 0) == 0) pc = std::strtoull(n.c_str() + 4, nullptr, 16);
    std::lock_guard lk(g_blocks_mutex);
    g_blocks[reinterpret_cast<uintptr_t>(start)] = {reinterpret_cast<uintptr_t>(end), pc, pc ? std::string() : n};
}

const JitBlock* find_block(u64 rip) {
    auto it = g_blocks.upper_bound(static_cast<uintptr_t>(rip));
    if (it == g_blocks.begin()) return nullptr;
    --it;
    return rip < it->second.end ? &it->second : nullptr;
}

struct Sample {
    u64 rip;
    int tid;
};

std::string symbolize(u64 rip) {
    HMODULE mod = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(rip), &mod))
        return "[JIT code]";
    char mod_path[MAX_PATH] = {};
    GetModuleFileNameA(mod, mod_path, MAX_PATH);
    const char* base = std::strrchr(mod_path, '\\');
    std::string m = base ? base + 1 : mod_path;
    alignas(SYMBOL_INFO) char buf[sizeof(SYMBOL_INFO) + 256];
    auto* si = reinterpret_cast<SYMBOL_INFO*>(buf);
    si->SizeOfStruct = sizeof(SYMBOL_INFO);
    si->MaxNameLen = 255;
    DWORD64 disp = 0;
    if (SymFromAddr(GetCurrentProcess(), rip, &disp, si)) return m + "!" + si->Name;
    return m;
}

bool is_wait(const std::string& s) {
    static const char* waits[] = {"NtWaitFor", "NtDelayExecution", "ZwDelayExecution", "ZwWaitFor", "NtRemoveIoCompletion",
                                  "WaitOnAddress", "NtAlertThreadByThreadId", "RtlSleepConditionVariable",
                                  "NtUserMsgWaitForMultipleObjects", "NtSignalAndWaitForSingleObject",
                                  "NtWaitForAlertByThreadId", "SleepConditionVariable"};
    for (const char* w : waits)
        if (s.find(w) != std::string::npos) return true;
    return false;
}

void report(std::vector<Sample>& samples, int window, int period_ms) {
    std::map<u64, std::string> sym_cache;
    std::map<std::string, int> by_fn;
    std::map<int, std::pair<int, int>> by_thread;  // tid -> (busy, total)
    int busy = 0, jit = 0;
    for (auto& s : samples) {
        auto it = sym_cache.find(s.rip);
        if (it == sym_cache.end()) it = sym_cache.emplace(s.rip, symbolize(s.rip)).first;
        const std::string& name = it->second;
        auto& th = by_thread[s.tid];
        th.second++;
        if (is_wait(name)) continue;
        th.first++;
        busy++;
        if (name == "[JIT code]") jit++;
        by_fn[name]++;
    }
    logf("[profile] window %d: %zu samples (%d ms period), %d busy, %.1f%% of busy in JIT code\n", window,
         samples.size(), period_ms, busy, busy ? 100.0 * jit / busy : 0.0);
    int compile = 0, shims = 0;
    for (auto& [n, c] : by_fn) {
        if (n.find("Dynarmic::") != std::string::npos || n.find("Xbyak") != std::string::npos ||
            n.find("tsl::") != std::string::npos || n.find("boost::") != std::string::npos ||
            n.find("mcl::") != std::string::npos || n.find("Zydis") != std::string::npos)
            compile += c;
        else if (n.find("!abr::") != std::string::npos)
            shims += c;
    }
    logf("[profile]   categories: JIT code %.1f%%, JIT compiler %.1f%%, wrapper %.1f%%, other %.1f%%\n",
         busy ? 100.0 * jit / busy : 0.0, busy ? 100.0 * compile / busy : 0.0, busy ? 100.0 * shims / busy : 0.0,
         busy ? 100.0 * (busy - jit - compile - shims) / busy : 0.0);
    std::vector<std::pair<int, std::string>> top;
    for (auto& [n, c] : by_fn) top.push_back({c, n});
    std::sort(top.rbegin(), top.rend());
    for (size_t i = 0; i < top.size() && i < 25; i++)
        logf("[profile]   %5.1f%%  %s\n", busy ? 100.0 * top[i].first / busy : 0.0, top[i].second.c_str());
    std::vector<std::pair<int, int>> threads;
    for (auto& [tid, c] : by_thread) threads.push_back({c.first, tid});
    std::sort(threads.rbegin(), threads.rend());
    std::string line;
    for (size_t i = 0; i < threads.size() && i < 10; i++) {
        cpu::GuestThread* t = cpu::find_thread(threads[i].second);
        char b[96];
        std::snprintf(b, sizeof b, " %s(%d):%d", t ? t->name : "?", threads[i].second, threads[i].first);
        line += b;
    }
    logf("[profile]   busy samples per thread:%s\n", line.c_str());

    // Hottest guest code (JIT samples mapped back to the ARM64 block they belong to).
    std::map<u64, int> by_pc;
    int unmapped = 0;
    {
        std::lock_guard lk(g_blocks_mutex);
        for (auto& s : samples) {
            if (sym_cache[s.rip] != "[JIT code]") continue;
            const JitBlock* b = find_block(s.rip);
            if (b && b->guest_pc) by_pc[b->guest_pc]++;
            else unmapped++;
        }
    }
    std::vector<std::pair<int, u64>> hot;
    for (auto& [pc, c] : by_pc) hot.push_back({c, pc});
    std::sort(hot.rbegin(), hot.rend());
    for (size_t i = 0; i < hot.size() && i < 20; i++)
        logf("[profile]   guest %5.1f%%  %s\n", jit ? 100.0 * hot[i].first / jit : 0.0, cpu::describe_addr(hot[i].second).c_str());
    if (unmapped) logf("[profile]   guest %5.1f%%  (dispatcher/helpers)\n", jit ? 100.0 * unmapped / jit : 0.0);
}

}  // namespace

extern "C" std::atomic<void (*)(const void*, const void*, const char*, size_t)> abr_perf_map_hook;

void start_profiler(int window_seconds) {
    abr_perf_map_hook = &on_jit_block;
    std::thread([window_seconds] {
        SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
        SymInitialize(GetCurrentProcess(), nullptr, TRUE);
        constexpr int kPeriodMs = 2;
        timeBeginPeriod(1);
        std::vector<Sample> samples;
        std::vector<std::pair<int, HANDLE>> threads;
        ULONGLONG window_start = GetTickCount64();
        int window = 0;
        for (;;) {
            threads.clear();
            cpu::for_each_thread(
                [](cpu::GuestThread* t, void* u) {
                    if (t->prof_handle) static_cast<std::vector<std::pair<int, HANDLE>>*>(u)->push_back({t->tid, t->prof_handle});
                },
                &threads);
            for (auto& [tid, h] : threads) {
                if (SuspendThread(h) == static_cast<DWORD>(-1)) continue;
                CONTEXT ctx{};
                ctx.ContextFlags = CONTEXT_CONTROL;
                bool ok = GetThreadContext(h, &ctx);
                ResumeThread(h);
                if (ok) samples.push_back({ctx.Rip, tid});  // allocate only after resuming
            }
            Sleep(kPeriodMs);
            if (GetTickCount64() - window_start >= static_cast<ULONGLONG>(window_seconds) * 1000) {
                report(samples, window++, kPeriodMs);
                samples.clear();
                window_start = GetTickCount64();
            }
        }
    }).detach();
}

}  // namespace abr

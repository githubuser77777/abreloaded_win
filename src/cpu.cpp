#include "cpu.h"

#include "memory.h"

#include <windows.h>

#include <dynarmic/interface/A64/a64.h>
#include <dynarmic/interface/A64/config.h>
#include <dynarmic/interface/exclusive_monitor.h>

#include <bit>
#include <map>
#include <optional>

namespace abr::cpu {

namespace A64 = Dynarmic::A64;

bool g_accurate = false;
using Dynarmic::HaltReason;

namespace {

constexpr int kMaxProcs = 256;
constexpr u32 kSvcReturn = 0xFFFF;
constexpr u32 kNumStubs = 0x10000;
constexpr HaltReason kHaltReturn = HaltReason::UserDefined1;
constexpr HaltReason kHaltSignal = HaltReason::UserDefined2;
constexpr HaltReason kHaltExit = HaltReason::UserDefined3;

Dynarmic::ExclusiveMonitor* g_monitor = nullptr;
std::mutex g_proc_mutex;
std::vector<int> g_free_procs;

u64 g_stub_base = 0;
struct SvcEntry {
    SvcFn fn = nullptr;
    void* user = nullptr;
    const char* name = nullptr;
};
SvcEntry* g_svcs = nullptr;
std::atomic<u32> g_next_svc{1};

std::mutex g_threads_mutex;
std::map<int, GuestThread*> g_threads;
std::atomic<int> g_next_tid{0};
int g_main_tid = 0;
thread_local GuestThread* tl_thread = nullptr;

std::mutex g_sig_mutex;
SigAction g_sigactions[kNumSig];

std::string (*g_describer)(u64) = nullptr;

u64 g_qpf = 1;
constexpr u64 kCntFreq = 19200000;

}  // namespace

// ---------------------------------------------------------------------------
// SEH-guarded memory accessors used when fastmem falls back to callbacks.
namespace {
template <typename T>
bool safe_read(u64 a, T* out) {
    __try {
        *out = *reinterpret_cast<volatile T*>(static_cast<uintptr_t>(a));
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
template <typename T>
bool safe_write(u64 a, T v) {
    __try {
        *reinterpret_cast<volatile T*>(static_cast<uintptr_t>(a)) = v;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
template <typename T>
bool safe_cas(u64 a, T v, T expected, bool* ok) {
    __try {
        if constexpr (sizeof(T) == 1)
            *ok = (T)_InterlockedCompareExchange8(reinterpret_cast<volatile char*>(a), (char)v, (char)expected) == expected;
        else if constexpr (sizeof(T) == 2)
            *ok = (T)_InterlockedCompareExchange16(reinterpret_cast<volatile short*>(a), (short)v, (short)expected) == expected;
        else if constexpr (sizeof(T) == 4)
            *ok = (T)_InterlockedCompareExchange(reinterpret_cast<volatile long*>(a), (long)v, (long)expected) == expected;
        else
            *ok = (T)_InterlockedCompareExchange64(reinterpret_cast<volatile long long*>(a), (long long)v, (long long)expected) == expected;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
bool safe_cas128(u64 a, const A64::Vector& v, const A64::Vector& expected, bool* ok) {
    __try {
        long long cmp[2] = {(long long)expected[0], (long long)expected[1]};
        *ok = _InterlockedCompareExchange128(reinterpret_cast<volatile long long*>(a), (long long)v[1], (long long)v[0], cmp) != 0;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Run a host import implementation; returns false (with fault details) if it faulted,
// typically because the guest passed an invalid pointer.
int capture_fault(EXCEPTION_POINTERS* ep, u32* code, u64* addr) {
    *code = ep->ExceptionRecord->ExceptionCode;
    *addr = ep->ExceptionRecord->NumberParameters > 1 ? ep->ExceptionRecord->ExceptionInformation[1] : 0;
    return *code == 0xE06D7363u ? EXCEPTION_CONTINUE_SEARCH : EXCEPTION_EXECUTE_HANDLER;
}
bool invoke_guarded(SvcFn fn, Regs& r, void* user, u32* code, u64* addr) {
    __try {
        fn(r, user);
        return true;
    } __except (capture_fault(GetExceptionInformation(), code, addr)) {
        return false;
    }
}

// C++ exceptions from host code must never unwind through JIT frames.
bool invoke_checked(SvcFn fn, Regs& r, void* user, u32* code, u64* addr, std::string* what) {
    try {
        return invoke_guarded(fn, r, user, code, addr);
    } catch (const std::exception& e) {
        *what = e.what();
    } catch (...) {
        *what = "unknown C++ exception";
    }
    *code = 0xE06D7363u;
    return false;
}
}  // namespace

struct Callbacks;

struct Ctx {
    GuestThread* t = nullptr;
    int depth = 0;
    int proc = -1;
    bool returned = false;
    std::unique_ptr<Callbacks> cb;
    std::unique_ptr<A64::Jit> jit;
    ~Ctx();
};

[[noreturn]] void guest_fault(Ctx& c, u64 vaddr, bool write, const char* what) {
    char why[256];
    std::snprintf(why, sizeof why, "%s %s at 0x%llx", what, write ? "write" : "read", (unsigned long long)vaddr);
    dump_state(c, why);
    fatal("guest memory fault: %s", why);
}

struct Callbacks final : A64::UserCallbacks {
    Ctx* c;
    explicit Callbacks(Ctx* ctx) : c(ctx) {}

    template <typename T>
    T rd(u64 a) {
        T v{};
        if (!safe_read<T>(a, &v)) guest_fault(*c, a, false, "data");
        return v;
    }
    template <typename T>
    void wr(u64 a, T v) {
        if (!safe_write<T>(a, v)) guest_fault(*c, a, true, "data");
    }

    std::optional<u32> MemoryReadCode(A64::VAddr a) override {
        u32 v;
        if (!safe_read<u32>(a, &v)) return std::nullopt;
        return v;
    }
    u8 MemoryRead8(A64::VAddr a) override { return rd<u8>(a); }
    u16 MemoryRead16(A64::VAddr a) override { return rd<u16>(a); }
    u32 MemoryRead32(A64::VAddr a) override { return rd<u32>(a); }
    u64 MemoryRead64(A64::VAddr a) override { return rd<u64>(a); }
    A64::Vector MemoryRead128(A64::VAddr a) override { return {rd<u64>(a), rd<u64>(a + 8)}; }
    void MemoryWrite8(A64::VAddr a, u8 v) override { wr<u8>(a, v); }
    void MemoryWrite16(A64::VAddr a, u16 v) override { wr<u16>(a, v); }
    void MemoryWrite32(A64::VAddr a, u32 v) override { wr<u32>(a, v); }
    void MemoryWrite64(A64::VAddr a, u64 v) override { wr<u64>(a, v); }
    void MemoryWrite128(A64::VAddr a, A64::Vector v) override {
        wr<u64>(a, v[0]);
        wr<u64>(a + 8, v[1]);
    }
    template <typename T>
    bool cas(u64 a, T v, T e) {
        bool ok = false;
        if (!safe_cas<T>(a, v, e, &ok)) guest_fault(*c, a, true, "exclusive");
        return ok;
    }
    bool MemoryWriteExclusive8(A64::VAddr a, u8 v, u8 e) override { return cas<u8>(a, v, e); }
    bool MemoryWriteExclusive16(A64::VAddr a, u16 v, u16 e) override { return cas<u16>(a, v, e); }
    bool MemoryWriteExclusive32(A64::VAddr a, u32 v, u32 e) override { return cas<u32>(a, v, e); }
    bool MemoryWriteExclusive64(A64::VAddr a, u64 v, u64 e) override { return cas<u64>(a, v, e); }
    bool MemoryWriteExclusive128(A64::VAddr a, A64::Vector v, A64::Vector e) override {
        bool ok = false;
        if (!safe_cas128(a, v, e, &ok)) guest_fault(*c, a, true, "exclusive128");
        return ok;
    }

    void InterpreterFallback(A64::VAddr pc, size_t n) override {
        u32 insn = 0;
        safe_read<u32>(pc, &insn);
        dump_state(*c, "interpreter fallback");
        fatal("dynarmic cannot execute instruction 0x%08x at %s (%zu insns)", insn, describe_addr(pc).c_str(), n);
    }

    void CallSVC(u32 swi) override;

    void ExceptionRaised(A64::VAddr pc, A64::Exception e) override {
        switch (e) {
        case A64::Exception::Yield:
        case A64::Exception::SendEvent:
        case A64::Exception::SendEventLocal:
            return;
        case A64::Exception::WaitForEvent:
        case A64::Exception::WaitForInterrupt:
            SwitchToThread();
            return;
        default: break;
        }
        u32 insn = 0;
        safe_read<u32>(pc, &insn);
        char why[160];
        std::snprintf(why, sizeof why, "exception %d at pc (insn 0x%08x)", static_cast<int>(e), insn);
        c->jit->SetPC(pc);
        dump_state(*c, why);
        fatal("guest raised exception %d at %s (insn 0x%08x)", static_cast<int>(e), describe_addr(pc).c_str(), insn);
    }

    void AddTicks(u64) override {}
    u64 GetTicksRemaining() override { return ~0ull; }
    u64 GetCNTPCT() override {
        LARGE_INTEGER q;
        QueryPerformanceCounter(&q);
        u64 hi;
        u64 lo = _umul128(static_cast<u64>(q.QuadPart), kCntFreq, &hi);
        u64 rem;
        return _udiv128(hi, lo, g_qpf, &rem);
    }
};

Ctx::~Ctx() {
    jit.reset();
    if (proc >= 0) {
        std::lock_guard lk(g_proc_mutex);
        g_free_procs.push_back(proc);
    }
}

GuestThread::GuestThread() = default;
GuestThread::~GuestThread() = default;

// ---------------------------------------------------------------------------
u64 Regs::x(int i) const { return c_.jit->GetRegister(i); }
void Regs::set_x(int i, u64 v) { c_.jit->SetRegister(i, v); }
double Regs::d(int i) const {
    auto v = c_.jit->GetVectors()[i];
    return std::bit_cast<double>(v[0]);
}
float Regs::s(int i) const {
    auto v = c_.jit->GetVectors()[i];
    return std::bit_cast<float>(static_cast<u32>(v[0]));
}
void Regs::set_d(int i, double v) { c_.jit->SetVector(i, {std::bit_cast<u64>(v), 0}); }
void Regs::set_s(int i, float v) { c_.jit->SetVector(i, {std::bit_cast<u32>(v), 0}); }
void Regs::set_v128(int i, u64 lo, u64 hi) { c_.jit->SetVector(i, {lo, hi}); }
void Regs::get_v128(int i, u64* lo, u64* hi) const {
    auto v = c_.jit->GetVectors()[i];
    *lo = v[0];
    *hi = v[1];
}
u64 Regs::sp() const { return c_.jit->GetSP(); }
void Regs::set_sp(u64 v) { c_.jit->SetSP(v); }
void Regs::set_pc(u64 v) { c_.jit->SetPC(v); }
u64 Regs::pc() const { return c_.jit->GetPC(); }

// ---------------------------------------------------------------------------
namespace {

Ctx& get_ctx(GuestThread* t, int depth) {
    std::lock_guard lk(t->ctx_mutex);
    while (static_cast<int>(t->ctxs.size()) <= depth) {
        auto c = std::make_unique<Ctx>();
        c->t = t;
        c->depth = static_cast<int>(t->ctxs.size());
        {
            std::lock_guard pl(g_proc_mutex);
            if (g_free_procs.empty()) fatal("too many concurrent guest CPU contexts (> %d)", kMaxProcs);
            c->proc = g_free_procs.back();
            g_free_procs.pop_back();
        }
        c->cb = std::make_unique<Callbacks>(c.get());
        A64::UserConfig cfg;
        cfg.callbacks = c->cb.get();
        cfg.processor_id = static_cast<size_t>(c->proc);
        cfg.global_monitor = g_monitor;
        cfg.tpidr_el0 = &t->tpidr;
        cfg.tpidrro_el0 = &t->tpidrro;
        cfg.fastmem_pointer = static_cast<uintptr_t>(0);
        cfg.fastmem_address_space_bits = 48;
        cfg.silently_mirror_fastmem = false;
        cfg.fastmem_exclusive_access = true;
        cfg.recompile_on_fastmem_failure = true;
        cfg.recompile_on_exclusive_fastmem_failure = true;
        cfg.wall_clock_cntpct = true;
        cfg.enable_cycle_counting = false;
        cfg.cntfrq_el0 = static_cast<u32>(kCntFreq);
        cfg.define_unpredictable_behaviour = true;
        cfg.code_cache_size = c->depth == 0 ? (t->is_main ? 512ull << 20 : 64ull << 20) : 16ull << 20;
        if (!g_accurate) {
            // The usual "unsafe" set of Yuzu-family emulators. FMA stays fused (exact on FMA3 hosts),
            // so game physics see the same arithmetic as on a phone.
            cfg.unsafe_optimizations = true;
            cfg.optimizations |= Dynarmic::OptimizationFlag::Unsafe_ReducedErrorFP;
            cfg.optimizations |= Dynarmic::OptimizationFlag::Unsafe_InaccurateNaN;
            cfg.optimizations |= Dynarmic::OptimizationFlag::Unsafe_IgnoreStandardFPCRValue;
            cfg.optimizations |= Dynarmic::OptimizationFlag::Unsafe_IgnoreGlobalMonitor;
        }
        c->jit = std::make_unique<A64::Jit>(cfg);
        t->ctxs.push_back(std::move(c));
    }
    return *t->ctxs[depth];
}

void deliver_signals(GuestThread* t, Ctx& c);

void run(GuestThread* t, Ctx& c) {
    for (;;) {
        HaltReason hr = c.jit->Run();
        c.jit->ClearHalt(hr);
        if (c.returned || t->exiting) return;
        if (has_deliverable(t)) deliver_signals(t, c);
    }
}

}  // namespace

void Callbacks::CallSVC(u32 swi) {
    GuestThread* t = c->t;
    if (swi == kSvcReturn) {
        c->returned = true;
        c->jit->HaltExecution(kHaltReturn);
        return;
    }
    const SvcEntry& e = g_svcs[swi];
    if (!e.fn) {
        dump_state(*c, "unknown SVC");
        fatal("unknown SVC #%u", swi);
    }
    Regs r(*c);
    ABR_TRACE("svc", "[svc] tid %d -> %s (lr %s)\n", t->tid, e.name, describe_addr(c->jit->GetRegister(30)).c_str());
    u32 code = 0;
    u64 addr = 0;
    std::string what;
    if (!invoke_checked(e.fn, r, e.user, &code, &addr, &what)) {
        char why[320];
        if (!what.empty())
            std::snprintf(why, sizeof why, "host C++ exception '%s' inside import %s", what.c_str(), e.name);
        else
            std::snprintf(why, sizeof why, "host fault 0x%08x at 0x%llx inside import %s", code, (unsigned long long)addr, e.name);
        dump_state(*c, why);
        fatal("%s (called from %s)", why, describe_addr(c->jit->GetRegister(30)).c_str());
    }
    ABR_TRACE("svc", "[svc] tid %d <- %s\n", t->tid, e.name);
    if (t->exiting) c->jit->HaltExecution(kHaltExit);
    else if (has_deliverable(t)) c->jit->HaltExecution(kHaltSignal);
}

// ---------------------------------------------------------------------------
void init() {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    g_qpf = static_cast<u64>(f.QuadPart);
    g_monitor = new Dynarmic::ExclusiveMonitor(kMaxProcs);
    for (int i = kMaxProcs - 1; i >= 0; i--) g_free_procs.push_back(i);
    g_svcs = new SvcEntry[kNumStubs];
    g_stub_base = gaddr(VirtualAlloc(nullptr, kNumStubs * 8ull, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (!g_stub_base) fatal("cannot allocate SVC stub page");
    u32* code = gptr<u32>(g_stub_base);
    for (u32 i = 0; i < kNumStubs; i++) {
        code[i * 2] = 0xD4000001u | (i << 5);  // svc #i
        code[i * 2 + 1] = 0xD65F03C0u;         // ret
    }
    g_main_tid = static_cast<int>(GetCurrentProcessId());
    g_next_tid = g_main_tid + 1;
}

u32 register_svc(const char* name, SvcFn fn, void* user) {
    u32 id = g_next_svc.fetch_add(1);
    if (id >= kSvcReturn) fatal("SVC table exhausted");
    g_svcs[id] = {fn, user, name};
    return id;
}

u64 svc_stub(u32 id) { return g_stub_base + id * 8ull; }
const char* svc_name(u32 id) { return id < kNumStubs && g_svcs[id].name ? g_svcs[id].name : "?"; }

int main_tid() { return g_main_tid; }

extern u64 g_stack_guard_value;
u64 g_stack_guard_value = 0x5a17c0de2bad5eedull;

GuestThread* make_thread(u64 stack_size) {
    auto* t = new GuestThread();
    if (stack_size < (256u << 10)) stack_size = 256u << 10;
    stack_size = (stack_size + 0xffff) & ~0xffffull;
    const u64 guard = 0x10000;
    int err;
    u64 base = mem::mmap(0, stack_size + guard, mem::GPROT_READ | mem::GPROT_WRITE,
                         mem::GMAP_PRIVATE | mem::GMAP_ANONYMOUS, -1, 0, &err);
    if (base == mem::GMAP_FAILED) fatal("cannot allocate guest stack (%llu bytes)", (unsigned long long)stack_size);
    mem::mprotect(base, guard, mem::GPROT_NONE);
    t->stack_lo = base + guard;
    t->stack_hi = base + guard + stack_size;
    t->guard_size = guard;
    t->owns_stack = true;
    t->tpidr = gaddr(&t->tls[1]);
    t->tls[1 + 1] = gaddr(t);                 // TLS_SLOT_THREAD_ID
    t->tls[1 + 5] = g_stack_guard_value;      // TLS_SLOT_STACK_GUARD
    t->tid = g_next_tid.fetch_add(1);
    std::lock_guard lk(g_threads_mutex);
    g_threads[t->tid] = t;
    return t;
}

void make_main(GuestThread* t) {
    std::lock_guard lk(g_threads_mutex);
    g_threads.erase(t->tid);
    t->tid = g_main_tid;
    t->is_main = true;
    g_threads[t->tid] = t;
}

void bind_current(GuestThread* t) {
    tl_thread = t;
    if (t && !t->prof_handle) {
        HANDLE h = nullptr;
        DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &h,
                        THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, 0);
        t->prof_handle = h;
    }
}

void unregister_thread(GuestThread* t) {
    std::lock_guard lk(g_threads_mutex);
    g_threads.erase(t->tid);
}

void release_current() {
    GuestThread* t = tl_thread;
    if (!t) return;
    {
        std::lock_guard lk(t->ctx_mutex);
        t->ctxs.clear();
    }
    tl_thread = nullptr;
}

GuestThread* self() {
    if (!tl_thread) {
        GuestThread* t = make_thread(1u << 20);
        std::snprintf(t->name, sizeof t->name, "host-%lu", GetCurrentThreadId());
        bind_current(t);
    }
    return tl_thread;
}

GuestThread* find_thread(int tid) {
    std::lock_guard lk(g_threads_mutex);
    auto it = g_threads.find(tid);
    return it == g_threads.end() ? nullptr : it->second;
}

GuestThread* thread_from_handle(u64 handle) {
    std::lock_guard lk(g_threads_mutex);
    for (auto& [tid, t] : g_threads)
        if (gaddr(t) == handle) return t;
    return nullptr;
}

void for_each_thread(void (*fn)(GuestThread*, void*), void* user) {
    std::lock_guard lk(g_threads_mutex);
    for (auto& [tid, t] : g_threads) fn(t, user);
}

// ---------------------------------------------------------------------------
u64 call_n(u64 fn, const u64* args, int n, u64 sp_override) {
    GuestThread* t = self();
    if (t->exiting) return 0;
    const int d = t->depth;
    Ctx& c = get_ctx(t, d);
    u64 sp;
    if (sp_override) sp = sp_override;
    else if (d > 0) sp = t->ctxs[d - 1]->jit->GetSP();
    else sp = t->stack_hi;
    sp &= ~15ull;
    if (n > 8) {
        u64 extra = ((n - 8) * 8ull + 15) & ~15ull;
        sp -= extra;
        for (int i = 8; i < n; i++) *gptr<u64>(sp + (i - 8) * 8ull) = args[i];
    }
    for (int i = 0; i < 8; i++) c.jit->SetRegister(i, i < n ? args[i] : 0);
    c.jit->SetRegister(29, d > 0 ? t->ctxs[d - 1]->jit->GetRegister(29) : 0);
    c.jit->SetRegister(30, svc_stub(kSvcReturn));
    c.jit->SetSP(sp);
    c.jit->SetPC(fn);
    c.jit->SetPstate(0);
    c.jit->SetFpcr(d > 0 ? t->ctxs[d - 1]->jit->GetFpcr() : 0);
    c.returned = false;
    t->depth = d + 1;
    run(t, c);
    t->depth = d;
    return c.jit->GetRegister(0);
}

u64 call(u64 fn, std::initializer_list<u64> args) {
    return call_n(fn, args.begin(), static_cast<int>(args.size()));
}

u64 call_fp(u64 fn, std::initializer_list<u64> xargs, std::initializer_list<double> dargs) {
    GuestThread* t = self();
    Ctx& c = get_ctx(t, t->depth);
    int i = 0;
    for (double v : dargs) c.jit->SetVector(i++, {std::bit_cast<u64>(v), 0});
    return call_n(fn, xargs.begin(), static_cast<int>(xargs.size()));
}

u64 call_vec(u64 fn, std::initializer_list<u64> xargs, std::initializer_list<u64> vbits, u64* v0_out) {
    GuestThread* t = self();
    Ctx& c = get_ctx(t, t->depth);
    int i = 0;
    for (u64 v : vbits) c.jit->SetVector(i++, {v, 0});
    u64 r = call_n(fn, xargs.begin(), static_cast<int>(xargs.size()));
    if (v0_out) *v0_out = c.jit->GetVectors()[0][0];
    return r;
}

void exit_thread(u64 retval) {
    GuestThread* t = self();
    t->retval = retval;
    t->exiting = true;
}

void invalidate(u64 addr, u64 len) {
    std::lock_guard lk(g_threads_mutex);
    for (auto& [tid, t] : g_threads) {
        std::lock_guard cl(t->ctx_mutex);
        for (auto& c : t->ctxs) c->jit->InvalidateCacheRange(addr, len);
    }
}

// ---------------------------------------------------------------------------
// Signals
void set_sigaction(int sig, const SigAction* act, SigAction* old) {
    std::lock_guard lk(g_sig_mutex);
    if (sig <= 0 || sig >= kNumSig) return;
    if (old) *old = g_sigactions[sig];
    if (act) g_sigactions[sig] = *act;
}

bool has_deliverable(GuestThread* t) {
    return (t->pending.load(std::memory_order_acquire) & ~t->sigmask) != 0;
}

int post_signal(GuestThread* t, int sig) {
    if (sig <= 0 || sig >= kNumSig) return -22;
    t->pending.fetch_or(1ull << sig);
    t->wake_seq.fetch_add(1);
    WakeByAddressAll(const_cast<u32*>(reinterpret_cast<volatile u32*>(&t->wake_seq)));
    std::lock_guard lk(t->ctx_mutex);
    for (auto& c : t->ctxs) c->jit->HaltExecution(kHaltSignal);
    return 0;
}

namespace {

#pragma pack(push, 1)
struct GSigInfo {
    s32 si_signo, si_errno, si_code, pad;
    s32 si_pid;
    u32 si_uid;
    u8 rest[128 - 24];
};
#pragma pack(pop)
static_assert(sizeof(GSigInfo) == 128);

constexpr u64 kUcSize = 464 + 4096;
constexpr u64 kFrameSize = (sizeof(GSigInfo) + kUcSize + 15) & ~15ull;

void deliver_signals(GuestThread* t, Ctx& c) {
    for (;;) {
        u64 bits = t->pending.load() & ~t->sigmask;
        if (!bits) return;
        int sig = std::countr_zero(bits);
        t->pending.fetch_and(~(1ull << sig));
        SigAction a;
        {
            std::lock_guard lk(g_sig_mutex);
            a = g_sigactions[sig];
        }
        if (a.handler <= 1) {
            ABR_TRACE("signal", "[signal] tid %d: signal %d has no handler; ignored\n", t->tid, sig);
            continue;
        }
        u64 sp = (c.jit->GetSP() - kFrameSize) & ~15ull;
        std::memset(gptr<void>(sp), 0, kFrameSize);
        auto* info = gptr<GSigInfo>(sp);
        info->si_signo = sig;
        info->si_code = -6;  // SI_TKILL
        info->si_pid = g_main_tid;
        u64 uc = sp + sizeof(GSigInfo);
        u8* ucp = gptr<u8>(uc);
        *reinterpret_cast<u64*>(ucp + 16) = t->stack_lo;           // uc_stack.ss_sp
        *reinterpret_cast<u64*>(ucp + 32) = t->stack_hi - t->stack_lo;  // uc_stack.ss_size
        *reinterpret_cast<u64*>(ucp + 40) = t->sigmask;            // uc_sigmask
        u64* mc = reinterpret_cast<u64*>(ucp + 176);
        auto regs = c.jit->GetRegisters();
        for (int i = 0; i < 31; i++) mc[1 + i] = regs[i];
        mc[32] = c.jit->GetSP();
        mc[33] = c.jit->GetPC();
        mc[34] = c.jit->GetPstate();
        u8* res = ucp + 464;  // __reserved: fpsimd_context
        *reinterpret_cast<u32*>(res) = 0x46508001u;
        *reinterpret_cast<u32*>(res + 4) = 528;
        *reinterpret_cast<u32*>(res + 8) = c.jit->GetFpsr();
        *reinterpret_cast<u32*>(res + 12) = c.jit->GetFpcr();
        auto vec = c.jit->GetVectors();
        std::memcpy(res + 16, vec.data(), 512);
        const u64 old_mask = t->sigmask;
        constexpr u64 SA_NODEFER = 0x40000000, SA_RESETHAND = 0x80000000;
        t->sigmask |= a.mask;
        if (!(a.flags & SA_NODEFER)) t->sigmask |= 1ull << sig;
        if (a.flags & SA_RESETHAND) {
            std::lock_guard lk(g_sig_mutex);
            g_sigactions[sig] = {};
        }
        ABR_TRACE("signal", "[signal] tid %d: delivering %d to %s\n", t->tid, sig, describe_addr(a.handler).c_str());
        u64 args[3] = {static_cast<u64>(sig), sp, uc};
        call_n(a.handler, args, 3, sp);
        t->sigmask = old_mask;
    }
}

}  // namespace

bool deliver_pending_now() {
    GuestThread* t = self();
    if (!has_deliverable(t) || t->depth == 0) return false;
    deliver_signals(t, *t->ctxs[t->depth - 1]);
    return true;
}

int wait_u32(volatile u32* addr, u32 expected, s64 timeout_ns, bool deliver) {
    GuestThread* t = self();
    ULONGLONG start = GetTickCount64();
    for (;;) {
        if (deliver && has_deliverable(t)) {
            deliver_pending_now();
            return -4;
        }
        if (*addr != expected) return 0;
        DWORD slice = 20;
        if (timeout_ns >= 0) {
            s64 elapsed_ms = static_cast<s64>(GetTickCount64() - start);
            s64 left = (timeout_ns + 999999) / 1000000 - elapsed_ms;
            if (left <= 0) return -110;
            if (left < slice) slice = static_cast<DWORD>(left);
        }
        u32 cmp = expected;
        if (WaitOnAddress(addr, &cmp, sizeof(u32), slice)) return 0;
    }
}

void wake_u32(volatile u32* addr, int count) {
    if (count == 1) WakeByAddressSingle(const_cast<u32*>(addr));
    else WakeByAddressAll(const_cast<u32*>(addr));
}

// ---------------------------------------------------------------------------
void set_describer(std::string (*fn)(u64)) { g_describer = fn; }

std::string describe_addr(u64 addr) {
    if (addr >= g_stub_base && addr < g_stub_base + kNumStubs * 8ull) {
        u32 id = static_cast<u32>((addr - g_stub_base) / 8);
        return std::string("stub:") + svc_name(id);
    }
    if (g_describer) return g_describer(addr);
    char buf[32];
    std::snprintf(buf, sizeof buf, "0x%llx", (unsigned long long)addr);
    return buf;
}

void dump_current(const char* why) {
    GuestThread* t = self();
    if (t->depth == 0) {
        logf("==== %s (tid %d, not in guest code) ====\n", why, t->tid);
        return;
    }
    dump_state(*t->ctxs[t->depth - 1], why);
}

void dump_all_threads(const char* why) {
    std::lock_guard lk(g_threads_mutex);
    logf("==== all guest threads (%s) ====\n", why);
    for (auto& [tid, t] : g_threads) {
        std::lock_guard cl(t->ctx_mutex);
        int d = t->depth;
        if (d == 0 || d > static_cast<int>(t->ctxs.size())) {
            logf("-- tid %d %s: idle\n", tid, t->name);
            continue;
        }
        Ctx& c = *t->ctxs[d - 1];
        logf("-- tid %d %s depth %d: pc %s lr %s\n", tid, t->name, d, describe_addr(c.jit->GetPC()).c_str(),
             describe_addr(c.jit->GetRegister(30)).c_str());
        u64 fp = c.jit->GetRegister(29);
        for (int i = 0; i < 12 && fp && (fp & 7) == 0 && mem::readable(fp, 16); i++) {
            u64 next = *gptr<u64>(fp), ret = *gptr<u64>(fp + 8);
            logf("     #%02d %s\n", i, describe_addr(ret).c_str());
            if (next <= fp) break;
            fp = next;
        }
    }
}

void dump_state(Ctx& c, const char* why) {
    GuestThread* t = c.t;
    logf("==== guest state (%s) tid=%d name=%s depth=%d ====\n", why, t->tid, t->name, c.depth);
    u64 pc = c.jit->GetPC(), sp = c.jit->GetSP();
    logf("  pc %016llx %s\n", (unsigned long long)pc, describe_addr(pc).c_str());
    logf("  lr %016llx %s\n", (unsigned long long)c.jit->GetRegister(30), describe_addr(c.jit->GetRegister(30)).c_str());
    logf("  sp %016llx\n", (unsigned long long)sp);
    for (int i = 0; i < 30; i += 2)
        logf("  x%-2d %016llx  x%-2d %016llx\n", i, (unsigned long long)c.jit->GetRegister(i), i + 1,
             (unsigned long long)c.jit->GetRegister(i + 1));
    u64 fp = c.jit->GetRegister(29);
    for (int i = 0; i < 48 && fp && (fp & 7) == 0 && mem::readable(fp, 16); i++) {
        u64 next = *gptr<u64>(fp), ret = *gptr<u64>(fp + 8);
        logf("  #%02d %016llx %s\n", i, (unsigned long long)ret, describe_addr(ret).c_str());
        if (next <= fp) break;
        fp = next;
    }
    // Dump outer contexts on this thread too.
    if (c.depth > 0) {
        Ctx& o = *t->ctxs[c.depth - 1];
        logf("  outer ctx: pc %s lr %s\n", describe_addr(o.jit->GetPC()).c_str(),
             describe_addr(o.jit->GetRegister(30)).c_str());
    }
}

}  // namespace abr::cpu

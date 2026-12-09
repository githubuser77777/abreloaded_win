// Guest CPU runtime: one dynarmic A64 JIT per guest thread and call depth.
#pragma once

#include "common.h"

#include <atomic>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <vector>

namespace abr::cpu {

struct Ctx;

// Register view handed to host implementations of guest imports (SVC handlers).
class Regs {
public:
    explicit Regs(Ctx& c) : c_(c) {}
    u64 x(int i) const;
    void set_x(int i, u64 v);
    double d(int i) const;
    float s(int i) const;
    void set_d(int i, double v);
    void set_s(int i, float v);
    void set_v128(int i, u64 lo, u64 hi);
    void get_v128(int i, u64* lo, u64* hi) const;
    u64 sp() const;
    void set_sp(u64 v);
    void set_pc(u64 v);
    u64 pc() const;
    u64 lr() const { return x(30); }
    Ctx& ctx() { return c_; }

private:
    Ctx& c_;
};

using SvcFn = void (*)(Regs&, void* user);

constexpr int kNumSig = 65;

struct GuestThread {
    GuestThread();
    ~GuestThread();
    GuestThread(const GuestThread&) = delete;
    GuestThread& operator=(const GuestThread&) = delete;

    // bionic TLS: tpidr_el0 points at tls[1]; tls[0] is TLS_SLOT_BIONIC_TLS (-1).
    alignas(16) u64 tls[16] = {};
    u64 tpidr = 0;
    u64 tpidrro = 0;
    int tid = 0;
    int guest_errno = 0;
    u64 stack_lo = 0, stack_hi = 0;  // guest stack [lo, hi)
    u64 guard_size = 0;
    bool owns_stack = false;
    bool is_main = false;
    char name[32] = {};

    // JIT contexts, one per nesting depth.
    std::mutex ctx_mutex;
    std::vector<std::unique_ptr<Ctx>> ctxs;
    int depth = 0;

    // Signals.
    std::atomic<u64> pending{0};
    u64 sigmask = 0;
    std::atomic<u32> wake_seq{0};  // bumped on every signal post; waiters can watch it

    // pthread bookkeeping (owned by bionic layer).
    u64 start_fn = 0, start_arg = 0, retval = 0;
    std::atomic<int> joinable_state{0};  // 0 running, 1 finished
    bool detached = false;
    void* host_handle = nullptr;
    void* prof_handle = nullptr;  // duplicated handle of the bound host thread (profiler)
    std::atomic<bool> exiting{false};
    u64 attr_stack_size = 0;
};

void init();

// Disable dynarmic's unsafe (accuracy-reducing) optimizations (--cpu-accurate).
extern bool g_accurate;

// Allocates a guest thread object (TLS initialized) for the calling host thread
// if it does not have one yet. Host threads created by SDL etc. get one lazily.
GuestThread* self();
GuestThread* make_thread(u64 stack_size);   // registers the thread with a fresh tid
void make_main(GuestThread* t);             // give it the process id as tid
void bind_current(GuestThread* t);          // associate the calling host thread
void release_current();                     // free JIT contexts of the calling thread
void unregister_thread(GuestThread* t);
GuestThread* find_thread(int tid);
GuestThread* thread_from_handle(u64 handle);
void for_each_thread(void (*fn)(GuestThread*, void*), void* user);
int main_tid();

// SVC dispatch.
u32 register_svc(const char* name, SvcFn fn, void* user);
u64 svc_stub(u32 id);
const char* svc_name(u32 id);

// Call guest code from the host. args beyond 8 are pushed on the guest stack.
u64 call(u64 fn, std::initializer_list<u64> args);
u64 call_n(u64 fn, const u64* args, int n, u64 sp_override = 0);
// Call with float/double args in V registers (vals in order); returns X0.
u64 call_fp(u64 fn, std::initializer_list<u64> xargs, std::initializer_list<double> dargs);
// Raw V-register arguments (low 64 bits each); returns X0 and the low 64 bits of V0.
u64 call_vec(u64 fn, std::initializer_list<u64> xargs, std::initializer_list<u64> vbits, u64* v0_out);

// Guest code that must abandon the current thread (pthread_exit).
void exit_thread(u64 retval);

// Signal emulation.
struct SigAction {
    u64 handler = 0;  // 0 = SIG_DFL, 1 = SIG_IGN
    u64 flags = 0;
    u64 mask = 0;
};
void set_sigaction(int sig, const SigAction* act, SigAction* old);
int post_signal(GuestThread* t, int sig);
// Deliver any pending unmasked signals now (called from blocking host code).
// Returns true if a handler ran.
bool deliver_pending_now();
bool has_deliverable(GuestThread* t);

// Interruptible wait on a 32-bit word (futex-like). Returns 0 when woken or value
// mismatched, -110 (ETIMEDOUT) on timeout, -4 (EINTR) if a signal handler ran.
int wait_u32(volatile u32* addr, u32 expected, s64 timeout_ns, bool deliver_signals);
void wake_u32(volatile u32* addr, int count);

// Code patching support.
void invalidate(u64 addr, u64 len);

// Diagnostics.
std::string describe_addr(u64 addr);
void set_describer(std::string (*fn)(u64));
void dump_state(Ctx& c, const char* why);
void dump_current(const char* why);  // innermost context of the calling thread
void dump_all_threads(const char* why);  // best effort, from any host thread

}  // namespace abr::cpu

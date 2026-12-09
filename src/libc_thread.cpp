// libc threading: pthreads, synchronisation, TSD, signals, futex.
#include "bionic.h"
#include "memory.h"

#include <windows.h>

#include <atomic>
#include <mutex>

namespace abr {

namespace {

using AU32 = std::atomic<u32>;
inline AU32& au32(u64 p) { return *reinterpret_cast<AU32*>(gptr<u32>(p)); }
inline volatile u32* vu32(u64 p) { return gptr<volatile u32>(p); }

// ---- time helpers -----------------------------------------------------------
s64 now_ns(int clock) {
    if (clock == 0 || clock == 8) {  // REALTIME / REALTIME_ALARM
        FILETIME ft;
        GetSystemTimePreciseAsFileTime(&ft);
        u64 t = (static_cast<u64>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
        return static_cast<s64>((t - 116444736000000000ull) * 100);
    }
    static LARGE_INTEGER freq = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return f; }();
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    u64 hi;
    u64 lo = _umul128(static_cast<u64>(c.QuadPart), 1000000000ull, &hi);
    u64 rem;
    return static_cast<s64>(_udiv128(hi, lo, static_cast<u64>(freq.QuadPart), &rem));
}
s64 ts_ns(u64 ts) { return gptr<s64>(ts)[0] * 1000000000ll + gptr<s64>(ts)[1]; }
// Relative timeout from an absolute timespec on clock; -1 for none.
s64 abs_to_rel(u64 abstime, int clock) {
    if (!abstime) return -1;
    s64 d = ts_ns(abstime) - now_ns(clock);
    return d < 0 ? 0 : d;
}

// ---- TSD -------------------------------------------------------------------------
constexpr int kMaxKeys = 1024;
std::mutex g_key_mutex;
bool g_key_used[kMaxKeys];
u64 g_key_dtor[kMaxKeys];
thread_local u64 tl_tsd[kMaxKeys];

int g_pthread_key_create(u64 key, u64 dtor) {
    std::lock_guard lk(g_key_mutex);
    for (int i = 1; i < kMaxKeys; i++) {
        if (!g_key_used[i]) {
            g_key_used[i] = true;
            g_key_dtor[i] = dtor;
            *gptr<s32>(key) = i;
            return 0;
        }
    }
    return G_EAGAIN;
}
int g_pthread_key_delete(int key) {
    std::lock_guard lk(g_key_mutex);
    if (key <= 0 || key >= kMaxKeys) return G_EINVAL;
    g_key_used[key] = false;
    g_key_dtor[key] = 0;
    return 0;
}
u64 g_pthread_getspecific(int key) { return (key > 0 && key < kMaxKeys) ? tl_tsd[key] : 0; }
int g_pthread_setspecific(int key, u64 v) {
    if (key <= 0 || key >= kMaxKeys) return G_EINVAL;
    tl_tsd[key] = v;
    return 0;
}
void run_tsd_destructors() {
    for (int round = 0; round < 4; round++) {
        bool any = false;
        for (int i = 1; i < kMaxKeys; i++) {
            u64 v = tl_tsd[i];
            u64 d;
            {
                std::lock_guard lk(g_key_mutex);
                d = g_key_used[i] ? g_key_dtor[i] : 0;
            }
            if (v && d) {
                tl_tsd[i] = 0;
                cpu::call(d, {v});
                any = true;
            }
        }
        if (!any) break;
    }
}

// ---- threads --------------------------------------------------------------------------
struct GAttr {
    u32 flags;
    u32 pad;
    u64 stack_base;
    u64 stack_size;
    u64 guard_size;
    s32 sched_policy;
    s32 sched_priority;
    u8 reserved[16];
};
static_assert(sizeof(GAttr) == 56);
constexpr u64 kDefaultStack = 1u << 20;

void free_thread(cpu::GuestThread* t) {
    cpu::unregister_thread(t);
    if (t->owns_stack) mem::munmap(t->stack_lo - t->guard_size, t->stack_hi - t->stack_lo + t->guard_size);
    if (t->host_handle) CloseHandle(t->host_handle);
    delete t;
}

DWORD WINAPI thread_main(void* p) {
    auto* t = static_cast<cpu::GuestThread*>(p);
    cpu::bind_current(t);
    u64 ret = cpu::call(t->start_fn, {t->start_arg});
    if (!t->exiting) t->retval = ret;
    t->exiting = false;
    run_tsd_destructors();
    cpu::release_current();
    ABR_TRACE("thread", "[thread] tid %d (%s) exited\n", t->tid, t->name);
    bool detached;
    {
        // Publish completion; joiners free detached=false threads.
        detached = t->detached;
        t->joinable_state.store(1);
        WakeByAddressAll(reinterpret_cast<void*>(&t->joinable_state));
    }
    if (detached) free_thread(t);
    return 0;
}

int g_pthread_create(u64 out, u64 attr, u64 fn, u64 arg) {
    u64 stack = kDefaultStack;
    bool detached = false;
    if (attr) {
        GAttr* a = gptr<GAttr>(attr);
        if (a->stack_size) stack = a->stack_size;
        detached = (a->flags & 1) != 0;
    }
    cpu::GuestThread* t = cpu::make_thread(stack);
    t->start_fn = fn;
    t->start_arg = arg;
    t->detached = detached;
    std::snprintf(t->name, sizeof t->name, "thread-%d", t->tid);
    *gptr<u64>(out) = gaddr(t);
    HANDLE h = CreateThread(nullptr, 1u << 20, &thread_main, t, 0, nullptr);
    if (!h) {
        free_thread(t);
        return G_EAGAIN;
    }
    t->host_handle = h;
    ABR_TRACE("thread", "[thread] created tid %d entry %s\n", t->tid, cpu::describe_addr(fn).c_str());
    return 0;
}

int g_pthread_join(u64 th, u64 retval) {
    auto* t = gptr<cpu::GuestThread>(th);
    if (!t || t == cpu::self()) return G_EDEADLK;
    for (;;) {
        int st = t->joinable_state.load();
        if (st == 1) break;
        cpu::wait_u32(reinterpret_cast<volatile u32*>(&t->joinable_state), static_cast<u32>(st), 50000000, true);
    }
    if (t->host_handle) WaitForSingleObject(t->host_handle, INFINITE);
    if (retval) *gptr<u64>(retval) = t->retval;
    free_thread(t);
    return 0;
}

int g_pthread_detach(u64 th) {
    auto* t = gptr<cpu::GuestThread>(th);
    if (!t) return G_ESRCH;
    t->detached = true;
    if (t->joinable_state.load() == 1) {
        if (t->host_handle) WaitForSingleObject(t->host_handle, INFINITE);
        free_thread(t);
    }
    return 0;
}

u64 g_pthread_self() { return gaddr(cpu::self()); }
int g_pthread_equal(u64 a, u64 b) { return a == b; }
void g_pthread_exit(u64 ret) { cpu::exit_thread(ret); }

int g_pthread_attr_init(u64 a) {
    std::memset(gptr<void>(a), 0, sizeof(GAttr));
    gptr<GAttr>(a)->stack_size = kDefaultStack;
    gptr<GAttr>(a)->guard_size = 4096;
    return 0;
}
int g_pthread_attr_destroy(u64) { return 0; }
int g_pthread_attr_setdetachstate(u64 a, int s) {
    GAttr* at = gptr<GAttr>(a);
    at->flags = s ? (at->flags | 1) : (at->flags & ~1u);
    return 0;
}
int g_pthread_attr_setstacksize(u64 a, u64 sz) {
    gptr<GAttr>(a)->stack_size = sz;
    return 0;
}
int g_pthread_attr_getstack(u64 a, u64 addr, u64 size) {
    *gptr<u64>(addr) = gptr<GAttr>(a)->stack_base;
    *gptr<u64>(size) = gptr<GAttr>(a)->stack_size;
    return 0;
}
int g_pthread_getattr_np(u64 th, u64 a) {
    auto* t = gptr<cpu::GuestThread>(th);
    g_pthread_attr_init(a);
    GAttr* at = gptr<GAttr>(a);
    at->stack_base = t->stack_lo;
    at->stack_size = t->stack_hi - t->stack_lo;
    at->guard_size = t->guard_size;
    at->flags = t->detached ? 1 : 0;
    return 0;
}
int g_pthread_setname_np(u64 th, u64 name) {
    auto* t = gptr<cpu::GuestThread>(th);
    if (t) std::snprintf(t->name, sizeof t->name, "%s", gstr(name));
    ABR_TRACE("thread", "[thread] tid %d named %s\n", t ? t->tid : -1, gstr(name));
    return 0;
}

// ---- once ---------------------------------------------------------------------------
int g_pthread_once(u64 once, u64 fn) {
    AU32& s = au32(once);
    u32 expected = 0;
    if (s.load(std::memory_order_acquire) == 2) return 0;
    if (s.compare_exchange_strong(expected, 1)) {
        cpu::call(fn, {});
        s.store(2, std::memory_order_release);
        cpu::wake_u32(vu32(once), -1);
        return 0;
    }
    while (s.load() != 2) cpu::wait_u32(vu32(once), 1, 10000000, true);
    return 0;
}

// ---- mutex ----------------------------------------------------------------------------
// Layout (40 bytes): w0 = bionic type bits (bits 14-15), w1 = lock word, w2 = owner tid, w3 = recursion.
int mutex_type(u64 m) { return (*gptr<u32>(m) >> 14) & 3; }

int mutex_lock(u64 m, s64 timeout_ns) {
    int type = mutex_type(m);
    u32 tid = static_cast<u32>(cpu::self()->tid);
    u32* w = gptr<u32>(m);
    if (type != 0 && w[2] == tid) {
        if (type == 2) return G_EDEADLK;
        w[3]++;
        return 0;
    }
    AU32& lock = au32(m + 4);
    u32 c = 0;
    if (!lock.compare_exchange_strong(c, 1, std::memory_order_acquire)) {
        s64 deadline = timeout_ns >= 0 ? now_ns(1) + timeout_ns : -1;
        while (lock.exchange(2, std::memory_order_acquire) != 0) {
            s64 left = -1;
            if (deadline >= 0) {
                left = deadline - now_ns(1);
                if (left <= 0) return G_ETIMEDOUT;
            }
            cpu::wait_u32(vu32(m + 4), 2, left, true);
        }
    }
    w[2] = tid;
    w[3] = 1;
    return 0;
}
int g_mutex_lock(u64 m) { return mutex_lock(m, -1); }
int g_mutex_trylock(u64 m) {
    int type = mutex_type(m);
    u32* w = gptr<u32>(m);
    u32 tid = static_cast<u32>(cpu::self()->tid);
    if (type == 1 && w[2] == tid) {
        w[3]++;
        return 0;
    }
    u32 c = 0;
    if (!au32(m + 4).compare_exchange_strong(c, 1, std::memory_order_acquire)) return G_EBUSY;
    w[2] = tid;
    w[3] = 1;
    return 0;
}
int g_mutex_unlock(u64 m) {
    int type = mutex_type(m);
    u32* w = gptr<u32>(m);
    if (type != 0) {
        if (w[2] != static_cast<u32>(cpu::self()->tid)) return G_EPERM;
        if (--w[3] > 0) return 0;
    }
    w[2] = 0;
    if (au32(m + 4).exchange(0, std::memory_order_release) == 2) cpu::wake_u32(vu32(m + 4), 1);
    return 0;
}
int g_mutex_init(u64 m, u64 attr) {
    std::memset(gptr<void>(m), 0, 40);
    int type = attr ? static_cast<int>(*gptr<u64>(attr) & 3) : 0;
    *gptr<u32>(m) = static_cast<u32>(type) << 14;
    return 0;
}
int g_mutex_destroy(u64) { return 0; }
int g_mutexattr_init(u64 a) { *gptr<u64>(a) = 0; return 0; }
int g_mutexattr_destroy(u64) { return 0; }
int g_mutexattr_settype(u64 a, int type) {
    if (type < 0 || type > 2) return G_EINVAL;
    *gptr<u64>(a) = (*gptr<u64>(a) & ~3ull) | static_cast<u64>(type);
    return 0;
}

// ---- condition variables ---------------------------------------------------------------
// Layout (48 bytes): w0 = sequence, w1 = clock id.
int g_cond_init(u64 c, u64 attr) {
    std::memset(gptr<void>(c), 0, 48);
    if (attr) gptr<u32>(c)[1] = static_cast<u32>(*gptr<u64>(attr) & 0xff);
    return 0;
}
int g_cond_destroy(u64) { return 0; }
int g_condattr_init(u64 a) { *gptr<u64>(a) = 0; return 0; }
int g_condattr_destroy(u64) { return 0; }
int g_condattr_setclock(u64 a, int clk) {
    *gptr<u64>(a) = static_cast<u64>(clk);
    return 0;
}
int cond_wait(u64 c, u64 m, u64 abstime) {
    u32 seq = au32(c).load(std::memory_order_acquire);
    int clk = static_cast<int>(gptr<u32>(c)[1]);
    g_mutex_unlock(m);
    int res = 0;
    s64 rel = abs_to_rel(abstime, clk);
    if (rel == 0 && abstime) res = G_ETIMEDOUT;
    else if (cpu::wait_u32(vu32(c), seq, rel, true) == -110) res = G_ETIMEDOUT;
    mutex_lock(m, -1);
    return res;
}
int g_cond_wait(u64 c, u64 m) { return cond_wait(c, m, 0); }
int g_cond_timedwait(u64 c, u64 m, u64 abstime) { return cond_wait(c, m, abstime); }
int g_cond_signal(u64 c) {
    au32(c).fetch_add(1, std::memory_order_release);
    cpu::wake_u32(vu32(c), 1);
    return 0;
}
int g_cond_broadcast(u64 c) {
    au32(c).fetch_add(1, std::memory_order_release);
    cpu::wake_u32(vu32(c), -1);
    return 0;
}

// ---- rwlock -------------------------------------------------------------------------------
// Layout (56 bytes): w0 = state (0 free, n readers, 0xffffffff writer), w1 = writer tid.
int g_rwlock_init(u64 l, u64) {
    std::memset(gptr<void>(l), 0, 56);
    return 0;
}
int g_rwlock_rdlock(u64 l) {
    AU32& s = au32(l);
    for (;;) {
        u32 v = s.load(std::memory_order_acquire);
        if (v != 0xffffffffu) {
            if (s.compare_exchange_weak(v, v + 1, std::memory_order_acquire)) return 0;
            continue;
        }
        cpu::wait_u32(vu32(l), v, -1, true);
    }
}
int g_rwlock_wrlock(u64 l) {
    AU32& s = au32(l);
    for (;;) {
        u32 v = 0;
        if (s.compare_exchange_weak(v, 0xffffffffu, std::memory_order_acquire)) {
            gptr<u32>(l)[1] = static_cast<u32>(cpu::self()->tid);
            return 0;
        }
        if (v != 0) cpu::wait_u32(vu32(l), v, -1, true);
    }
}
int g_rwlock_unlock(u64 l) {
    AU32& s = au32(l);
    u32 v = s.load();
    if (v == 0xffffffffu) {
        gptr<u32>(l)[1] = 0;
        s.store(0, std::memory_order_release);
    } else if (v > 0) {
        s.fetch_sub(1, std::memory_order_release);
    }
    cpu::wake_u32(vu32(l), -1);
    return 0;
}

// ---- semaphores -----------------------------------------------------------------------------
int g_sem_init(u64 s, int, u32 v) {
    std::memset(gptr<void>(s), 0, 16);
    au32(s).store(v);
    return 0;
}
int g_sem_destroy(u64) { return 0; }
int g_sem_post(u64 s) {
    au32(s).fetch_add(1, std::memory_order_release);
    cpu::wake_u32(vu32(s), 1);
    return 0;
}
int sem_wait_impl(u64 s, s64 rel) {
    AU32& c = au32(s);
    s64 deadline = rel >= 0 ? now_ns(1) + rel : -1;
    for (;;) {
        u32 v = c.load(std::memory_order_acquire);
        if (v > 0) {
            if (c.compare_exchange_weak(v, v - 1, std::memory_order_acquire)) return 0;
            continue;
        }
        s64 left = -1;
        if (deadline >= 0) {
            left = deadline - now_ns(1);
            if (left <= 0) {
                set_errno(G_ETIMEDOUT);
                return -1;
            }
        }
        int r = cpu::wait_u32(vu32(s), 0, left, true);
        if (r == -4) {
            set_errno(G_EINTR);
            return -1;
        }
    }
}
int g_sem_wait(u64 s) { return sem_wait_impl(s, -1); }
int g_sem_timedwait(u64 s, u64 abstime) { return sem_wait_impl(s, abs_to_rel(abstime, 0)); }
int g_sem_trywait(u64 s) {
    AU32& c = au32(s);
    u32 v = c.load();
    while (v > 0)
        if (c.compare_exchange_weak(v, v - 1)) return 0;
    set_errno(G_EAGAIN);
    return -1;
}
int g_sem_getvalue(u64 s, u64 out) {
    *gptr<s32>(out) = static_cast<s32>(au32(s).load());
    return 0;
}

// ---- signals ------------------------------------------------------------------------------------
struct GSigaction {
    s32 flags;
    s32 pad;
    u64 handler;
    u64 mask;
    u64 restorer;
};
int g_sigaction(int sig, u64 act, u64 oact) {
    cpu::SigAction a, old;
    if (act) {
        GSigaction* g = gptr<GSigaction>(act);
        a.handler = g->handler;
        a.flags = static_cast<u32>(g->flags);
        a.mask = g->mask;
        ABR_TRACE("signal", "[signal] sigaction(%d) handler %s flags %x\n", sig, cpu::describe_addr(a.handler).c_str(), g->flags);
    }
    cpu::set_sigaction(sig, act ? &a : nullptr, &old);
    if (oact) {
        GSigaction* o = gptr<GSigaction>(oact);
        std::memset(o, 0, sizeof *o);
        o->handler = old.handler;
        o->flags = static_cast<s32>(old.flags);
        o->mask = old.mask;
    }
    return 0;
}
u64 g_signal(int sig, u64 handler) {
    cpu::SigAction a, old;
    a.handler = handler;
    cpu::set_sigaction(sig, &a, &old);
    return old.handler;
}
int g_sigemptyset(u64 s) { *gptr<u64>(s) = 0; return 0; }
int g_sigfillset(u64 s) { *gptr<u64>(s) = ~0ull; return 0; }
int g_sigaddset(u64 s, int sig) {
    if (sig <= 0 || sig > 64) { set_errno(G_EINVAL); return -1; }
    *gptr<u64>(s) |= 1ull << (sig - 1);
    return 0;
}
int g_sigdelset(u64 s, int sig) {
    if (sig <= 0 || sig > 64) { set_errno(G_EINVAL); return -1; }
    *gptr<u64>(s) &= ~(1ull << (sig - 1));
    return 0;
}
// Guest sigset bit (sig-1) <-> our mask bit (sig).
u64 set_to_mask(u64 set) { return set << 1; }
u64 mask_to_set(u64 mask) { return mask >> 1; }

int g_pthread_sigmask(int how, u64 set, u64 old) {
    cpu::GuestThread* t = cpu::self();
    if (old) *gptr<u64>(old) = mask_to_set(t->sigmask);
    if (set) {
        u64 m = set_to_mask(*gptr<u64>(set));
        m &= ~((1ull << 9) | (1ull << 19));  // SIGKILL/SIGSTOP cannot be blocked
        if (how == 0) t->sigmask |= m;
        else if (how == 1) t->sigmask &= ~m;
        else t->sigmask = m;
    }
    if (cpu::has_deliverable(t)) cpu::deliver_pending_now();
    return 0;
}
int g_sigsuspend(u64 set) {
    cpu::GuestThread* t = cpu::self();
    u64 old = t->sigmask;
    t->sigmask = set_to_mask(*gptr<u64>(set));
    while (!cpu::has_deliverable(t)) {
        u32 seq = t->wake_seq.load();
        if (cpu::has_deliverable(t)) break;
        WaitOnAddress(&t->wake_seq, &seq, sizeof seq, 20);
    }
    cpu::deliver_pending_now();
    t->sigmask = old;
    set_errno(G_EINTR);
    return -1;
}
int g_sigaltstack(u64, u64 old) {
    if (old) std::memset(gptr<void>(old), 0, 24), gptr<s32>(old)[2] = 2;  // SS_DISABLE
    return 0;
}
int g_pthread_kill(u64 th, int sig) {
    auto* t = cpu::thread_from_handle(th);
    if (!t) return G_ESRCH;
    if (sig == 0) return 0;
    ABR_TRACE("signal", "[signal] pthread_kill tid %d sig %d\n", t->tid, sig);
    cpu::post_signal(t, sig);
    if (t == cpu::self()) cpu::deliver_pending_now();
    return 0;
}
int g_raise(int sig) {
    if (sig == 6 || sig == 9) fatal("guest raised fatal signal %d", sig);
    cpu::post_signal(cpu::self(), sig);
    cpu::deliver_pending_now();
    return 0;
}
int g_kill(int pid, int sig) {
    if (pid == cpu::main_tid() || pid == 0) {
        if (sig == 9 || sig == 15) {
            logf("[exit] guest sent signal %d to itself; exiting\n", sig);
            ExitProcess(0);
        }
        return g_raise(sig);
    }
    if (auto* t = cpu::find_thread(pid)) return cpu::post_signal(t, sig) == 0 ? 0 : -1;
    set_errno(G_ESRCH);
    return -1;
}

// ---- futex ---------------------------------------------------------------------------------------
s64 do_futex(u64 uaddr, int op, u32 val, u64 timeout, u64, u32) {
    int cmd = op & 0x7f;
    bool realtime = (op & 256) != 0;
    switch (cmd) {
    case 0:    // FUTEX_WAIT
    case 9: {  // FUTEX_WAIT_BITSET
        if (*vu32(uaddr) != val) return -G_EAGAIN;
        s64 rel = -1;
        if (timeout) rel = cmd == 0 ? ts_ns(timeout) : abs_to_rel(timeout, realtime ? 0 : 1);
        s64 t0 = trace_enabled("futex") ? now_ns(1) : 0;
        int r = cpu::wait_u32(vu32(uaddr), val, rel, true);
        if (t0 && now_ns(1) - t0 > 500000000) {
            logf("[futex] tid %d waited %.2f s on %llx (timeout %lld ms, result %d)\n", cpu::self()->tid,
                 (now_ns(1) - t0) / 1e9, (unsigned long long)uaddr, (long long)(rel / 1000000), r);
            cpu::dump_current("long futex wait");
        }
        if (r == -110) return -G_ETIMEDOUT;
        if (r == -4) return -G_EINTR;
        return 0;
    }
    case 1:     // FUTEX_WAKE
    case 10: {  // FUTEX_WAKE_BITSET
        cpu::wake_u32(vu32(uaddr), val == 1 ? 1 : -1);
        return static_cast<s64>(val > 0x7fffffff ? 0x7fffffff : val);
    }
    default: return -G_ENOSYS;
    }
}

// ---- sleeping -------------------------------------------------------------------------------------
int sleep_ns(s64 ns) {
    s64 end = now_ns(1) + ns;
    for (;;) {
        s64 left = end - now_ns(1);
        if (left <= 0) return 0;
        if (cpu::has_deliverable(cpu::self())) {
            cpu::deliver_pending_now();
            return -G_EINTR;
        }
        if (left < 1000000) {
            SwitchToThread();
            continue;
        }
        Sleep(static_cast<DWORD>(std::min<s64>(left / 1000000, 10)));
    }
}
int g_nanosleep(u64 req, u64 rem) {
    int r = sleep_ns(ts_ns(req));
    if (rem) gptr<s64>(rem)[0] = gptr<s64>(rem)[1] = 0;
    return static_cast<int>(sysret(r));
}
int g_usleep(u64 us) { return static_cast<int>(sysret(sleep_ns(static_cast<s64>(us) * 1000))); }
int g_sched_yield() {
    SwitchToThread();
    return 0;
}

}  // namespace

s64 futex_syscall(u64 uaddr, int op, u32 val, u64 timeout, u64 uaddr2, u32 val3) {
    return do_futex(uaddr, op, val, timeout, uaddr2, val3);
}
s64 clock_now_ns(int clock) { return now_ns(clock); }

void register_libc_thread() {
    ABR_REG("pthread_key_create", g_pthread_key_create);
    ABR_REG("pthread_key_delete", g_pthread_key_delete);
    ABR_REG("pthread_getspecific", g_pthread_getspecific);
    ABR_REG("pthread_setspecific", g_pthread_setspecific);
    ABR_REG("pthread_create", g_pthread_create);
    ABR_REG("pthread_join", g_pthread_join);
    ABR_REG("pthread_detach", g_pthread_detach);
    ABR_REG("pthread_self", g_pthread_self);
    ABR_REG("pthread_equal", g_pthread_equal);
    ABR_REG("pthread_exit", g_pthread_exit);
    ABR_REG("pthread_attr_init", g_pthread_attr_init);
    ABR_REG("pthread_attr_destroy", g_pthread_attr_destroy);
    ABR_REG("pthread_attr_setdetachstate", g_pthread_attr_setdetachstate);
    ABR_REG("pthread_attr_setstacksize", g_pthread_attr_setstacksize);
    ABR_REG("pthread_attr_getstack", g_pthread_attr_getstack);
    ABR_REG("pthread_getattr_np", g_pthread_getattr_np);
    ABR_REG("pthread_setname_np", g_pthread_setname_np);
    ABR_REG("pthread_once", g_pthread_once);
    ABR_REG("pthread_mutex_lock", g_mutex_lock);
    ABR_REG("pthread_mutex_trylock", g_mutex_trylock);
    ABR_REG("pthread_mutex_unlock", g_mutex_unlock);
    ABR_REG("pthread_mutex_init", g_mutex_init);
    ABR_REG("pthread_mutex_destroy", g_mutex_destroy);
    ABR_REG("pthread_mutexattr_init", g_mutexattr_init);
    ABR_REG("pthread_mutexattr_destroy", g_mutexattr_destroy);
    ABR_REG("pthread_mutexattr_settype", g_mutexattr_settype);
    ABR_REG("pthread_cond_init", g_cond_init);
    ABR_REG("pthread_cond_destroy", g_cond_destroy);
    ABR_REG("pthread_condattr_init", g_condattr_init);
    ABR_REG("pthread_condattr_destroy", g_condattr_destroy);
    ABR_REG("pthread_condattr_setclock", g_condattr_setclock);
    ABR_REG("pthread_cond_wait", g_cond_wait);
    ABR_REG("pthread_cond_timedwait", g_cond_timedwait);
    ABR_REG("pthread_cond_signal", g_cond_signal);
    ABR_REG("pthread_cond_broadcast", g_cond_broadcast);
    ABR_REG("pthread_rwlock_init", g_rwlock_init);
    ABR_REG("pthread_rwlock_rdlock", g_rwlock_rdlock);
    ABR_REG("pthread_rwlock_wrlock", g_rwlock_wrlock);
    ABR_REG("pthread_rwlock_unlock", g_rwlock_unlock);
    ABR_REG("sem_init", g_sem_init);
    ABR_REG("sem_destroy", g_sem_destroy);
    ABR_REG("sem_post", g_sem_post);
    ABR_REG("sem_wait", g_sem_wait);
    ABR_REG("sem_timedwait", g_sem_timedwait);
    ABR_REG("sem_trywait", g_sem_trywait);
    ABR_REG("sem_getvalue", g_sem_getvalue);
    ABR_REG("sigaction", g_sigaction);
    ABR_REG("signal", g_signal);
    ABR_REG("sigemptyset", g_sigemptyset);
    ABR_REG("sigfillset", g_sigfillset);
    ABR_REG("sigaddset", g_sigaddset);
    ABR_REG("sigdelset", g_sigdelset);
    ABR_REG("pthread_sigmask", g_pthread_sigmask);
    ABR_REG("sigsuspend", g_sigsuspend);
    ABR_REG("sigaltstack", g_sigaltstack);
    ABR_REG("pthread_kill", g_pthread_kill);
    ABR_REG("raise", g_raise);
    ABR_REG("kill", g_kill);
    ABR_REG("nanosleep", g_nanosleep);
    ABR_REG("usleep", g_usleep);
    ABR_REG("sched_yield", g_sched_yield);
}

}  // namespace abr

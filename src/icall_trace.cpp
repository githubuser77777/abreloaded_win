// --trace-icall=SUBSTR: log calls to Unity internal calls (icalls) whose name
// contains SUBSTR. libunity registers each icall through il2cpp_add_internal_call;
// matching ones are replaced by a forwarder that logs the arguments and calls
// the original.
#include "bionic.h"
#include "memory.h"

#include <bit>
#include <mutex>

namespace abr {

std::string g_icall_filter;

namespace {

struct Wrapped {
    std::string name;
    u64 fn;
};

void forwarder(cpu::Regs& r, void* user) {
    auto* w = static_cast<Wrapped*>(user);
    u64 x[8], v[8];
    for (int i = 0; i < 8; i++) {
        x[i] = r.x(i);
        u64 hi;
        r.get_v128(i, &v[i], &hi);
    }
    std::string arg;
    if (x[1] && x[2] > 0 && x[2] < 128 && mem::readable(x[1], x[2] * 2)) {
        const u16* p = gptr<u16>(x[1]);
        bool printable = true;
        for (u64 i = 0; i < x[2]; i++) {
            if (p[i] < 0x20 || p[i] > 0x7e) printable = false;
            arg.push_back(static_cast<char>(p[i]));
        }
        if (!printable) arg.clear();
    }
    u64 v0 = 0;
    u64 ret = cpu::call_vec(w->fn, {x[0], x[1], x[2], x[3], x[4], x[5], x[6], x[7]},
                            {v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7]}, &v0);
    logf("[icall] %s(x0=%llx x1=%llx%s%s x2=%llx s0=%g) -> x0=%llx s0=%g from %s\n", w->name.c_str(),
         (unsigned long long)x[0], (unsigned long long)x[1], arg.empty() ? "" : " str=", arg.c_str(),
         (unsigned long long)x[2], std::bit_cast<float>(static_cast<u32>(v[0])), (unsigned long long)ret,
         std::bit_cast<float>(static_cast<u32>(v0)), cpu::describe_addr(r.lr()).c_str());
    u64 fp = r.x(29);
    for (int i = 0; i < 6 && fp && (fp & 7) == 0 && mem::readable(fp, 16); i++) {
        u64 next = *gptr<u64>(fp), ra = *gptr<u64>(fp + 8);
        logf("[icall]     #%d %s\n", i, cpu::describe_addr(ra).c_str());
        if (next <= fp) break;
        fp = next;
    }
    r.set_x(0, ret);
    r.set_v128(0, v0, 0);
}

u64 g_real_add_icall = 0;

void add_icall(cpu::Regs& r, void*) {
    std::string name = gstr(r.x(0));
    u64 fn = r.x(1);
    bool match = false;
    for (size_t pos = 0; pos <= g_icall_filter.size();) {
        size_t end = g_icall_filter.find(',', pos);
        if (end == std::string::npos) end = g_icall_filter.size();
        std::string part = g_icall_filter.substr(pos, end - pos);
        if (!part.empty() && name.find(part) != std::string::npos) match = true;
        pos = end + 1;
    }
    if (match) {
        auto* w = new Wrapped{name, fn};
        fn = cpu::svc_stub(cpu::register_svc(w->name.c_str(), &forwarder, w));
        logf("[icall] tracing %s\n", name.c_str());
    }
    cpu::call(g_real_add_icall, {r.x(0), fn});
}

}  // namespace

u64 wrap_add_internal_call(u64 real) {
    static std::once_flag once;
    static u64 stub = 0;
    std::call_once(once, [&] {
        g_real_add_icall = real;
        stub = cpu::svc_stub(cpu::register_svc("il2cpp_add_internal_call(trace)", &add_icall, nullptr));
    });
    return stub;
}

}  // namespace abr

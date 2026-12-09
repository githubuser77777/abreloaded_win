// --trace-icall=SUBSTR: log calls to Unity internal calls (icalls) whose name
// contains SUBSTR. libunity registers each icall through il2cpp_add_internal_call;
// matching ones are replaced by a forwarder that logs the arguments and calls
// the original. A few icalls are also wrapped permanently to fix up arguments.
#include "bionic.h"
#include "android.h"
#include "memory.h"

#include <atomic>
#include <bit>
#include <mutex>

namespace abr {

std::string g_icall_filter;

namespace {

struct Wrapped {
    std::string name;
    u64 fn;
};

// Unity 6 passes strings as ManagedSpanWrapper {const char16_t* begin; int32 length}.
std::string span_str(u64 p) {
    if (!p || (p & 7) || !mem::readable(p, 16)) return {};
    u64 b = *gptr<u64>(p);
    s32 n = *gptr<s32>(p + 8);
    if (!b || n <= 0 || n > 512 || !mem::readable(b, static_cast<u64>(n) * 2)) return {};
    std::string s;
    for (s32 i = 0; i < n; i++) {
        u16 c = gptr<u16>(b)[i];
        if (c < 0x20 || c > 0x7e) return {};
        s.push_back(static_cast<char>(c));
    }
    return s;
}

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
    for (int i = 0; i < 2; i++) {
        std::string s = span_str(x[i]);
        if (!s.empty()) logf("[icall]     span x%d: \"%s\"\n", i, s.c_str());
    }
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

// VideoPlayer.url: Application.streamingAssetsPath is "jar:file://<apk>!/assets" and Unity resolves
// such URLs by indexing the APK zip. The APK here is an extracted directory (and Unity's APK path
// comes out empty), so rewrite those URLs to the equivalent on-disk guest path.
struct UrlFix {
    u64 fn;
};
void set_url_fix(cpu::Regs& r, void* user) {
    u64 fn = static_cast<UrlFix*>(user)->fn;
    u64 x[8];
    for (int i = 0; i < 8; i++) x[i] = r.x(i);
    u16* buf = nullptr;
    u64* span = nullptr;
    u64 sp = x[1];
    if (sp && (sp & 7) == 0 && mem::readable(sp, 16)) {
        u64 b = *gptr<u64>(sp);
        s32 n = *gptr<s32>(sp + 8);
        static const char kJar[] = "jar:file://";
        constexpr s32 kJarLen = sizeof kJar - 1;
        if (b && n > kJarLen && n < 4096 && mem::readable(b, static_cast<u64>(n) * 2)) {
            std::u16string s(gptr<char16_t>(b), static_cast<size_t>(n));
            bool jar = true;
            for (s32 i = 0; i < kJarLen; i++)
                if (s[i] != static_cast<char16_t>(kJar[i])) jar = false;
            size_t bang = s.find(u"!/");
            if (jar && bang != std::u16string::npos) {
                std::u16string apk = s.substr(kJarLen, bang - kJarLen);
                if (apk.empty())
                    for (char c : paths::apk_path()) apk.push_back(static_cast<char16_t>(c));
                std::u16string out = apk + u"/" + s.substr(bang + 2);
                buf = static_cast<u16*>(mem::gmalloc((out.size() + 1) * 2));
                std::memcpy(buf, out.data(), out.size() * 2);
                buf[out.size()] = 0;
                span = static_cast<u64*>(mem::gmalloc(16));
                span[0] = gaddr(buf);
                span[1] = out.size();
                x[1] = gaddr(span);
                ABR_TRACE("media", "[media] VideoPlayer.url rewritten to %s\n",
                          std::string(out.begin(), out.end()).c_str());
            }
        }
    }
    r.set_x(0, cpu::call_n(fn, x, 8));
    if (buf) mem::gfree(buf);
    if (span) mem::gfree(span);
}

// Application.targetFrameRate: replace the game's value with the --fps setting. On Android
// values <= 0 mean the platform default of 30 fps, which the game uses in many scenes.
struct FpsFix {
    u64 fn;
};
void set_target_fps_fix(cpu::Regs& r, void* user) {
    u64 fn = static_cast<FpsFix*>(user)->fn;
    u64 x[8];
    for (int i = 0; i < 8; i++) x[i] = r.x(i);
    int forced = android::g_target_fps.load();
    if (forced >= 0) {
        s32 want = forced > 0 ? forced : static_cast<s32>(android::refresh_hz());
        static std::atomic<int> logged{0};
        if (static_cast<s32>(x[0]) != want && logged++ < 3)
            logf("[fps] game requested targetFrameRate %d; using %d\n", static_cast<s32>(x[0]), want);
        x[0] = static_cast<u64>(static_cast<u32>(want));
    }
    r.set_x(0, cpu::call_n(fn, x, 8));
}

void add_icall(cpu::Regs& r, void*) {
    std::string name = gstr(r.x(0));
    u64 fn = r.x(1);
    if (name == "UnityEngine.Application::set_targetFrameRate") {
        auto* f = new FpsFix{fn};
        fn = cpu::svc_stub(cpu::register_svc("Application::set_targetFrameRate(fix)", &set_target_fps_fix, f));
    }
    if (name == "UnityEngine.Video.VideoPlayer::set_url_Injected") {
        auto* f = new UrlFix{fn};
        fn = cpu::svc_stub(cpu::register_svc("VideoPlayer::set_url(fix)", &set_url_fix, f));
    }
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

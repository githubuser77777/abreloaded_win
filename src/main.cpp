// Entry point: loads the Android ARM64 libraries of Angry Birds Reloaded from the
// user's APK (or extracted APK folder) and drives the Unity player lifecycle under dynarmic.
#include "android.h"
#include "apk.h"
#include "bionic.h"
#include "cpu.h"
#include "elf.h"
#include "gfx.h"
#include "jni.h"
#include "memory.h"

#include <windows.h>
#include <timeapi.h>

#define SDL_MAIN_HANDLED
#include <SDL.h>
#include <SDL_vulkan.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <exception>
#include <mutex>
#include <string>
#include <vector>

namespace abr {
void set_audio_dump(const std::string& path);
void start_profiler(int window_seconds);
void install_astc_hook(u64 unity_base);
void install_hotpath_hooks(u64 unity_base);
namespace launcher {
bool run(const std::string& data_dir, std::vector<std::string>& args);
}
extern std::string g_icall_filter;
std::vector<elf::Module*>& loaded_modules();
std::wstring widen(const std::string& s);
std::string narrow_w(const std::wstring& w);
s64 clock_now_ns(int clock);
}  // namespace abr

using namespace abr;

namespace {

struct Options {
    std::string game_dir;
    std::string data_dir;
    std::string stop_after;  // load | init | jnionload | lifecycle | frames:N
    std::string gfx = "vulkan";
    int width = 1280, height = 720;
    bool hidden = false;   // test runs: do not show the window
    bool selftest = false;  // check the import bridge's AAPCS64 float/int marshalling
    struct Touch {
        u64 frame;
        int action;  // 0 down, 1 up, 2 move, 3 wheel
        float x, y;
        float wheel = 0;
    };
    std::vector<Touch> script;  // scripted touches for automated tests
    int dump_after = 0;    // seconds; log every guest thread's location, then exit
    bool fullscreen = false;
};

const char* kExpectedPackage = "com.metalbridge.angrybirds42";

// Link-time offsets of UnityPlayer natives in the libunity.so shared by 4.8.27809 and
// 4.9.28163 (identical binaries). Used only if RegisterNatives did not report them.
struct NativeOffset {
    const char* name;
    u64 off;
};
const NativeOffset kFallbackNatives[] = {
    {"initJni", 0xa6fe8c},          {"nativeRecreateGfxState", 0xa70158}, {"nativeSendSurfaceChangedEvent", 0xa701c0},
    {"nativeRender", 0xa7042c},     {"nativeInjectEvent", 0xa7048c},      {"nativeResume", 0xa70044},
    {"nativeFocusChanged", 0xa700f4}, {"nativeDone", 0xa6ff00},           {"nativePause", 0},
};

elf::Module* g_unity = nullptr;
s64 g_start_ns = 0;  // process start (for load-time measurements)

std::string describe(u64 addr) {
    for (elf::Module* m : loaded_modules())
        if (m->contains(addr)) return elf::describe(*m, addr);
    char buf[32];
    std::snprintf(buf, sizeof buf, "0x%llx", (unsigned long long)addr);
    return buf;
}

LONG WINAPI crash_filter(EXCEPTION_POINTERS* ep) {
    logf("[crash] host exception 0x%08lx at %p (addr %p)\n", ep->ExceptionRecord->ExceptionCode,
         ep->ExceptionRecord->ExceptionAddress,
         ep->ExceptionRecord->NumberParameters > 1 ? reinterpret_cast<void*>(ep->ExceptionRecord->ExceptionInformation[1]) : nullptr);
    cpu::dump_current("host crash");
    std::fflush(nullptr);
    return EXCEPTION_EXECUTE_HANDLER;
}

void on_terminate() {
    const char* what = "unknown";
    try {
        if (auto e = std::current_exception()) std::rethrow_exception(e);
    } catch (const std::exception& ex) {
        what = ex.what();
        logf("[crash] uncaught C++ exception: %s\n", what);
    } catch (...) {
        logf("[crash] uncaught non-std C++ exception\n");
    }
    cpu::dump_current("std::terminate");
    std::fflush(nullptr);
    TerminateProcess(GetCurrentProcess(), 3);
}

void on_sigabrt(int) {
    logf("[crash] host abort()\n");
    cpu::dump_current("abort");
    std::fflush(nullptr);
    TerminateProcess(GetCurrentProcess(), 3);
}

// CRT functions called with parameters the guest supplied (e.g. strftime formats)
// must fail with EINVAL instead of fast-failing the whole process.
void on_invalid_parameter(const wchar_t*, const wchar_t*, const wchar_t*, unsigned, uintptr_t) {
    static std::atomic<int> count{0};
    if (count++ < 8) {
        logf("[crt] invalid parameter passed to a CRT function\n");
        cpu::dump_current("CRT invalid parameter");
    }
}

bool file_exists(const std::string& p) { return GetFileAttributesW(widen(p).c_str()) != INVALID_FILE_ATTRIBUTES; }

std::string default_data_dir() {
    wchar_t buf[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH);
    std::string base = n ? std::string(buf, buf + n) : ".";
    // LOCALAPPDATA is ASCII on practically every system; fall back gracefully otherwise.
    return base + "\\abreloaded_win";
}

bool parse_args(int argc, char** argv, Options& o) {
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        auto next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : std::string(); };
        if (a == "--game-dir" || a == "--apk") o.game_dir = next();
        else if (a == "--data-dir") o.data_dir = next();
        else if (a.rfind("--trace=", 0) == 0) trace_enable(a.substr(8));
        else if (a.rfind("--stop-after=", 0) == 0) o.stop_after = a.substr(13);
        else if (a.rfind("--gfx=", 0) == 0) o.gfx = a.substr(6);
        else if (a == "--hidden") o.hidden = true;
        else if (a == "--selftest") o.selftest = true;
        else if (a.rfind("--trace-icall=", 0) == 0) g_icall_filter = a.substr(14);
        else if (a.rfind("--audio-dump=", 0) == 0) set_audio_dump(a.substr(13));
        else if (a.rfind("--tap=", 0) == 0) {
            unsigned long long f;
            float x, y;
            if (std::sscanf(a.c_str() + 6, "%llu:%f:%f", &f, &x, &y) == 3) {
                o.script.push_back({f, 0, x, y});
                o.script.push_back({f + 1, 1, x, y});
            }
        } else if (a.rfind("--wheel=", 0) == 0) {
            unsigned long long f;
            float x, y, n;
            if (std::sscanf(a.c_str() + 8, "%llu:%f:%f:%f", &f, &x, &y, &n) == 4) o.script.push_back({f, 3, x, y, n});
        } else if (a.rfind("--drag=", 0) == 0) {
            unsigned long long f;
            float x1, y1, x2, y2;
            if (std::sscanf(a.c_str() + 7, "%llu:%f:%f:%f:%f", &f, &x1, &y1, &x2, &y2) == 5) {
                o.script.push_back({f, 0, x1, y1});
                for (int i = 1; i <= 20; i++)
                    o.script.push_back({f + i, 2, x1 + (x2 - x1) * i / 20, y1 + (y2 - y1) * i / 20});
                o.script.push_back({f + 30, 1, x2, y2});
            }
        }
        else if (a.rfind("--screenshot=", 0) == 0) {
            std::string list = a.substr(13);
            for (size_t pos = 0; pos <= list.size();) {
                size_t end = list.find(',', pos);
                if (end == std::string::npos) end = list.size();
                if (end > pos) vk::g_screenshot_frames.push_back(std::strtoull(list.substr(pos, end - pos).c_str(), nullptr, 10));
                pos = end + 1;
            }
        }
        else if (a.rfind("--dump-after=", 0) == 0) o.dump_after = std::atoi(a.c_str() + 13);
        else if (a == "--profile") start_profiler(10);
        else if (a.rfind("--profile=", 0) == 0) start_profiler(std::max(1, std::atoi(a.c_str() + 10)));
        else if (a.rfind("--fps=", 0) == 0) {
            std::string v = a.substr(6);
            android::g_target_fps = v == "game" ? -1 : (v == "unlimited" || v == "uncapped") ? 0 : std::max(0, std::atoi(v.c_str()));
        } else if (a == "--no-vsync") android::g_no_vsync = true;
        else if (a == "--cpu-accurate") cpu::g_accurate = true;
        else if (a == "--width") o.width = std::atoi(next().c_str());
        else if (a == "--height") o.height = std::atoi(next().c_str());
        else if (a == "--fullscreen") o.fullscreen = true;
        else if (a == "--help" || a == "-h") return false;
        else if (a == "--version") {
            std::printf("abreloaded_win %s\n", ABR_VERSION);
            std::exit(0);
        }
        else if (a == "--licenses") {
            // Embedded by CMakeLists.txt (resource 100): this project's and all bundled libraries' licenses.
            HRSRC r = FindResourceW(nullptr, MAKEINTRESOURCEW(100), MAKEINTRESOURCEW(10) /* RT_RCDATA */);
            HGLOBAL h = r ? LoadResource(nullptr, r) : nullptr;
            if (!h) return false;
            std::fwrite(LockResource(h), 1, SizeofResource(nullptr, r), stdout);
            std::exit(0);
        }
        else {
            std::fprintf(stderr, "unknown argument: %s\n", a.c_str());
            return false;
        }
    }
    return !o.game_dir.empty();
}

void usage() {
    std::fprintf(stderr,
                 "usage: abreloaded_win --game-dir <game .apk or extracted APK folder> [options]\n"
                 "  --apk <file.apk>       same as --game-dir (the APK is unpacked once into the data dir)\n"
                 "  --data-dir <dir>       writable data (default %%LOCALAPPDATA%%\\abreloaded_win)\n"
                 "  --width N --height N   window size (default 1280x720)\n"
                 "  --fullscreen           borderless fullscreen\n"
                 "  --gfx=vulkan|gles      graphics API offered to Unity (default vulkan; 4.x builds need it)\n"
                 "  --trace=a,b            log categories: jni,natives,io,assets,dl,egl,thread,signal,\n"
                 "                         mmap,syscall,prop,missing,looper,verbose,all\n"
                 "  --stop-after=STAGE     load | init | jnionload | lifecycle | frames:N\n"
                 "  --hidden               do not show the window (automated tests)\n"
                 "  --audio-dump=FILE      also write the mixed audio output to FILE (raw PCM)\n"
                 "  --trace-icall=SUBSTR   log Unity internal calls whose name contains SUBSTR\n"
                 "  --tap=FRAME:X:Y        scripted tap at surface pixel X,Y once FRAME frames were presented\n"
                 "  --drag=FRAME:X1:Y1:X2:Y2  scripted drag over 30 frames (e.g. pull the slingshot)\n"
                 "  --wheel=FRAME:X:Y:N    scripted mouse wheel (N notches, + zooms in) at X,Y\n"
                 "  --screenshot=N[,M...]  save presented frames N, M as BMPs in the data dir (Vulkan)\n"
                 "  --fps=N|0|game         frame-rate cap (default 60; 0 = uncapped; game = the game's own setting)\n"
                 "  --no-vsync             present immediately instead of waiting for the monitor's refresh\n"
                 "  --cpu-accurate         disable the JIT's unsafe floating-point/monitor optimizations\n"
                 "  --profile[=SECONDS]    log a sampling profile of guest threads every SECONDS (default 10)\n"
                 "  --dump-after=SECONDS   log every guest thread's location after SECONDS, then exit\n"
                 "  --version | --licenses print the version | the licenses of this program and its libraries\n");
}

elf::Module* load_module(const std::string& lib_dir, const std::string& name, bool required) {
    std::string path = lib_dir + "\\" + name;
    if (!file_exists(path)) {
        if (required) fatal("missing %s (expected in %s)", name.c_str(), lib_dir.c_str());
        return nullptr;
    }
    auto* m = new elf::Module();
    std::string err;
    if (!elf::load(*m, path, err)) fatal("cannot load %s: %s", name.c_str(), err.c_str());
    loaded_modules().push_back(m);
    logf("[boot] mapped %-24s at 0x%llx (%llu KiB, %zu exports)\n", name.c_str(), (unsigned long long)m->base,
         (unsigned long long)(m->size >> 10), m->exports.size());
    return m;
}

int g_stub_funcs = 0, g_stub_data = 0;

u64 resolve_symbol(const std::string& name, bool is_func, bool weak) {
    for (elf::Module* m : loaded_modules())
        if (u64 a = m->lookup(name)) return a;
    if (u64 a = imports::resolve(name)) return a;
    if (weak) return 0;
    if (is_func) {
        g_stub_funcs++;
        ABR_TRACE("missing", "[link] no implementation for function %s; using logging stub\n", name.c_str());
        return imports::resolve_or_stub(name);
    }
    g_stub_data++;
    logf("[link] no implementation for data symbol %s; using zeroed storage\n", name.c_str());
    u64 storage = gaddr(mem::gcalloc(1, 256));
    imports::add_data(name.c_str(), storage);
    return storage;
}

void run_initializers(elf::Module* m) {
    if (m->init_fn) cpu::call(m->init_fn, {});
    for (u64 fn : m->init_array)
        if (fn && fn != ~0ull) cpu::call(fn, {});
    logf("[boot] %s: %zu initializers done\n", m->name.c_str(), m->init_array.size() + (m->init_fn ? 1 : 0));
}

u64 native(const char* name) {
    for (const char* cls : {"com/unity3d/player/UnityPlayerForActivityOrService", "com/unity3d/player/UnityPlayer"})
        if (u64 a = jni::registered_native(cls, name)) return a;
    for (auto& f : kFallbackNatives)
        if (std::strcmp(f.name, name) == 0 && f.off) {
            logf("[boot] %s not registered; using libunity+0x%llx\n", name, (unsigned long long)f.off);
            return g_unity->base + f.off;
        }
    return 0;
}

// Unity 6 blocks the first nativeRender in a "Wait for debugger" loop until a
// debugger or a volume-key confirmation arrives. Report it as confirmed, but only
// when the expected instructions are present (same check as the Switch 4.8 profile).
void patch_debugger_wait() {
    constexpr u64 kRva = 0xa73080;
    u32* site = gptr<u32>(g_unity->base + kRva);
    if (site[0] == 0xb9404674u && site[1] == 0x35000214u) {
        site[0] = 0x52800034u;  // mov w20, #1
        cpu::invalidate(gaddr(site), 4);
        logf("[boot] bypassed Unity debugger-attach wait at libunity+0x%llx\n", (unsigned long long)kRva);
    } else {
        logf("[boot] debugger-wait bypass skipped: unexpected words %08x %08x\n", site[0], site[1]);
    }
}

// Calls bridged imports exactly as AArch64 code would and checks the results.
int run_selftest() {
    cpu::GuestThread* t = cpu::make_thread(1u << 20);
    cpu::bind_current(t);
    int failures = 0;
    auto f32 = [](float v) { return static_cast<u64>(std::bit_cast<u32>(v)); };
    auto f64 = [](double v) { return std::bit_cast<u64>(v); };
    auto check = [&](const char* what, double got, double want) {
        bool ok = std::fabs(got - want) <= 1e-4 * std::max(1.0, std::fabs(want));
        logf("[selftest] %-28s got %-14.6g want %-14.6g %s\n", what, got, want, ok ? "ok" : "FAIL");
        if (!ok) failures++;
    };
    u64 v0;
    cpu::call_vec(imports::resolve("powf"), {}, {f32(2.0f), f32(10.0f)}, &v0);
    check("powf(2,10)", std::bit_cast<float>(static_cast<u32>(v0)), 1024.0);
    cpu::call_vec(imports::resolve("pow"), {}, {f64(2.0), f64(0.5)}, &v0);
    check("pow(2,0.5)", std::bit_cast<double>(v0), std::sqrt(2.0));
    cpu::call_vec(imports::resolve("ldexpf"), {4}, {f32(1.5f)}, &v0);
    check("ldexpf(1.5,4)", std::bit_cast<float>(static_cast<u32>(v0)), 24.0);
    cpu::call_vec(imports::resolve("fmodf"), {}, {f32(7.5f), f32(2.0f)}, &v0);
    check("fmodf(7.5,2)", std::bit_cast<float>(static_cast<u32>(v0)), 1.5);
    cpu::call_vec(imports::resolve("log10f"), {}, {f32(1000.0f)}, &v0);
    check("log10f(1000)", std::bit_cast<float>(static_cast<u32>(v0)), 3.0);
    cpu::call_vec(imports::resolve("expf"), {}, {f32(1.0f)}, &v0);
    check("expf(1)", std::bit_cast<float>(static_cast<u32>(v0)), std::exp(1.0));
    float s = 0, c = 0;
    cpu::call_vec(imports::resolve("sincosf"), {gaddr(&s), gaddr(&c)}, {f32(0.5f)}, &v0);
    check("sincosf(0.5).sin", s, std::sin(0.5));
    check("sincosf(0.5).cos", c, std::cos(0.5));
    char buf[64];
    u64 fmt = gaddr("%d %.3f %s %lld");
    u64 str = gaddr("ok");
    cpu::call_vec(imports::resolve("snprintf"), {gaddr(buf), sizeof buf, fmt, 42, str, static_cast<u64>(-5)}, {f64(3.14159)}, &v0);
    bool fmt_ok = std::strcmp(buf, "42 3.142 ok -5") == 0;
    logf("[selftest] %-28s got '%s' %s\n", "snprintf varargs", buf, fmt_ok ? "ok" : "FAIL");
    if (!fmt_ok) failures++;
    logf("[selftest] %d failure(s)\n", failures);
    return failures ? 1 : 0;
}

bool stop_here(const Options& o, const char* stage) {
    if (o.stop_after == stage) {
        logf("[boot] reached stage '%s'; stopping as requested\n", stage);
        return true;
    }
    return false;
}


// ---- game thread ---------------------------------------------------------------------------
struct InputEvent {
    enum Kind { Touch, Key, Resize, Focus, Wheel } kind = Touch;
    int action = 0;
    float x = 0, y = 0;
    float wheel = 0;  // notches; positive = away from the user (zoom in)
    int keycode = 0;
};
std::mutex g_input_mutex;
std::vector<InputEvent> g_input;
std::atomic<bool> g_quit{false}, g_game_done{false};
std::atomic<int> g_exit_code{0};

void push_input(const InputEvent& e) {
    std::lock_guard lk(g_input_mutex);
    g_input.push_back(e);
}

// Mouse wheel -> two-finger pinch around the cursor (the game zooms on pinch). The fingers
// move one step per rendered frame so Unity sees a continuous gesture, and lift once the
// wheel has been idle for a few frames.
class PinchGesture {
public:
    using Send = void (*)(int action, int index, const jni::Pointer* ptrs, int count, void* user);

    bool active() const { return active_; }

    void wheel(float notches, float cx, float cy, Send send, void* user) {
        const float w = static_cast<float>(android::g_width.load());
        if (!active_) {
            cx_ = cx;
            cy_ = cy;
            dist_ = notches > 0 ? 0.15f * w : 0.6f * w;
            target_ = dist_;
            active_ = true;
            jni::Pointer p[2];
            fingers(p);
            send(0, 0, p, 1, user);  // ACTION_DOWN, first finger
            send(5, 1, p, 2, user);  // ACTION_POINTER_DOWN, second finger
        }
        target_ = std::clamp(target_ * std::pow(1.3f, notches), 0.05f * w, 0.95f * w);
        idle_ = 0;
    }

    // One step per frame; returns after sending at most one event.
    void frame(Send send, void* user) {
        if (!active_) return;
        jni::Pointer p[2];
        if (std::fabs(target_ - dist_) > 0.5f) {
            float step = (target_ - dist_) * 0.35f;
            if (std::fabs(step) < 3.0f) step = std::copysign(std::min(3.0f, std::fabs(target_ - dist_)), step);
            dist_ += step;
            fingers(p);
            send(2, 0, p, 2, user);  // ACTION_MOVE
            return;
        }
        if (++idle_ < 6) return;
        fingers(p);
        send(6, 1, p, 2, user);  // ACTION_POINTER_UP, second finger
        send(1, 0, p, 1, user);  // ACTION_UP
        active_ = false;
    }

    // Lift both fingers immediately (e.g. the user starts a real touch).
    void cancel(Send send, void* user) {
        if (!active_) return;
        jni::Pointer p[2];
        fingers(p);
        send(6, 1, p, 2, user);
        send(1, 0, p, 1, user);
        active_ = false;
    }

private:
    void fingers(jni::Pointer* p) const {
        const float w = static_cast<float>(android::g_width.load()), h = static_cast<float>(android::g_height.load());
        float half = dist_ / 2;
        float cx = std::clamp(cx_, half + 2, std::max(half + 2, w - half - 2));
        float cy = std::clamp(cy_, 2.0f, h - 2);
        p[0] = {0, cx - half, cy};
        p[1] = {1, cx + half, cy};
    }

    bool active_ = false;
    float cx_ = 0, cy_ = 0, dist_ = 0, target_ = 0;
    int idle_ = 0;
};

struct GameSetup {
    Options opt;
    elf::Module *libmain = nullptr, *il2cpp = nullptr, *cloudkit = nullptr;
    bool use_vulkan = true;
} g_game;

void finish_game(int code) {
    g_exit_code = code;
    g_game_done = true;
    SDL_Event e{};
    e.type = SDL_USEREVENT;
    SDL_PushEvent(&e);
}

void run_game() {
    const Options& opt = g_game.opt;
    cpu::GuestThread* main_thread = cpu::make_thread(16u << 20);
    cpu::make_main(main_thread);
    std::snprintf(main_thread->name, sizeof main_thread->name, "UnityMain");
    cpu::bind_current(main_thread);

    // ---- M2: initializers -----------------------------------------------------------------
    run_initializers(g_game.libmain);
    run_initializers(g_unity);
    run_initializers(g_game.il2cpp);
    if (g_game.cloudkit) run_initializers(g_game.cloudkit);
    if (stop_here(opt, "init")) return;

    // ---- M4: JNI_OnLoad -----------------------------------------------------------------------
    patch_debugger_wait();
    install_astc_hook(g_unity->base);
    install_hotpath_hooks(g_unity->base);
    // Android's Java UI thread owns a native looper before Unity loads.
    if (u64 prep = imports::resolve("ALooper_prepare")) cpu::call(prep, {0});
    if (u64 onload = g_unity->lookup("JNI_OnLoad")) {
        u64 v = cpu::call(onload, {jni::vm(), 0});
        logf("[boot] libunity JNI_OnLoad returned 0x%llx\n", (unsigned long long)(v & 0xffffffff));
    } else {
        fatal("libunity.so exports no JNI_OnLoad");
    }
    if (u64 onload = g_game.il2cpp->lookup("JNI_OnLoad")) {
        u64 v = cpu::call(onload, {jni::vm(), 0});
        logf("[boot] libil2cpp JNI_OnLoad returned 0x%llx\n", (unsigned long long)(v & 0xffffffff));
    }
    if (g_game.cloudkit)
        if (u64 onload = g_game.cloudkit->lookup("JNI_OnLoad")) cpu::call(onload, {jni::vm(), 0});
    jni::dump_registered_natives();
    if (stop_here(opt, "jnionload")) return;

    // ---- M5: UnityPlayer lifecycle ------------------------------------------------------------
    const u64 env = jni::env(), player = jni::unity_player();
    u64 initJni = native("initJni"), recreate = native("nativeRecreateGfxState"),
        surfaceChanged = native("nativeSendSurfaceChangedEvent"), render = native("nativeRender"),
        inject = native("nativeInjectEvent"), resume = native("nativeResume"), focus = native("nativeFocusChanged"),
        pause = native("nativePause");
    if (!initJni || !render) fatal("UnityPlayer natives not found");
    logf("[boot] initJni...\n");
    cpu::call(initJni, {env, player, jni::context(), 0});
    logf("[boot] nativeRecreateGfxState...\n");
    if (recreate) cpu::call(recreate, {env, player, 0, jni::surface()});
    if (surfaceChanged) cpu::call(surfaceChanged, {env, player});
    if (resume) cpu::call(resume, {env, player});
    if (focus) cpu::call(focus, {env, player, 1});
    logf("[boot] lifecycle started; entering render loop\n");
    if (stop_here(opt, "lifecycle")) return;

    // ---- M6: frame loop ------------------------------------------------------------------------
    s64 stop_frames = -1;
    if (opt.stop_after.rfind("frames:", 0) == 0) stop_frames = std::atoll(opt.stop_after.c_str() + 7);
    u64 calls = 0, report_calls = 0, report_frames = 0;
    s64 render_total_ns = 0, render_max_ns = 0;
    s64 t0 = clock_now_ns(1), last_report = t0;
    size_t next_touch = 0;
    PinchGesture pinch;
    struct SendCtx {
        u64 inject, env, player;
    } send_ctx{inject, env, player};
    auto send = [](int action, int index, const jni::Pointer* ptrs, int count, void* user) {
        auto* s = static_cast<SendCtx*>(user);
        if (s->inject)
            cpu::call(s->inject, {s->env, s->player, jni::motion_event(action, index, ptrs, count, clock_now_ns(1)), 0});
    };
    bool touch_down = false;
    while (!g_quit.load()) {
        while (next_touch < opt.script.size() && gfx::g_frames.load() >= opt.script[next_touch].frame && inject) {
            const auto& t = opt.script[next_touch++];
            if (t.action == 3) {
                logf("[input] scripted wheel %+.0f at %.0f,%.0f (frame %llu)\n", t.wheel, t.x, t.y,
                     (unsigned long long)gfx::g_frames.load());
                pinch.wheel(t.wheel, t.x, t.y, send, &send_ctx);
                break;
            }
            pinch.cancel(send, &send_ctx);
            jni::Pointer p{0, t.x, t.y};
            cpu::call(inject, {env, player, jni::motion_event(t.action, 0, &p, 1, clock_now_ns(1)), 0});
            if (t.action != 2)
                logf("[input] scripted touch %s at %.0f,%.0f (frame %llu)\n", t.action == 0 ? "down" : "up", t.x, t.y,
                     (unsigned long long)gfx::g_frames.load());
            break;  // at most one scripted event per rendered frame
        }
        std::vector<InputEvent> events;
        {
            std::lock_guard lk(g_input_mutex);
            events.swap(g_input);
        }
        for (const InputEvent& in : events) {
            switch (in.kind) {
            case InputEvent::Touch: {
                if (in.action == 0) pinch.cancel(send, &send_ctx);
                touch_down = in.action != 1;
                jni::Pointer p{0, in.x, in.y};
                if (inject) cpu::call(inject, {env, player, jni::motion_event(in.action, 0, &p, 1, clock_now_ns(1)), 0});
                break;
            }
            case InputEvent::Wheel:
                if (!touch_down) pinch.wheel(in.wheel, in.x, in.y, send, &send_ctx);
                break;
            case InputEvent::Key:
                if (inject) cpu::call(inject, {env, player, jni::key_event(in.action, in.keycode), 0});
                break;
            case InputEvent::Resize:
                if (surfaceChanged) cpu::call(surfaceChanged, {env, player});
                break;
            case InputEvent::Focus:
                if (focus) cpu::call(focus, {env, player, static_cast<u64>(in.action)});
                break;
            }
        }
        pinch.frame(send, &send_ctx);
        s64 now = clock_now_ns(1);
        android::pump_choreographer(now);
        android::pump_main_looper();
        u64 keep = cpu::call(render, {env, player});
        s64 render_ns = clock_now_ns(1) - now;
        render_total_ns += render_ns;
        render_max_ns = std::max(render_max_ns, render_ns);
        if (render_ns > 250000000)
            logf("[loop] frame %llu took %.0f ms (ends at %.1f s)\n", (unsigned long long)gfx::g_frames.load(),
                 render_ns / 1e6, (clock_now_ns(1) - g_start_ns) / 1e9);
        calls++;
        if ((keep & 0xff) == 0 && calls < 5) logf("[loop] nativeRender returned false\n");
        if (now - last_report > 5000000000ll) {
            u64 frames = gfx::g_frames.load();
            u64 n = calls - report_calls;
            logf("[loop] %llu nativeRender calls, %llu frames presented (%.1f s), %.1f fps, render avg %.1f ms max %.1f ms\n",
                 (unsigned long long)calls, (unsigned long long)frames, (now - t0) / 1e9,
                 (frames - report_frames) * 1e9 / static_cast<double>(now - last_report),
                 n ? render_total_ns / 1e6 / n : 0.0, render_max_ns / 1e6);
            last_report = now;
            report_frames = frames;
            report_calls = calls;
            render_total_ns = render_max_ns = 0;
        }
        if (stop_frames >= 0 && static_cast<s64>(gfx::g_frames.load()) >= stop_frames) {
            logf("[boot] presented %llu frames after %.1f s; stopping as requested\n",
                 (unsigned long long)gfx::g_frames.load(), (clock_now_ns(1) - t0) / 1e9);
            break;
        }
    }
    if (pause) cpu::call(pause, {env, player});
}

DWORD WINAPI game_thread(void*) {
    run_game();
    finish_game(0);
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    Options opt;
    // Started without arguments (e.g. double-clicked): show the launcher instead of the CLI.
    std::vector<std::string> launcher_args;
    std::vector<char*> launcher_argv;
    if (argc == 1) {
        DWORD procs[2];
        if (GetConsoleProcessList(procs, 2) == 1) FreeConsole();  // console window opened just for us
        if (!launcher::run(default_data_dir(), launcher_args)) return 0;
        launcher_argv.push_back(argv[0]);
        for (auto& a : launcher_args) launcher_argv.push_back(a.data());
        argc = static_cast<int>(launcher_argv.size());
        argv = launcher_argv.data();
    }
    if (!parse_args(argc, argv, opt)) {
        usage();
        return 2;
    }
    if (opt.data_dir.empty()) opt.data_dir = default_data_dir();
    CreateDirectoryW(widen(opt.data_dir).c_str(), nullptr);
    log_open(opt.data_dir + "\\debug.log");
    vk::g_screenshot_dir = opt.data_dir;
    SetUnhandledExceptionFilter(&crash_filter);
    g_start_ns = clock_now_ns(1);
    timeBeginPeriod(1);  // 1 ms scheduler granularity for frame pacing and guest sleeps
    std::set_terminate(&on_terminate);
    std::signal(SIGABRT, &on_sigabrt);
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    _set_invalid_parameter_handler(&on_invalid_parameter);
    logf("[boot] abreloaded_win %s: game dir %s, data dir %s\n", ABR_VERSION, opt.game_dir.c_str(), opt.data_dir.c_str());

    if (apk::is_apk_path(widen(opt.game_dir))) {
        // Unpacked once into the data dir and reused while the APK is unchanged (see apk.cpp).
        std::wstring dir;
        std::string err;
        const std::wstring apk_path = widen(opt.game_dir), data_dir = widen(opt.data_dir);
        const bool fresh = !apk::is_unpacked(data_dir, apk_path);
        if (fresh) std::fprintf(stderr, "Unpacking %s (first start only)...\n", opt.game_dir.c_str());
        int last = -1;
        if (!apk::unpack(apk_path, data_dir, dir, err, [&](u64 done, u64 total) {
                int pct = total ? static_cast<int>(done * 100 / total) : 0;
                if (pct / 10 != last / 10) std::fprintf(stderr, "  %d%%\n", pct);
                last = pct;
                return true;
            }))
            fatal("cannot use %s: %s", opt.game_dir.c_str(), err.c_str());
        opt.game_dir = narrow_w(dir);
        logf("[boot] APK %s at %s\n", fresh ? "unpacked" : "already unpacked", opt.game_dir.c_str());
    }
    const std::string lib_dir = opt.game_dir + "\\lib\\arm64-v8a";
    if (!file_exists(opt.game_dir + "\\assets\\bin\\Data\\data.unity3d"))
        fatal("%s does not look like an extracted Angry Birds Reloaded APK (assets\\bin\\Data\\data.unity3d missing)",
              opt.game_dir.c_str());
    if (file_exists(lib_dir + "\\libAPKVISION.so"))
        logf("[boot] WARNING: libAPKVISION.so is present. It is not part of the official game (it is typically "
             "injected by APK repack sites) and will NOT be loaded.\n");

    mem::init();
    cpu::init();
    cpu::set_describer(&describe);
    paths::init(opt.game_dir, opt.data_dir, kExpectedPackage);
    imports::register_all();
    jni::init();
    if (opt.selftest) return run_selftest();

    // ---- M1: map + relocate --------------------------------------------------------------
    elf::Module* libmain = load_module(lib_dir, "libmain.so", true);
    g_unity = load_module(lib_dir, "libunity.so", true);
    elf::Module* il2cpp = load_module(lib_dir, "libil2cpp.so", true);
    elf::Module* cloudkit = load_module(lib_dir, "libCloudKitBridgeMac.so", false);
    for (elf::Module* m : loaded_modules()) {
        elf::relocate(*m, &resolve_symbol);
        if (!m->unresolved.empty()) logf("[link] %s: %zu unresolved non-weak symbols\n", m->name.c_str(), m->unresolved.size());
    }
    logf("[link] relocation complete: %d functions and %d data symbols have no implementation yet\n", g_stub_funcs, g_stub_data);
    if (stop_here(opt, "load")) return 0;

    // ---- window + graphics (must exist before Unity's EGL/Vulkan calls) ----------------------
    const bool use_vulkan = opt.gfx != "gles";
    SDL_SetHint(SDL_HINT_OPENGL_ES_DRIVER, file_exists("libGLESv2.dll") ? "1" : "0");
    // Use the exe's embedded icon (resource 1, generated from the game's app icon) if present.
    if (FindResourceW(nullptr, MAKEINTRESOURCEW(1), MAKEINTRESOURCEW(14) /* RT_GROUP_ICON */)) {
        SDL_SetHint(SDL_HINT_WINDOWS_INTRESOURCE_ICON, "1");
        SDL_SetHint(SDL_HINT_WINDOWS_INTRESOURCE_ICON_SMALL, "1");
    }
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS | SDL_INIT_AUDIO) != 0) fatal("SDL_Init: %s", SDL_GetError());
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 2);
    SDL_GL_SetAttribute(SDL_GL_RED_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_GREEN_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_BLUE_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_ALPHA_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 24);
    SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 8);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    Uint32 wflags = (use_vulkan ? SDL_WINDOW_VULKAN : SDL_WINDOW_OPENGL) | SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI |
                    (opt.fullscreen ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0) | (opt.hidden ? SDL_WINDOW_HIDDEN : 0);
    SDL_Window* win = SDL_CreateWindow("Angry Birds Reloaded", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, opt.width,
                                       opt.height, wflags);
    if (!win) fatal("SDL_CreateWindow: %s", SDL_GetError());
    gfx::g_window = win;
    {
        int w, h;
        if (use_vulkan) SDL_Vulkan_GetDrawableSize(win, &w, &h);
        else SDL_GL_GetDrawableSize(win, &w, &h);
        android::g_width = w;
        android::g_height = h;
    }
    if (use_vulkan) {
        if (!vk::init(win)) fatal("could not load the host Vulkan driver (vulkan-1.dll)");
    } else if (!gfx::create_context_pool(win, 4)) {
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
        if (!gfx::create_context_pool(win, 4)) fatal("could not create an OpenGL ES 3 context");
    }

    // The host main thread only pumps window events (Windows closes windows that stop
    // responding); the Unity lifecycle runs on its own thread like Android's UnityMain.
    g_game.opt = opt;
    g_game.libmain = libmain;
    g_game.il2cpp = il2cpp;
    g_game.cloudkit = cloudkit;
    g_game.use_vulkan = use_vulkan;
    HANDLE game = CreateThread(nullptr, 8u << 20, &game_thread, nullptr, 0, nullptr);
    if (!game) fatal("cannot start the game thread");

    bool mouse_down = false;
    const ULONGLONG started = GetTickCount64();
    while (!g_game_done.load()) {
        if (opt.dump_after > 0 && GetTickCount64() - started > static_cast<ULONGLONG>(opt.dump_after) * 1000) {
            cpu::dump_all_threads("--dump-after");
            logf("[boot] %llu frames presented so far\n", (unsigned long long)gfx::g_frames.load());
            std::fflush(nullptr);
            TerminateProcess(GetCurrentProcess(), 4);
        }
        SDL_Event e;
        if (!SDL_WaitEventTimeout(&e, 16)) continue;
        do {
            InputEvent in{};
            switch (e.type) {
            case SDL_QUIT:
                g_quit = true;
                break;
            case SDL_WINDOWEVENT:
                if (e.window.event == SDL_WINDOWEVENT_SIZE_CHANGED) {
                    int w, h;
                    if (use_vulkan) SDL_Vulkan_GetDrawableSize(win, &w, &h);
                    else SDL_GL_GetDrawableSize(win, &w, &h);
                    android::g_width = w;
                    android::g_height = h;
                    in.kind = InputEvent::Resize;
                    push_input(in);
                } else if ((e.window.event == SDL_WINDOWEVENT_FOCUS_GAINED || e.window.event == SDL_WINDOWEVENT_FOCUS_LOST) &&
                           !opt.hidden) {
                    logf("[window] focus %s\n", e.window.event == SDL_WINDOWEVENT_FOCUS_GAINED ? "gained" : "lost");
                    in.kind = InputEvent::Focus;
                    in.action = e.window.event == SDL_WINDOWEVENT_FOCUS_GAINED;
                    push_input(in);
                }
                break;
            case SDL_MOUSEBUTTONDOWN:
            case SDL_MOUSEBUTTONUP:
            case SDL_MOUSEMOTION: {
                if (e.type != SDL_MOUSEMOTION && e.button.button != SDL_BUTTON_LEFT) break;
                if (e.type == SDL_MOUSEMOTION && !mouse_down) break;
                in.kind = InputEvent::Touch;
                in.action = e.type == SDL_MOUSEBUTTONDOWN ? 0 : e.type == SDL_MOUSEBUTTONUP ? 1 : 2;
                mouse_down = e.type == SDL_MOUSEBUTTONDOWN || (mouse_down && e.type == SDL_MOUSEMOTION);
                int wx = e.type == SDL_MOUSEMOTION ? e.motion.x : e.button.x;
                int wy = e.type == SDL_MOUSEMOTION ? e.motion.y : e.button.y;
                int ww, wh;
                SDL_GetWindowSize(win, &ww, &wh);
                in.x = static_cast<float>(wx) * android::g_width / std::max(ww, 1);
                in.y = static_cast<float>(wy) * android::g_height / std::max(wh, 1);
                push_input(in);
                break;
            }
            case SDL_MOUSEWHEEL: {
                float notches = e.wheel.preciseY;
                if (e.wheel.direction == SDL_MOUSEWHEEL_FLIPPED) notches = -notches;
                if (notches == 0) break;
                int ww, wh;
                SDL_GetWindowSize(win, &ww, &wh);
                in.kind = InputEvent::Wheel;
                in.wheel = notches;
                in.x = static_cast<float>(e.wheel.mouseX) * android::g_width / std::max(ww, 1);
                in.y = static_cast<float>(e.wheel.mouseY) * android::g_height / std::max(wh, 1);
                push_input(in);
                break;
            }
            case SDL_KEYDOWN:
            case SDL_KEYUP:
                if (e.key.keysym.sym == SDLK_ESCAPE && !e.key.repeat) {
                    in.kind = InputEvent::Key;
                    in.action = e.type == SDL_KEYDOWN ? 0 : 1;
                    in.keycode = 4;  // AKEYCODE_BACK
                    push_input(in);
                }
                break;
            default: break;
            }
        } while (SDL_PollEvent(&e));
        if (g_quit.load()) break;
    }
    g_quit = true;
    // Give the game thread a moment to pause and flush preferences.
    WaitForSingleObject(game, 3000);
    jni::flush_prefs();
    logf("[exit] shutting down\n");
    std::fflush(nullptr);
    ExitProcess(g_exit_code.load());
}

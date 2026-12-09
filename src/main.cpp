// Entry point: loads the Android ARM64 libraries of Angry Birds Reloaded from the
// user's extracted APK and drives the Unity player lifecycle under dynarmic.
#include "android.h"
#include "bionic.h"
#include "cpu.h"
#include "elf.h"
#include "gfx.h"
#include "jni.h"
#include "memory.h"

#include <windows.h>

#define SDL_MAIN_HANDLED
#include <SDL.h>

#include <cstdio>
#include <string>
#include <vector>

namespace abr {
std::vector<elf::Module*>& loaded_modules();
std::wstring widen(const std::string& s);
s64 clock_now_ns(int clock);
}  // namespace abr

using namespace abr;

namespace {

struct Options {
    std::string game_dir;
    std::string data_dir;
    std::string stop_after;  // load | init | jnionload | lifecycle | frames:N
    int width = 1280, height = 720;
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
        if (a == "--game-dir") o.game_dir = next();
        else if (a == "--data-dir") o.data_dir = next();
        else if (a.rfind("--trace=", 0) == 0) trace_enable(a.substr(8));
        else if (a.rfind("--stop-after=", 0) == 0) o.stop_after = a.substr(13);
        else if (a == "--width") o.width = std::atoi(next().c_str());
        else if (a == "--height") o.height = std::atoi(next().c_str());
        else if (a == "--fullscreen") o.fullscreen = true;
        else if (a == "--help" || a == "-h") return false;
        else {
            std::fprintf(stderr, "unknown argument: %s\n", a.c_str());
            return false;
        }
    }
    return !o.game_dir.empty();
}

void usage() {
    std::fprintf(stderr,
                 "usage: abreloaded_win --game-dir <extracted APK folder> [options]\n"
                 "  --data-dir <dir>       writable data (default %%LOCALAPPDATA%%\\abreloaded_win)\n"
                 "  --width N --height N   window size (default 1280x720)\n"
                 "  --fullscreen           borderless fullscreen\n"
                 "  --trace=a,b            log categories: jni,natives,io,assets,dl,egl,thread,signal,\n"
                 "                         mmap,syscall,prop,missing,looper,verbose,all\n"
                 "  --stop-after=STAGE     load | init | jnionload | lifecycle | frames:N\n");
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
    u64 a = jni::registered_native("com/unity3d/player/UnityPlayer", name);
    if (a) return a;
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

bool stop_here(const Options& o, const char* stage) {
    if (o.stop_after == stage) {
        logf("[boot] reached stage '%s'; stopping as requested\n", stage);
        return true;
    }
    return false;
}

}  // namespace

int main(int argc, char** argv) {
    Options opt;
    if (!parse_args(argc, argv, opt)) {
        usage();
        return 2;
    }
    if (opt.data_dir.empty()) opt.data_dir = default_data_dir();
    CreateDirectoryW(widen(opt.data_dir).c_str(), nullptr);
    log_open(opt.data_dir + "\\debug.log");
    SetUnhandledExceptionFilter(&crash_filter);
    logf("[boot] abreloaded_win: game dir %s, data dir %s\n", opt.game_dir.c_str(), opt.data_dir.c_str());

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

    cpu::GuestThread* main_thread = cpu::make_thread(16u << 20);
    cpu::make_main(main_thread);
    std::snprintf(main_thread->name, sizeof main_thread->name, "UnityMain");
    cpu::bind_current(main_thread);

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

    // ---- window + GL (contexts must exist before Unity's EGL calls) ------------------------
    SDL_SetHint(SDL_HINT_OPENGL_ES_DRIVER, file_exists("libGLESv2.dll") ? "1" : "0");
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS) != 0) fatal("SDL_Init: %s", SDL_GetError());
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
    Uint32 wflags = SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI |
                    (opt.fullscreen ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0);
    SDL_Window* win = SDL_CreateWindow("Angry Birds Reloaded", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, opt.width,
                                       opt.height, wflags);
    if (!win) fatal("SDL_CreateWindow: %s", SDL_GetError());
    {
        int w, h;
        SDL_GL_GetDrawableSize(win, &w, &h);
        android::g_width = w;
        android::g_height = h;
    }
    if (!gfx::create_context_pool(win, 4)) {
        SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
        if (!gfx::create_context_pool(win, 4)) fatal("could not create an OpenGL ES 3 context");
    }

    // ---- M2: initializers -----------------------------------------------------------------
    run_initializers(libmain);
    run_initializers(g_unity);
    run_initializers(il2cpp);
    if (cloudkit) run_initializers(cloudkit);
    if (stop_here(opt, "init")) return 0;

    // ---- M4: JNI_OnLoad -----------------------------------------------------------------------
    patch_debugger_wait();
    if (u64 onload = g_unity->lookup("JNI_OnLoad")) {
        u64 v = cpu::call(onload, {jni::vm(), 0});
        logf("[boot] libunity JNI_OnLoad returned 0x%llx\n", (unsigned long long)(v & 0xffffffff));
    } else {
        fatal("libunity.so exports no JNI_OnLoad");
    }
    if (u64 onload = il2cpp->lookup("JNI_OnLoad")) {
        u64 v = cpu::call(onload, {jni::vm(), 0});
        logf("[boot] libil2cpp JNI_OnLoad returned 0x%llx\n", (unsigned long long)(v & 0xffffffff));
    }
    if (cloudkit)
        if (u64 onload = cloudkit->lookup("JNI_OnLoad")) cpu::call(onload, {jni::vm(), 0});
    jni::dump_registered_natives();
    if (stop_here(opt, "jnionload")) return 0;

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
    if (stop_here(opt, "lifecycle")) return 0;

    // ---- M6: frame loop ------------------------------------------------------------------------
    s64 stop_frames = -1;
    if (opt.stop_after.rfind("frames:", 0) == 0) stop_frames = std::atoll(opt.stop_after.c_str() + 7);
    bool running = true, mouse_down = false;
    u64 calls = 0;
    s64 t0 = clock_now_ns(1), last_report = t0;
    while (running) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            switch (e.type) {
            case SDL_QUIT: running = false; break;
            case SDL_WINDOWEVENT:
                if (e.window.event == SDL_WINDOWEVENT_SIZE_CHANGED) {
                    int w, h;
                    SDL_GL_GetDrawableSize(win, &w, &h);
                    android::g_width = w;
                    android::g_height = h;
                    if (surfaceChanged) cpu::call(surfaceChanged, {env, player});
                } else if (e.window.event == SDL_WINDOWEVENT_FOCUS_GAINED && focus) {
                    cpu::call(focus, {env, player, 1});
                } else if (e.window.event == SDL_WINDOWEVENT_FOCUS_LOST && focus) {
                    cpu::call(focus, {env, player, 0});
                }
                break;
            case SDL_MOUSEBUTTONDOWN:
            case SDL_MOUSEBUTTONUP:
            case SDL_MOUSEMOTION: {
                if (e.button.button != SDL_BUTTON_LEFT && e.type != SDL_MOUSEMOTION) break;
                if (e.type == SDL_MOUSEMOTION && !mouse_down) break;
                int action = e.type == SDL_MOUSEBUTTONDOWN ? 0 : e.type == SDL_MOUSEBUTTONUP ? 1 : 2;
                mouse_down = e.type == SDL_MOUSEBUTTONDOWN || (mouse_down && e.type == SDL_MOUSEMOTION);
                int wx = e.type == SDL_MOUSEMOTION ? e.motion.x : e.button.x;
                int wy = e.type == SDL_MOUSEMOTION ? e.motion.y : e.button.y;
                int ww, wh;
                SDL_GetWindowSize(win, &ww, &wh);
                jni::Pointer p{0, static_cast<float>(wx) * android::g_width / std::max(ww, 1),
                               static_cast<float>(wy) * android::g_height / std::max(wh, 1)};
                u64 ev = jni::motion_event(action, 0, &p, 1, clock_now_ns(1));
                if (inject) cpu::call(inject, {env, player, ev, 0});
                break;
            }
            case SDL_KEYDOWN:
                if (e.key.keysym.sym == SDLK_ESCAPE && inject) cpu::call(inject, {env, player, jni::key_event(0, 4), 0});
                break;
            case SDL_KEYUP:
                if (e.key.keysym.sym == SDLK_ESCAPE && inject) cpu::call(inject, {env, player, jni::key_event(1, 4), 0});
                break;
            default: break;
            }
        }
        s64 now = clock_now_ns(1);
        android::pump_choreographer(now);
        android::pump_main_looper();
        u64 keep = cpu::call(render, {env, player});
        calls++;
        if ((keep & 0xff) == 0) logf("[loop] nativeRender returned false\n");
        if (now - last_report > 5000000000ll) {
            logf("[loop] %llu nativeRender calls, %llu frames presented (%.1f s)\n", (unsigned long long)calls,
                 (unsigned long long)gfx::g_frames.load(), (now - t0) / 1e9);
            last_report = now;
        }
        if (stop_frames >= 0 && static_cast<s64>(gfx::g_frames.load()) >= stop_frames) {
            logf("[boot] presented %llu frames; stopping as requested\n", (unsigned long long)gfx::g_frames.load());
            break;
        }
    }
    if (pause) cpu::call(pause, {env, player});
    jni::flush_prefs();
    logf("[exit] shutting down\n");
    std::fflush(nullptr);
    ExitProcess(0);
}

// EGL on top of SDL2 GL contexts, and the GLES 3.2 call bridge.
#include "android.h"
#include "bionic.h"
#include "gfx.h"

#include <SDL.h>

#include <GLES3/gl32.h>
#define GL_GLEXT_PROTOTYPES 1
#include <GLES2/gl2ext.h>

#include <mutex>
#include <string>
#include <vector>

namespace abr {

namespace gfx {

SDL_Window* g_window = nullptr;
static std::vector<SDL_GLContext> g_pool;       // shared contexts created up front
static std::vector<bool> g_pool_used;
static std::mutex g_pool_mutex;

PFNGLGETSTRINGPROC glGetStringPtr();

bool create_context_pool(SDL_Window* w, int count) {
    g_window = w;
    SDL_GL_SetAttribute(SDL_GL_SHARE_WITH_CURRENT_CONTEXT, 0);
    SDL_GLContext first = SDL_GL_CreateContext(w);
    if (!first) {
        logf("[gfx] SDL_GL_CreateContext failed: %s\n", SDL_GetError());
        return false;
    }
    g_pool.push_back(first);
    SDL_GL_SetAttribute(SDL_GL_SHARE_WITH_CURRENT_CONTEXT, 1);
    for (int i = 1; i < count; i++) {
        SDL_GL_MakeCurrent(w, first);
        SDL_GLContext c = SDL_GL_CreateContext(w);
        if (!c) {
            logf("[gfx] shared context %d failed: %s\n", i, SDL_GetError());
            break;
        }
        g_pool.push_back(c);
    }
    g_pool_used.assign(g_pool.size(), false);
    SDL_GL_MakeCurrent(w, first);
    logf("[gfx] GL_VENDOR=%s\n[gfx] GL_RENDERER=%s\n[gfx] GL_VERSION=%s\n[gfx] GLSL=%s\n",
         reinterpret_cast<const char*>(glGetStringPtr()(GL_VENDOR)), reinterpret_cast<const char*>(glGetStringPtr()(GL_RENDERER)),
         reinterpret_cast<const char*>(glGetStringPtr()(GL_VERSION)),
         reinterpret_cast<const char*>(glGetStringPtr()(GL_SHADING_LANGUAGE_VERSION)));
    SDL_GL_MakeCurrent(w, nullptr);
    logf("[gfx] %zu shared GL contexts ready\n", g_pool.size());
    return true;
}

PFNGLGETSTRINGPROC glGetStringPtr() {
    static PFNGLGETSTRINGPROC p = reinterpret_cast<PFNGLGETSTRINGPROC>(SDL_GL_GetProcAddress("glGetString"));
    return p;
}

std::atomic<u64> g_frames{0};

}  // namespace gfx

namespace {

// ---- EGL --------------------------------------------------------------------------
constexpr int EGL_SUCCESS = 0x3000, EGL_BAD_ATTRIBUTE = 0x3004, EGL_BAD_CONFIG = 0x3005;
constexpr u64 kDisplay = 0xD15B1A1;

struct EglConfig {
    int id, r, g, b, a, depth, stencil, samples;
};
const EglConfig kConfigs[] = {
    {1, 8, 8, 8, 8, 24, 8, 0},
    {2, 8, 8, 8, 0, 24, 8, 0},
    {3, 8, 8, 8, 8, 16, 0, 0},
    {4, 5, 6, 5, 0, 16, 0, 0},
};

struct EglSurface {
    bool window;
    int w, h;
};
struct EglContext {
    int pool_index;
};

thread_local int tl_egl_error = EGL_SUCCESS;
thread_local u64 tl_ctx = 0, tl_draw = 0, tl_read = 0;

const EglConfig* cfg_of(u64 h) {
    for (auto& c : kConfigs)
        if (static_cast<u64>(c.id) == h) return &c;
    return nullptr;
}

int cfg_attrib(const EglConfig& c, int attr) {
    switch (attr) {
    case 0x3020: return c.r + c.g + c.b + c.a;  // EGL_BUFFER_SIZE
    case 0x3021: return c.a;                    // EGL_ALPHA_SIZE
    case 0x3022: return c.b;
    case 0x3023: return c.g;
    case 0x3024: return c.r;
    case 0x3025: return c.depth;
    case 0x3026: return c.stencil;
    case 0x3027: return 0x3038;                 // EGL_CONFIG_CAVEAT = EGL_NONE
    case 0x3028: return c.id;                   // EGL_CONFIG_ID
    case 0x3031: return c.samples;              // EGL_SAMPLES
    case 0x3032: return c.samples ? 1 : 0;      // EGL_SAMPLE_BUFFERS
    case 0x3033: return 0x0004 | 0x0001;        // EGL_SURFACE_TYPE: WINDOW|PBUFFER
    case 0x3040: return 0x0004 | 0x0040;        // EGL_RENDERABLE_TYPE: ES2|ES3
    case 0x3042: return 0x0004 | 0x0040;        // EGL_CONFORMANT
    case 0x302E: return 1;                      // EGL_NATIVE_VISUAL_ID (WINDOW_FORMAT_RGBA_8888)
    case 0x302F: return 0;                      // EGL_NATIVE_VISUAL_TYPE
    case 0x3039: return 0;                      // EGL_MIN_SWAP_INTERVAL
    case 0x303A: return 4;                      // EGL_MAX_SWAP_INTERVAL... (0x303C is max)
    case 0x303C: return 4;
    case 0x303B: return 0;                      // EGL_MIN_SWAP_INTERVAL
    case 0x3029: return 0;                      // EGL_LEVEL
    case 0x3142: return 0;                      // EGL_RECORDABLE_ANDROID
    case 0x3339: return 0;                      // EGL_COLOR_COMPONENT_TYPE_EXT (fixed)
    default: return 0;
    }
}

u64 egl_get_display(u64) { return kDisplay; }
int egl_initialize(u64, u64 major, u64 minor) {
    if (major) *gptr<s32>(major) = 1;
    if (minor) *gptr<s32>(minor) = 4;
    return 1;
}
int egl_terminate(u64) { return 1; }
int egl_get_error() {
    int e = tl_egl_error;
    tl_egl_error = EGL_SUCCESS;
    return e;
}
u64 egl_query_string(u64, int name) {
    static char vendor[] = "abreloaded", version[] = "1.4 abreloaded", apis[] = "OpenGL_ES",
                exts[] = "EGL_KHR_create_context EGL_KHR_surfaceless_context EGL_KHR_get_all_proc_addresses";
    switch (name) {
    case 0x3053: return gaddr(vendor);
    case 0x3054: return gaddr(version);
    case 0x3055: return gaddr(exts);
    case 0x308D: return gaddr(apis);
    default: return 0;
    }
}
int egl_choose_config(u64, u64 attribs, u64 configs, int size, u64 num) {
    int want_r = 0, want_g = 0, want_b = 0, want_a = 0, want_d = 0, want_s = 0, want_samples = 0;
    if (attribs) {
        for (const s32* a = gptr<s32>(attribs); a[0] != 0x3038; a += 2) {
            switch (a[0]) {
            case 0x3024: want_r = a[1]; break;
            case 0x3023: want_g = a[1]; break;
            case 0x3022: want_b = a[1]; break;
            case 0x3021: want_a = a[1]; break;
            case 0x3025: want_d = a[1]; break;
            case 0x3026: want_s = a[1]; break;
            case 0x3031: want_samples = a[1]; break;
            default: break;
            }
        }
    }
    int n = 0;
    for (auto& c : kConfigs) {
        if (c.r < want_r || c.g < want_g || c.b < want_b || c.a < want_a || c.depth < want_d || c.stencil < want_s)
            continue;
        if (want_samples > 0 && c.samples < want_samples) continue;
        if (configs && n < size) gptr<u64>(configs)[n] = static_cast<u64>(c.id);
        n++;
        if (configs && n >= size) break;
    }
    if (num) *gptr<s32>(num) = n;
    ABR_TRACE("egl", "[egl] eglChooseConfig -> %d configs\n", n);
    return 1;
}
int egl_get_config_attrib(u64, u64 cfg, int attr, u64 value) {
    const EglConfig* c = cfg_of(cfg);
    if (!c) {
        tl_egl_error = EGL_BAD_CONFIG;
        return 0;
    }
    *gptr<s32>(value) = cfg_attrib(*c, attr);
    return 1;
}
u64 egl_create_window_surface(u64, u64, u64, u64) {
    auto* s = new EglSurface{true, 0, 0};
    ABR_TRACE("egl", "[egl] eglCreateWindowSurface -> %p\n", static_cast<void*>(s));
    return gaddr(s);
}
u64 egl_create_pbuffer_surface(u64, u64, u64 attribs) {
    auto* s = new EglSurface{false, 1, 1};
    if (attribs)
        for (const s32* a = gptr<s32>(attribs); a[0] != 0x3038; a += 2) {
            if (a[0] == 0x3057) s->w = a[1];
            if (a[0] == 0x3056) s->h = a[1];
        }
    return gaddr(s);
}
int egl_destroy_surface(u64, u64 s) {
    delete gptr<EglSurface>(s);
    return 1;
}
int egl_query_surface(u64, u64 s, int attr, u64 value) {
    EglSurface* surf = gptr<EglSurface>(s);
    int w = android::g_width, h = android::g_height;
    if (surf && !surf->window) {
        w = surf->w;
        h = surf->h;
    }
    switch (attr) {
    case 0x3057: *gptr<s32>(value) = w; return 1;  // EGL_WIDTH
    case 0x3056: *gptr<s32>(value) = h; return 1;  // EGL_HEIGHT
    case 0x3028: *gptr<s32>(value) = 1; return 1;  // EGL_CONFIG_ID
    case 0x3093: *gptr<s32>(value) = 0x3094; return 1;  // EGL_SWAP_BEHAVIOR = BUFFER_DESTROYED
    default: *gptr<s32>(value) = 0; return 1;
    }
}
int egl_surface_attrib(u64, u64, int, int) { return 1; }
u64 egl_create_context(u64, u64, u64 share, u64 attribs) {
    (void)share;
    (void)attribs;
    std::lock_guard lk(gfx::g_pool_mutex);
    for (size_t i = 0; i < gfx::g_pool.size(); i++) {
        if (!gfx::g_pool_used[i]) {
            gfx::g_pool_used[i] = true;
            auto* c = new EglContext{static_cast<int>(i)};
            logf("[egl] eglCreateContext -> pool context %zu (share %s)\n", i, share ? "yes" : "no");
            return gaddr(c);
        }
    }
    logf("[egl] eglCreateContext: context pool exhausted\n");
    tl_egl_error = 0x3003;  // EGL_BAD_ALLOC
    return 0;
}
int egl_destroy_context(u64, u64 c) {
    EglContext* ctx = gptr<EglContext>(c);
    if (!ctx) return 0;
    std::lock_guard lk(gfx::g_pool_mutex);
    gfx::g_pool_used[ctx->pool_index] = false;
    delete ctx;
    return 1;
}
int egl_make_current(u64, u64 draw, u64 read, u64 c) {
    EglContext* ctx = gptr<EglContext>(c);
    int r = SDL_GL_MakeCurrent(gfx::g_window, ctx ? gfx::g_pool[ctx->pool_index] : nullptr);
    if (r != 0) {
        logf("[egl] eglMakeCurrent failed: %s\n", SDL_GetError());
        tl_egl_error = 0x3002;
        return 0;
    }
    tl_ctx = c;
    tl_draw = draw;
    tl_read = read;
    ABR_TRACE("egl", "[egl] eglMakeCurrent ctx=%llx on tid %d\n", (unsigned long long)c, cpu::self()->tid);
    return 1;
}
u64 egl_get_current_context() { return tl_ctx; }
u64 egl_get_current_surface(int which) { return which == 0x305A ? tl_draw : tl_read; }
int egl_swap_buffers(u64, u64) {
    SDL_GL_SwapWindow(gfx::g_window);
    gfx::g_frames++;
    return 1;
}
int egl_swap_interval(u64, int n) {
    SDL_GL_SetSwapInterval(n);
    return 1;
}
u64 egl_get_proc_address(u64 name) {
    u64 r = imports::resolve(gstr(name));
    ABR_TRACE("egl", "[egl] eglGetProcAddress(%s) -> %llx\n", gstr(name), (unsigned long long)r);
    return r;
}

// ---- GLES bridge -----------------------------------------------------------------
struct GlEntry {
    const char* name;
    void* fn;
};

template <typename Sig>
void gl_bridge(cpu::Regs& r, void* user) {
    auto* e = static_cast<GlEntry*>(user);
    void* fn = e->fn;
    if (!fn) {
        fn = SDL_GL_GetProcAddress(e->name);
        if (!fn) {
            static std::mutex m;
            std::lock_guard lk(m);
            logf("[gl] host driver lacks %s; returning 0\n", e->name);
            r.set_x(0, 0);
            return;
        }
        e->fn = fn;
    }
    abi::Invoker<Sig>::invoke(r, reinterpret_cast<Sig>(fn));
}

void gl_debug_callback_noop(cpu::Regs&, void*) {}

}  // namespace

void register_egl_gles() {
    ABR_REG("eglGetDisplay", egl_get_display);
    ABR_REG("eglInitialize", egl_initialize);
    ABR_REG("eglTerminate", egl_terminate);
    ABR_REG("eglGetError", egl_get_error);
    ABR_REG("eglQueryString", egl_query_string);
    ABR_REG("eglChooseConfig", egl_choose_config);
    ABR_REG("eglGetConfigAttrib", egl_get_config_attrib);
    ABR_REG("eglCreateWindowSurface", egl_create_window_surface);
    ABR_REG("eglCreatePbufferSurface", egl_create_pbuffer_surface);
    ABR_REG("eglDestroySurface", egl_destroy_surface);
    ABR_REG("eglQuerySurface", egl_query_surface);
    ABR_REG("eglSurfaceAttrib", egl_surface_attrib);
    ABR_REG("eglCreateContext", egl_create_context);
    ABR_REG("eglDestroyContext", egl_destroy_context);
    ABR_REG("eglMakeCurrent", egl_make_current);
    ABR_REG("eglGetCurrentContext", egl_get_current_context);
    ABR_REG("eglGetCurrentSurface", egl_get_current_surface);
    ABR_REG("eglSwapBuffers", egl_swap_buffers);
    ABR_REG("eglSwapInterval", egl_swap_interval);
    ABR_REG("eglGetProcAddress", egl_get_proc_address);

#define GLF(name)                                                               \
    {                                                                           \
        static GlEntry e{#name, nullptr};                                       \
        imports::add(#name, &gl_bridge<decltype(&::name)>, &e);                 \
    }
#include "gl_funcs.inc"
#undef GLF
    imports::add("glDebugMessageCallback", &gl_debug_callback_noop);
    imports::add("glDebugMessageCallbackKHR", &gl_debug_callback_noop);
}

}  // namespace abr

// Vulkan bridge: guest (Android) Vulkan calls -> host vulkan-1.dll.
//
// Vulkan structures use fixed-width types and pointers only, so their layout is
// identical for AArch64 LP64 and Win64; guest pointers are host pointers. The
// differences handled here are the Android surface (mapped to a Win32 surface on
// the SDL window), guest allocation callbacks (dropped), and debug callback
// extensions (hidden, since the driver would call guest code directly).
#include "bionic.h"
#include "gfx.h"

#include <windows.h>

#define VK_USE_PLATFORM_WIN32_KHR 1
#include <vulkan/vulkan.h>

#include <SDL.h>
#include <SDL_syswm.h>
#include <SDL_vulkan.h>

#include <atomic>
#include <mutex>
#include <string>
#include <vector>

namespace abr {

namespace vk {

namespace {
PFN_vkGetInstanceProcAddr g_gipa = nullptr;
std::atomic<VkInstance> g_instance{VK_NULL_HANDLE};
HWND g_hwnd = nullptr;

PFN_vkVoidFunction host_proc(const char* name) {
    if (!g_gipa) return nullptr;
    VkInstance inst = g_instance.load();
    PFN_vkVoidFunction f = g_gipa(inst, name);
    if (!f && inst) f = g_gipa(VK_NULL_HANDLE, name);
    return f;
}

template <typename F>
F host(const char* name) {
    return reinterpret_cast<F>(host_proc(name));
}

const char* kAndroidSurface = "VK_KHR_android_surface";
bool hidden_extension(const char* n) {
    return std::strcmp(n, "VK_EXT_debug_report") == 0 || std::strcmp(n, "VK_EXT_debug_utils") == 0 ||
           std::strcmp(n, "VK_EXT_debug_marker") == 0 || std::strcmp(n, "VK_EXT_device_memory_report") == 0;
}

// ---- generic bridge -----------------------------------------------------------------
struct VkEntry {
    const char* name;
    void* fn;
};

template <typename T>
T vk_arg(abi::ArgCursor& c) {
    if constexpr (std::is_same_v<T, const VkAllocationCallbacks*>) {
        c.next_int();
        return nullptr;  // guest allocators would be called by the host driver
    } else {
        return abi::get_arg<T>(c);
    }
}

template <typename Sig>
struct VkInvoker;
template <typename R, typename... A>
struct VkInvoker<R (*)(A...)> {
    static void invoke(cpu::Regs& r, R (*fn)(A...)) {
        abi::ArgCursor c(r);
        std::tuple<A...> args{vk_arg<A>(c)...};
        if constexpr (std::is_void_v<R>) std::apply(fn, args);
        else abi::set_ret<R>(r, std::apply(fn, args));
    }
};

template <typename Sig>
void vk_bridge(cpu::Regs& r, void* user) {
    auto* e = static_cast<VkEntry*>(user);
    void* fn = e->fn;
    if (!fn) {
        fn = reinterpret_cast<void*>(host_proc(e->name));
        if (!fn) {
            logf("[vk] host has no %s\n", e->name);
            r.set_x(0, static_cast<u64>(static_cast<s64>(VK_ERROR_EXTENSION_NOT_PRESENT)));
            return;
        }
        if (g_instance.load()) e->fn = fn;
    }
    ABR_TRACE("vkcalls", "[vk] %s\n", e->name);
    VkInvoker<Sig>::invoke(r, reinterpret_cast<Sig>(fn));
}

// ---- manual entry points --------------------------------------------------------------
VkResult filtered_props(std::vector<VkExtensionProperties>& all, uint32_t* count, VkExtensionProperties* props) {
    if (!props) {
        *count = static_cast<uint32_t>(all.size());
        return VK_SUCCESS;
    }
    uint32_t n = std::min<uint32_t>(*count, static_cast<uint32_t>(all.size()));
    std::memcpy(props, all.data(), n * sizeof(VkExtensionProperties));
    *count = n;
    return n < all.size() ? VK_INCOMPLETE : VK_SUCCESS;
}

VkResult VKAPI_CALL g_enum_instance_ext(const char* layer, uint32_t* count, VkExtensionProperties* props) {
    auto fn = host<PFN_vkEnumerateInstanceExtensionProperties>("vkEnumerateInstanceExtensionProperties");
    if (layer) {
        *count = 0;
        return VK_ERROR_LAYER_NOT_PRESENT;
    }
    uint32_t n = 0;
    VkResult r = fn(nullptr, &n, nullptr);
    if (r != VK_SUCCESS) return r;
    std::vector<VkExtensionProperties> host_ext(n), out;
    fn(nullptr, &n, host_ext.data());
    for (auto& e : host_ext)
        if (!hidden_extension(e.extensionName)) out.push_back(e);
    VkExtensionProperties android{};
    std::snprintf(android.extensionName, sizeof android.extensionName, "%s", kAndroidSurface);
    android.specVersion = 6;
    out.push_back(android);
    return filtered_props(out, count, props);
}

VkResult VKAPI_CALL g_enum_device_ext(VkPhysicalDevice pd, const char* layer, uint32_t* count, VkExtensionProperties* props) {
    auto fn = host<PFN_vkEnumerateDeviceExtensionProperties>("vkEnumerateDeviceExtensionProperties");
    if (layer) {
        *count = 0;
        return VK_ERROR_LAYER_NOT_PRESENT;
    }
    uint32_t n = 0;
    VkResult r = fn(pd, nullptr, &n, nullptr);
    if (r != VK_SUCCESS) return r;
    std::vector<VkExtensionProperties> host_ext(n), out;
    fn(pd, nullptr, &n, host_ext.data());
    for (auto& e : host_ext)
        if (!hidden_extension(e.extensionName)) out.push_back(e);
    return filtered_props(out, count, props);
}

VkResult VKAPI_CALL g_create_instance(const VkInstanceCreateInfo* ci, const VkAllocationCallbacks*, VkInstance* out) {
    VkInstanceCreateInfo c = *ci;
    std::vector<const char*> exts;
    bool want_surface = false;
    for (uint32_t i = 0; i < ci->enabledExtensionCount; i++) {
        const char* e = ci->ppEnabledExtensionNames[i];
        if (std::strcmp(e, kAndroidSurface) == 0) {
            want_surface = true;
            continue;
        }
        if (hidden_extension(e)) continue;
        exts.push_back(e);
    }
    if (want_surface) exts.push_back(VK_KHR_WIN32_SURFACE_EXTENSION_NAME);
    c.enabledExtensionCount = static_cast<uint32_t>(exts.size());
    c.ppEnabledExtensionNames = exts.data();
    c.enabledLayerCount = 0;
    c.ppEnabledLayerNames = nullptr;
    // Drop debug callback structures from the pNext chain (they carry guest function pointers).
    const void** link = &c.pNext;
    while (*link) {
        auto* s = static_cast<const VkBaseInStructure*>(*link);
        if (s->sType == VK_STRUCTURE_TYPE_DEBUG_REPORT_CALLBACK_CREATE_INFO_EXT ||
            s->sType == VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT)
            *link = s->pNext;
        else
            link = const_cast<const void**>(reinterpret_cast<const void* const*>(&s->pNext));
    }
    const VkApplicationInfo* app = ci->pApplicationInfo;
    logf("[vk] vkCreateInstance app='%s' engine='%s' api=%u.%u extensions=%u\n", app && app->pApplicationName ? app->pApplicationName : "",
         app && app->pEngineName ? app->pEngineName : "", app ? VK_API_VERSION_MAJOR(app->apiVersion) : 0,
         app ? VK_API_VERSION_MINOR(app->apiVersion) : 0, c.enabledExtensionCount);
    auto fn = host<PFN_vkCreateInstance>("vkCreateInstance");
    VkResult r = fn(&c, nullptr, out);
    if (r == VK_SUCCESS) g_instance = *out;
    else logf("[vk] vkCreateInstance failed: %d\n", r);
    return r;
}

VkResult VKAPI_CALL g_create_android_surface(VkInstance inst, const void*, const VkAllocationCallbacks*, VkSurfaceKHR* out) {
    VkWin32SurfaceCreateInfoKHR wi{VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR};
    wi.hinstance = GetModuleHandleW(nullptr);
    wi.hwnd = g_hwnd;
    auto fn = host<PFN_vkCreateWin32SurfaceKHR>("vkCreateWin32SurfaceKHR");
    VkResult r = fn ? fn(inst, &wi, nullptr, out) : VK_ERROR_EXTENSION_NOT_PRESENT;
    logf("[vk] vkCreateAndroidSurfaceKHR -> Win32 surface (result %d)\n", r);
    return r;
}

VkResult VKAPI_CALL g_queue_present(VkQueue q, const VkPresentInfoKHR* info) {
    static auto fn = host<PFN_vkQueuePresentKHR>("vkQueuePresentKHR");
    VkResult r = fn(q, info);
    gfx::g_frames++;
    return r;
}

VkResult VKAPI_CALL g_debug_unsupported(VkInstance, const void*, const VkAllocationCallbacks*, void* out) {
    if (out) *static_cast<u64*>(out) = 0;
    return VK_ERROR_EXTENSION_NOT_PRESENT;
}
void VKAPI_CALL g_debug_destroy(VkInstance, u64, const VkAllocationCallbacks*) {}

bool is_manual(const char* n) {
    static const char* manual[] = {"vkEnumerateInstanceExtensionProperties", "vkEnumerateDeviceExtensionProperties",
                                   "vkCreateInstance", "vkCreateAndroidSurfaceKHR", "vkQueuePresentKHR",
                                   "vkGetInstanceProcAddr", "vkGetDeviceProcAddr"};
    for (const char* m : manual)
        if (std::strcmp(m, n) == 0) return true;
    return false;
}

u64 g_get_instance_proc(VkInstance, u64 pname) {
    const char* n = gstr(pname);
    u64 stub = imports::resolve(n);
    if (!stub || std::strncmp(n, "vk", 2) != 0) return 0;
    if (!is_manual(n) && !host_proc(n)) {
        ABR_TRACE("vk", "[vk] vkGetInstanceProcAddr(%s) -> NULL (host lacks it)\n", n);
        return 0;
    }
    return stub;
}
u64 g_get_device_proc(VkDevice dev, u64 pname) {
    const char* n = gstr(pname);
    static auto gdpa = host<PFN_vkGetDeviceProcAddr>("vkGetDeviceProcAddr");
    u64 stub = imports::resolve(n);
    if (!stub || std::strncmp(n, "vk", 2) != 0) return 0;
    if (!is_manual(n) && gdpa && !gdpa(dev, n)) return 0;
    return stub;
}

}  // namespace

bool init(SDL_Window* w) {
    if (SDL_Vulkan_LoadLibrary(nullptr) != 0) {
        logf("[vk] cannot load the Vulkan loader: %s\n", SDL_GetError());
        return false;
    }
    g_gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(SDL_Vulkan_GetVkGetInstanceProcAddr());
    SDL_SysWMinfo info;
    SDL_VERSION(&info.version);
    if (!SDL_GetWindowWMInfo(w, &info)) return false;
    g_hwnd = info.info.win.window;
    logf("[vk] host Vulkan loader ready\n");
    return g_gipa != nullptr;
}

}  // namespace vk

void register_vulkan() {
    using namespace vk;
    imports::add("vkEnumerateInstanceExtensionProperties", &abi::bridge<&g_enum_instance_ext>);
    imports::add("vkEnumerateDeviceExtensionProperties", &abi::bridge<&g_enum_device_ext>);
    imports::add("vkCreateInstance", &abi::bridge<&g_create_instance>);
    imports::add("vkCreateAndroidSurfaceKHR", &abi::bridge<&g_create_android_surface>);
    imports::add("vkQueuePresentKHR", &abi::bridge<&g_queue_present>);
    imports::add("vkGetInstanceProcAddr", &abi::bridge<&g_get_instance_proc>);
    imports::add("vkGetDeviceProcAddr", &abi::bridge<&g_get_device_proc>);
    imports::add("vkCreateDebugUtilsMessengerEXT", &abi::bridge<&g_debug_unsupported>);
    imports::add("vkCreateDebugReportCallbackEXT", &abi::bridge<&g_debug_unsupported>);
    imports::add("vkDestroyDebugUtilsMessengerEXT", &abi::bridge<&g_debug_destroy>);
    imports::add("vkDestroyDebugReportCallbackEXT", &abi::bridge<&g_debug_destroy>);
#define VKF(name)                                                        \
    {                                                                    \
        static VkEntry e{#name, nullptr};                                \
        imports::add(#name, &vk_bridge<decltype(&::name)>, &e);          \
    }
#include "vk_funcs.inc"
#undef VKF
}

}  // namespace abr

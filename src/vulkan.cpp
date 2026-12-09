// Vulkan bridge: guest (Android) Vulkan calls -> host vulkan-1.dll.
//
// Vulkan structures use fixed-width types and pointers only, so their layout is
// identical for AArch64 LP64 and Win64; guest pointers are host pointers. The
// differences handled here are the Android surface (mapped to a Win32 surface on
// the SDL window), guest allocation callbacks (dropped), and debug callback
// extensions (hidden, since the driver would call guest code directly).
#include "bionic.h"
#include "android.h"
#include "gfx.h"

#include <windows.h>

#define VK_USE_PLATFORM_WIN32_KHR 1
#include <vulkan/vulkan.h>

#include <SDL.h>
#include <SDL_syswm.h>
#include <SDL_vulkan.h>

#include <algorithm>
#include <atomic>
#include <map>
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

VkResult VKAPI_CALL g_debug_unsupported(VkInstance, const void*, const VkAllocationCallbacks*, void* out) {
    if (out) *static_cast<u64*>(out) = 0;
    return VK_ERROR_EXTENSION_NOT_PRESENT;
}
void VKAPI_CALL g_debug_destroy(VkInstance, u64, const VkAllocationCallbacks*) {}

bool is_manual(const char* n) {
    static const char* manual[] = {"vkEnumerateInstanceExtensionProperties", "vkEnumerateDeviceExtensionProperties",
                                   "vkCreateInstance", "vkCreateAndroidSurfaceKHR", "vkQueuePresentKHR",
                                   "vkGetInstanceProcAddr", "vkGetDeviceProcAddr", "vkCreateDevice",
                                   "vkGetDeviceQueue", "vkCreateSwapchainKHR", "vkGetSwapchainImagesKHR"};
    for (const char* m : manual)
        if (std::strcmp(m, n) == 0) return true;
    return false;
}

// ---- screenshot support (--screenshot=FRAME) -----------------------------------------
std::mutex g_sc_mutex;
VkDevice g_device = VK_NULL_HANDLE;
VkPhysicalDevice g_phys = VK_NULL_HANDLE;
std::map<VkQueue, uint32_t> g_queue_family;
struct SwapInfo {
    VkFormat format;
    VkExtent2D extent;
    std::vector<VkImage> images;
};
std::map<VkSwapchainKHR, SwapInfo> g_swapchains;

VkResult VKAPI_CALL g_create_device(VkPhysicalDevice pd, const VkDeviceCreateInfo* ci, const VkAllocationCallbacks*, VkDevice* out) {
    VkResult r = host<PFN_vkCreateDevice>("vkCreateDevice")(pd, ci, nullptr, out);
    if (r == VK_SUCCESS) {
        std::lock_guard lk(g_sc_mutex);
        g_device = *out;
        g_phys = pd;
        VkPhysicalDeviceProperties props;
        host<PFN_vkGetPhysicalDeviceProperties>("vkGetPhysicalDeviceProperties")(pd, &props);
        logf("[vk] vkCreateDevice on '%s' (%u device extensions)\n", props.deviceName, ci->enabledExtensionCount);
    }
    return r;
}
void VKAPI_CALL g_get_device_queue(VkDevice d, uint32_t family, uint32_t index, VkQueue* q) {
    host<PFN_vkGetDeviceQueue>("vkGetDeviceQueue")(d, family, index, q);
    std::lock_guard lk(g_sc_mutex);
    g_queue_family[*q] = family;
}
VkResult VKAPI_CALL g_create_swapchain(VkDevice d, const VkSwapchainCreateInfoKHR* ci, const VkAllocationCallbacks*, VkSwapchainKHR* out) {
    VkSwapchainCreateInfoKHR c = *ci;
    c.imageUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    // Uncapped frame rate presents through MAILBOX (no tearing) or IMMEDIATE; --no-vsync prefers
    // IMMEDIATE. Otherwise keep the game's FIFO, which waits for the host display's vblank.
    if (android::g_target_fps.load() == 0 || android::g_no_vsync.load()) {
        auto modes_fn = host<PFN_vkGetPhysicalDeviceSurfacePresentModesKHR>("vkGetPhysicalDeviceSurfacePresentModesKHR");
        uint32_t n = 0;
        std::vector<VkPresentModeKHR> modes;
        if (modes_fn && g_phys && modes_fn(g_phys, ci->surface, &n, nullptr) == VK_SUCCESS) {
            modes.resize(n);
            modes_fn(g_phys, ci->surface, &n, modes.data());
        }
        auto has = [&](VkPresentModeKHR m) { return std::find(modes.begin(), modes.end(), m) != modes.end(); };
        VkPresentModeKHR first = android::g_no_vsync.load() ? VK_PRESENT_MODE_IMMEDIATE_KHR : VK_PRESENT_MODE_MAILBOX_KHR;
        VkPresentModeKHR second = first == VK_PRESENT_MODE_MAILBOX_KHR ? VK_PRESENT_MODE_IMMEDIATE_KHR : VK_PRESENT_MODE_MAILBOX_KHR;
        if (has(first)) c.presentMode = first;
        else if (has(second)) c.presentMode = second;
    }
    VkResult r = host<PFN_vkCreateSwapchainKHR>("vkCreateSwapchainKHR")(d, &c, nullptr, out);
    if (r != VK_SUCCESS) {
        c.imageUsage = ci->imageUsage;
        r = host<PFN_vkCreateSwapchainKHR>("vkCreateSwapchainKHR")(d, &c, nullptr, out);
    }
    logf("[vk] vkCreateSwapchainKHR %ux%u format %d images>=%u present mode %d -> %d\n", ci->imageExtent.width,
         ci->imageExtent.height, ci->imageFormat, ci->minImageCount, c.presentMode, r);
    if (r == VK_SUCCESS) {
        std::lock_guard lk(g_sc_mutex);
        g_swapchains[*out] = {ci->imageFormat, ci->imageExtent, {}};
    }
    return r;
}
VkResult VKAPI_CALL g_get_swapchain_images(VkDevice d, VkSwapchainKHR sc, uint32_t* count, VkImage* images) {
    VkResult r = host<PFN_vkGetSwapchainImagesKHR>("vkGetSwapchainImagesKHR")(d, sc, count, images);
    if (images && (r == VK_SUCCESS || r == VK_INCOMPLETE)) {
        std::lock_guard lk(g_sc_mutex);
        g_swapchains[sc].images.assign(images, images + *count);
    }
    return r;
}

void write_bmp(const std::string& path, const u8* px, u32 w, u32 h, bool bgr) {
    FILE* f = _wfopen(std::wstring(path.begin(), path.end()).c_str(), L"wb");
    if (!f) return;
    u32 row = w * 3, pad = (4 - row % 4) % 4, size = 54 + (row + pad) * h;
    u8 hdr[54] = {'B', 'M'};
    std::memcpy(hdr + 2, &size, 4);
    u32 off = 54, dib = 40, planes_bpp = 1 | (24 << 16);
    std::memcpy(hdr + 10, &off, 4);
    std::memcpy(hdr + 14, &dib, 4);
    std::memcpy(hdr + 18, &w, 4);
    std::memcpy(hdr + 22, &h, 4);
    std::memcpy(hdr + 26, &planes_bpp, 4);
    std::fwrite(hdr, 1, 54, f);
    std::vector<u8> line(row + pad, 0);
    for (u32 y = 0; y < h; y++) {
        const u8* src = px + static_cast<size_t>(h - 1 - y) * w * 4;
        for (u32 x = 0; x < w; x++) {
            line[x * 3 + 0] = src[x * 4 + (bgr ? 0 : 2)];
            line[x * 3 + 1] = src[x * 4 + 1];
            line[x * 3 + 2] = src[x * 4 + (bgr ? 2 : 0)];
        }
        std::fwrite(line.data(), 1, line.size(), f);
    }
    std::fclose(f);
}

// Copy the image about to be presented into a BMP. Returns the semaphore the present
// must wait on instead of the application's (or VK_NULL_HANDLE on failure).
VkSemaphore capture(VkQueue q, const VkPresentInfoKHR* info, const std::string& path) {
    std::lock_guard lk(g_sc_mutex);
    auto sit = g_swapchains.find(info->pSwapchains[0]);
    auto qit = g_queue_family.find(q);
    if (sit == g_swapchains.end() || qit == g_queue_family.end() || sit->second.images.empty()) return VK_NULL_HANDLE;
    const SwapInfo& sw = sit->second;
    VkImage img = sw.images[info->pImageIndices[0]];
    VkDevice d = g_device;
    u32 w = sw.extent.width, h = sw.extent.height;
    VkDeviceSize bytes = static_cast<VkDeviceSize>(w) * h * 4;

    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = bytes;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VkBuffer buf;
    host<PFN_vkCreateBuffer>("vkCreateBuffer")(d, &bci, nullptr, &buf);
    VkMemoryRequirements req;
    host<PFN_vkGetBufferMemoryRequirements>("vkGetBufferMemoryRequirements")(d, buf, &req);
    VkPhysicalDeviceMemoryProperties mp;
    host<PFN_vkGetPhysicalDeviceMemoryProperties>("vkGetPhysicalDeviceMemoryProperties")(g_phys, &mp);
    uint32_t type = 0;
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
        auto want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        if ((req.memoryTypeBits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) {
            type = i;
            break;
        }
    }
    VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = type;
    VkDeviceMemory mem;
    host<PFN_vkAllocateMemory>("vkAllocateMemory")(d, &mai, nullptr, &mem);
    host<PFN_vkBindBufferMemory>("vkBindBufferMemory")(d, buf, mem, 0);

    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pci.queueFamilyIndex = qit->second;
    VkCommandPool pool;
    host<PFN_vkCreateCommandPool>("vkCreateCommandPool")(d, &pci, nullptr, &pool);
    VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cai.commandPool = pool;
    cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cai.commandBufferCount = 1;
    VkCommandBuffer cb;
    host<PFN_vkAllocateCommandBuffers>("vkAllocateCommandBuffers")(d, &cai, &cb);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    host<PFN_vkBeginCommandBuffer>("vkBeginCommandBuffer")(cb, &bi);
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = VK_ACCESS_MEMORY_READ_BIT;
    b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    b.oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    auto barrier = host<PFN_vkCmdPipelineBarrier>("vkCmdPipelineBarrier");
    barrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {w, h, 1};
    host<PFN_vkCmdCopyImageToBuffer>("vkCmdCopyImageToBuffer")(cb, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf, 1, &region);
    std::swap(b.oldLayout, b.newLayout);
    b.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT;
    barrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    host<PFN_vkEndCommandBuffer>("vkEndCommandBuffer")(cb);

    VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    VkSemaphore done;
    host<PFN_vkCreateSemaphore>("vkCreateSemaphore")(d, &sci, nullptr, &done);
    std::vector<VkPipelineStageFlags> stages(info->waitSemaphoreCount, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.waitSemaphoreCount = info->waitSemaphoreCount;
    si.pWaitSemaphores = info->pWaitSemaphores;
    si.pWaitDstStageMask = stages.data();
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cb;
    si.signalSemaphoreCount = 1;
    si.pSignalSemaphores = &done;
    host<PFN_vkQueueSubmit>("vkQueueSubmit")(q, 1, &si, VK_NULL_HANDLE);
    host<PFN_vkQueueWaitIdle>("vkQueueWaitIdle")(q);
    void* px = nullptr;
    host<PFN_vkMapMemory>("vkMapMemory")(d, mem, 0, bytes, 0, &px);
    bool bgr = sw.format == VK_FORMAT_B8G8R8A8_UNORM || sw.format == VK_FORMAT_B8G8R8A8_SRGB;
    write_bmp(path, static_cast<u8*>(px), w, h, bgr);
    host<PFN_vkUnmapMemory>("vkUnmapMemory")(d, mem);
    host<PFN_vkDestroyCommandPool>("vkDestroyCommandPool")(d, pool, nullptr);
    host<PFN_vkDestroyBuffer>("vkDestroyBuffer")(d, buf, nullptr);
    host<PFN_vkFreeMemory>("vkFreeMemory")(d, mem, nullptr);
    logf("[vk] screenshot %ux%u written to %s\n", w, h, path.c_str());
    return done;
}

}  // namespace

std::vector<u64> g_screenshot_frames;
std::string g_screenshot_dir;

namespace {

VkResult VKAPI_CALL g_queue_present_capture(VkQueue q, const VkPresentInfoKHR* info) {
    static auto fn = host<PFN_vkQueuePresentKHR>("vkQueuePresentKHR");
    u64 frame = gfx::g_frames.load() + 1;
    VkPresentInfoKHR pi = *info;
    VkSemaphore sem = VK_NULL_HANDLE;
    for (u64 f : g_screenshot_frames) {
        if (f == frame && info->swapchainCount > 0) {
            sem = capture(q, info, g_screenshot_dir + "\\screenshot_" + std::to_string(frame) + ".bmp");
            if (sem) {
                pi.waitSemaphoreCount = 1;
                pi.pWaitSemaphores = &sem;
            }
        }
    }
    VkResult r = fn(q, &pi);
    gfx::g_frames++;
    return r;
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
    // Hooks registered after the generated table so they replace those entries.
    imports::add("vkQueuePresentKHR", &abi::bridge<&g_queue_present_capture>);
    imports::add("vkCreateDevice", &abi::bridge<&g_create_device>);
    imports::add("vkGetDeviceQueue", &abi::bridge<&g_get_device_queue>);
    imports::add("vkCreateSwapchainKHR", &abi::bridge<&g_create_swapchain>);
    imports::add("vkGetSwapchainImagesKHR", &abi::bridge<&g_get_swapchain_images>);
}

}  // namespace abr

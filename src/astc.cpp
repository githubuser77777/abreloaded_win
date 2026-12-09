// Native ASTC decoding for Unity's CPU fallback.
//
// Desktop Vulkan drivers (NVIDIA/AMD/Intel) do not expose ASTC formats, so Unity decodes
// every ASTC texture on the CPU with the astc-encoder library embedded in libunity, run
// as parallel jobs. Under emulation that dominates loading. The guest's
// astcenc_decompress_image() is redirected here to a native AVX2 build of the same
// library. Semantics are preserved: Unity's job workers call it cooperatively with their
// thread index, and the host context performs the same dynamic work split.
#include "bionic.h"

#include <astcenc.h>

#include <atomic>
#include <mutex>
#include <unordered_map>

namespace abr {

namespace {

// libunity.so as shipped with 4.8.27809 / 4.9.28163 (identical binaries).
constexpr u64 kDecompressImageRva = 0x14d2614;
constexpr u32 kPrologue[4] = {0xa9ba7bfd, 0xa9016ffc, 0xa90267fa, 0xa9035ff8};
// Offsets inside the guest astcenc_context (astcenc_config comes first).
constexpr u64 kCfgProfile = 0x0, kCfgFlags = 0x4, kCfgBlockX = 0x8, kCfgBlockY = 0xc, kCfgBlockZ = 0x10;
constexpr u64 kThreadCount = 0x68;
constexpr u64 kDecompressInitDone = 0xb0;  // ParallelManager::m_init_done, cleared by decompress_reset

struct HostCtx {
    astcenc_context* ctx = nullptr;
    u32 profile, flags, bx, by, bz, threads;
    std::mutex m;
};
std::mutex g_mutex;
std::unordered_map<u64, HostCtx*> g_ctxs;
std::atomic<u64> g_images{0};

HostCtx* host_ctx(u64 gctx) {
    u32 profile = *gptr<u32>(gctx + kCfgProfile), flags = *gptr<u32>(gctx + kCfgFlags);
    u32 bx = *gptr<u32>(gctx + kCfgBlockX), by = *gptr<u32>(gctx + kCfgBlockY), bz = *gptr<u32>(gctx + kCfgBlockZ);
    u32 threads = *gptr<u32>(gctx + kThreadCount);
    std::lock_guard lk(g_mutex);
    HostCtx*& hc = g_ctxs[gctx];
    if (hc && (hc->profile != profile || hc->flags != flags || hc->bx != bx || hc->by != by || hc->bz != bz ||
               hc->threads != threads)) {
        // The guest freed this context and allocated another one at the same address.
        astcenc_context_free(hc->ctx);
        delete hc;
        hc = nullptr;
    }
    if (!hc) {
        astcenc_config cfg;
        astcenc_error e = astcenc_config_init(static_cast<astcenc_profile>(profile), bx, by, bz, ASTCENC_PRE_FASTEST,
                                              flags | ASTCENC_FLG_DECOMPRESS_ONLY, &cfg);
        astcenc_context* ctx = nullptr;
        if (e == ASTCENC_SUCCESS) e = astcenc_context_alloc(&cfg, threads, &ctx, nullptr);
        if (e != ASTCENC_SUCCESS) {
            logf("[astc] host context %ux%ux%u profile %u failed: %s\n", bx, by, bz, profile, astcenc_get_error_string(e));
            return nullptr;
        }
        hc = new HostCtx{ctx, profile, flags, bx, by, bz, threads};
        ABR_TRACE("astc", "[astc] host context %ux%ux%u profile %u threads %u\n", bx, by, bz, profile, threads);
    }
    return hc;
}

// astcenc_error astcenc_decompress_image(astcenc_context*, const uint8_t* data, size_t data_len,
//                                        astcenc_image* image_out, const astcenc_swizzle*, unsigned thread_index)
void decompress_image(cpu::Regs& r, void*) {
    u64 gctx = r.x(0), data = r.x(1), len = r.x(2), img = r.x(3), swz = r.x(4);
    u32 thread_index = static_cast<u32>(r.x(5));
    HostCtx* hc = gctx ? host_ctx(gctx) : nullptr;
    if (!hc) {
        r.set_x(0, ASTCENC_ERR_BAD_CONTEXT);
        return;
    }
    if (thread_index >= hc->threads) {
        r.set_x(0, ASTCENC_ERR_BAD_PARAM);
        return;
    }
    {
        // A new image starts when the guest's decompress manager has been reset.
        std::lock_guard lk(hc->m);
        u8* init_done = gptr<u8>(gctx + kDecompressInitDone);
        if (hc->threads == 1 || *init_done == 0) {
            astcenc_decompress_reset(hc->ctx);
            *init_done = 1;
            u64 n = g_images++;
            const astcenc_image* gi = gptr<astcenc_image>(img);
            if (n < 4 || n % 500 == 0)
                ABR_TRACE("astc", "[astc] image #%llu %ux%u (%ux%u blocks, %llu bytes)\n", (unsigned long long)n,
                          gi->dim_x, gi->dim_y, hc->bx, hc->by, (unsigned long long)len);
        }
    }
    astcenc_image image = *gptr<astcenc_image>(img);  // same layout on both ABIs
    astcenc_swizzle swizzle = *gptr<astcenc_swizzle>(swz);
    astcenc_error e = astcenc_decompress_image(hc->ctx, gptr<uint8_t>(data), static_cast<size_t>(len), &image,
                                               &swizzle, thread_index);
    r.set_x(0, static_cast<u64>(e));
}

}  // namespace

void install_astc_hook(u64 unity_base) {
    u32* site = gptr<u32>(unity_base + kDecompressImageRva);
    for (int i = 0; i < 4; i++) {
        if (site[i] != kPrologue[i]) {
            logf("[astc] native ASTC decoding not installed: unexpected code at libunity+0x%llx\n",
                 (unsigned long long)kDecompressImageRva);
            return;
        }
    }
    u64 stub = cpu::svc_stub(cpu::register_svc("astcenc_decompress_image(host)", &decompress_image, nullptr));
    site[0] = 0x58000050;  // ldr x16, #8
    site[1] = 0xd61f0200;  // br x16
    *reinterpret_cast<u64*>(site + 2) = stub;
    cpu::invalidate(gaddr(site), 16);
    logf("[astc] ASTC textures are decoded natively (astc-encoder %s)\n", "5.7.1");
}

}  // namespace abr

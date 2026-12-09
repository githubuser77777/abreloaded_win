// Native replacements for hot guest routines found with --profile (guest attribution).
//
// Each hook verifies the first instructions of the guest function before overwriting its
// entry with a jump to an SVC stub, so a different libunity build is simply left alone.
// Only routines that do substantial work per call are worth redirecting: the guest -> host
// transition costs more than a short helper would.
#include "bionic.h"
#include "memory.h"

#include <lz4.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <vector>

namespace abr {

namespace {

constexpr u32 kLdrX16 = 0x58000050, kBrX16 = 0xd61f0200;

// Overwrites the guest function's first four instructions with a jump to an SVC stub.
// Returns a trampoline that still runs the original code (the four saved instructions,
// which must not be PC-relative, then a jump back), or 0 if the code did not match.
u64 redirect(u64 base, u64 rva, const u32 (&expect)[4], const char* name, cpu::SvcFn fn, void* user = nullptr) {
    u32* site = gptr<u32>(base + rva);
    for (int i = 0; i < 4; i++) {
        if (site[i] != expect[i]) {
            logf("[hot] %s not redirected: unexpected code at +0x%llx\n", name, (unsigned long long)rva);
            return 0;
        }
    }
    u32* tramp = static_cast<u32*>(mem::gmalloc(32));
    std::memcpy(tramp, site, 16);
    tramp[4] = kLdrX16;
    tramp[5] = kBrX16;
    *reinterpret_cast<u64*>(tramp + 6) = gaddr(site + 4);
    u64 stub = cpu::svc_stub(cpu::register_svc(name, fn, user));
    site[0] = kLdrX16;
    site[1] = kBrX16;
    *reinterpret_cast<u64*>(site + 2) = stub;
    cpu::invalidate(gaddr(site), 16);
    return gaddr(tramp);
}

// int LZ4_decompress_safe(const char* src, char* dst, int compressedSize, int dstCapacity)
// Unity decodes the LZ4 blocks of data.unity3d (and other LZ4 bundles) with it while loading.
std::atomic<u64> g_lz4_bytes{0};
void lz4_decompress_safe(cpu::Regs& r, void*) {
    int n = LZ4_decompress_safe(gptr<const char>(r.x(0)), gptr<char>(r.x(1)), static_cast<int>(r.x(2)),
                                static_cast<int>(r.x(3)));
    if (n > 0) g_lz4_bytes += static_cast<u64>(n);
    r.set_x(0, static_cast<u64>(static_cast<s64>(n)));
}

// IMA ADPCM block decoder used by FMOD when sounds are decompressed on load:
// int decode(const u8* src, s16* dst, u32 blocks, u32 block_bytes, int samples_per_block, int stride)
// Each block: s16 predictor, u8 step index, u8 reserved, then 4-bit codes (low nibble first).
// Output samples are written every `stride` s16 values; returns 0, or 0x13 for a bad index.
struct Adpcm {
    const s16* steps;    // libunity's 89-entry step table
    const s32* indices;  // libunity's 16-entry index adjustment table
    u64 original;        // trampoline to the guest implementation
    std::atomic<int> verify_left{16};
    std::atomic<bool> trusted{true};
};
Adpcm g_adpcm;

int adpcm_decode(const u8* src, s16* dst, u32 blocks, u32 block_bytes, s32 spb, s64 stride) {
    for (u32 b = 0; b < blocks; b++, src += block_bytes) {
        u32 hdr;
        std::memcpy(&hdr, src, 4);
        int index = (hdr >> 16) & 0xff;
        if (index > 88) return 0x13;
        int prev = static_cast<s16>(hdr);
        dst[0] = static_cast<s16>(hdr);
        const int nibbles = spb > 1 ? spb - 1 : 0;
        for (int i = 0; i < nibbles; i++) {
            int nib = (src[4 + i / 2] >> ((i & 1) * 4)) & 15;
            int step = g_adpcm.steps[index];
            int diff = step >> 3;
            if (nib & 4) diff += step;
            if (nib & 2) diff += step >> 1;
            if (nib & 1) diff += step >> 2;
            if (nib & 8) diff = -diff;
            int v = prev + diff;
            if (v > 32767) v = 32767;
            if (v < -32768) v = -32768;
            prev = v;
            dst[(i + 1) * stride] = static_cast<s16>(v);
            index = std::clamp(index + g_adpcm.indices[nib], 0, 88);
        }
        dst += static_cast<s64>(spb > 0 ? spb : 1) * stride;
    }
    return 0;
}

void adpcm_hook(cpu::Regs& r, void*) {
    u64 a[6];
    for (int i = 0; i < 6; i++) a[i] = r.x(i);
    const s32 spb = static_cast<s32>(a[4]), stride = static_cast<s32>(a[5]);
    const u32 blocks = static_cast<u32>(a[2]);
    if (!g_adpcm.trusted.load() || spb < 1 || stride < 1) {
        r.set_x(0, cpu::call(g_adpcm.original, {a[0], a[1], a[2], a[3], a[4], a[5]}));
        return;
    }
    if (g_adpcm.verify_left.load() > 0 && g_adpcm.verify_left-- > 0) {
        // Cross-check the native decoder against the game's own on the first calls.
        size_t n = (static_cast<size_t>(blocks) * spb - 1) * stride + 1;  // through the last sample written
        if (blocks == 0) n = 0;
        s16* out = gptr<s16>(a[1]);
        std::vector<s16> before(out, out + n), guest;
        u64 rg = cpu::call(g_adpcm.original, {a[0], a[1], a[2], a[3], a[4], a[5]});
        guest.assign(out, out + n);
        std::memcpy(out, before.data(), n * 2);
        int rn = adpcm_decode(gptr<u8>(a[0]), out, blocks, static_cast<u32>(a[3]), spb, stride);
        if (static_cast<int>(rg) != rn || std::memcmp(out, guest.data(), n * 2) != 0) {
            logf("[hot] native IMA ADPCM decoder disagrees with the game's; using the original\n");
            g_adpcm.trusted = false;
            std::memcpy(out, guest.data(), n * 2);
            r.set_x(0, rg);
            return;
        }
        r.set_x(0, static_cast<u64>(rn));
        static std::atomic<int> verified{0};
        if (++verified == 16) logf("[hot] native IMA ADPCM decoder matched the game's on 16 calls\n");
        return;
    }
    r.set_x(0, static_cast<u64>(adpcm_decode(gptr<u8>(a[0]), gptr<s16>(a[1]), blocks, static_cast<u32>(a[3]), spb, stride)));
}

}  // namespace

void install_hotpath_hooks(u64 unity_base) {
    // libunity.so shared by 4.8.27809 and 4.9.28163.
    constexpr u32 kLz4[4] = {0x12800008, 0xb4002c20, 0x37f82c03, 0x34002b43};
    if (redirect(unity_base, 0x14d6f48, kLz4, "LZ4_decompress_safe(host)", &lz4_decompress_safe))
        logf("[hot] LZ4 decompression runs natively\n");
    constexpr u32 kAdpcm[4] = {0xd10243ff, 0xa9036ffc, 0xa90467fa, 0xa9055ff8};
    g_adpcm.steps = gptr<s16>(unity_base + 0x350fac);
    g_adpcm.indices = gptr<s32>(unity_base + 0x351060);
    if (g_adpcm.steps[0] == 7 && g_adpcm.steps[88] == 32767 && g_adpcm.indices[4] == 2 &&
        (g_adpcm.original = redirect(unity_base, 0x18e4acc, kAdpcm, "ima_adpcm_decode(host)", &adpcm_hook)))
        logf("[hot] IMA ADPCM decoding runs natively (verified against the game's decoder on first use)\n");
}

}  // namespace abr

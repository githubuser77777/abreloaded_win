// Launcher window shown when the executable starts without command-line arguments.
// It replaces the CLI flags with a few options and returns the equivalent argument list.
//
// The header artwork (title-screen background and the game logo) is read at runtime from
// the user's own data.unity3d: the splash-screen sprite atlas is located in the UnityFS
// bundle, its LZ4 blocks are decompressed and the ASTC data decoded with astc-encoder.
// Nothing from the game is stored in this repository; without the files the header falls
// back to a plain gradient.
#include "apk.h"
#include "common.h"

#include <windows.h>
#include <commctrl.h>
#include <dwmapi.h>
#include <uxtheme.h>
#include <shobjidl.h>
#include <shlwapi.h>
#include <windowsx.h>

#include <algorithm>
namespace Gdiplus {
using std::max;
using std::min;
}  // namespace Gdiplus
#include <gdiplus.h>

#include <astcenc.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace abr {
std::wstring widen(const std::string& s);
std::string narrow_w(const std::wstring& w);
}  // namespace abr

namespace abr::launcher {

namespace {

// ---- artwork extraction ---------------------------------------------------------------------
// Angry Birds Reloaded 4.8/4.9: "AtlasSplashScreen", 2048x4096 ASTC 4x4, stored at the start
// of the second texture in sharedassets0.assets.resS. Rows below are top-down.
constexpr char kAtlasNode[] = "sharedassets0.assets.resS";
constexpr u64 kAtlasOffset = 4194304, kAtlasSize = 8388608;
constexpr int kAtlasW = 2048, kAtlasH = 4096;
constexpr int kLogoTop = 1234, kLogoBottom = 1847;  // "Angry Birds" + "Reloaded"
constexpr int kBgTop = 2937, kBgBottom = 4095;      // title-screen background

struct Image {
    int w = 0, h = 0;
    std::vector<u32> px;  // BGRA, straight alpha
};

u32 be32(const u8* p) { return (u32(p[0]) << 24) | (u32(p[1]) << 16) | (u32(p[2]) << 8) | p[3]; }
u64 be64(const u8* p) { return (u64(be32(p)) << 32) | be32(p + 4); }

bool lz4_block(const u8* src, size_t n, u8* dst, size_t cap) {
    size_t ip = 0, op = 0;
    while (ip < n) {
        u8 token = src[ip++];
        size_t lit = token >> 4;
        if (lit == 15)
            for (u8 b = 255; b == 255 && ip < n;) lit += (b = src[ip++]);
        if (ip + lit > n || op + lit > cap) return false;
        std::memcpy(dst + op, src + ip, lit);
        ip += lit;
        op += lit;
        if (ip >= n) break;  // last sequence has no match
        if (ip + 2 > n) return false;
        size_t off = src[ip] | (src[ip + 1] << 8);
        ip += 2;
        size_t len = (token & 15) + 4;
        if ((token & 15) == 15)
            for (u8 b = 255; b == 255 && ip < n;) len += (b = src[ip++]);
        if (off == 0 || off > op || op + len > cap) return false;
        for (size_t i = 0; i < len; i++, op++) dst[op] = dst[op - off];
    }
    return op == cap;
}

// Reads [offset, offset+size) of a named node from a UnityFS bundle stored at
// [base, base+length) of `path` (length 0: the whole file), e.g. uncompressed inside an APK.
bool read_bundle_node(const std::wstring& path, u64 base, u64 length, const char* node, u64 offset, u64 size,
                      std::vector<u8>& out) {
    FILE* f = _wfopen(path.c_str(), L"rb");
    if (!f) return false;
    std::unique_ptr<FILE, int (*)(FILE*)> guard(f, &std::fclose);
    u8 hdr[256];
    _fseeki64(f, static_cast<s64>(base), SEEK_SET);
    size_t got = std::fread(hdr, 1, sizeof hdr, f);
    if (got < 64 || std::memcmp(hdr, "UnityFS", 8) != 0) return false;
    size_t pos = 8;
    u32 version = be32(hdr + pos);
    pos += 4;
    for (int i = 0; i < 2; i++) pos += std::strlen(reinterpret_cast<char*>(hdr + pos)) + 1;  // unity versions
    if (pos + 20 > got) return false;
    u32 csz = be32(hdr + pos + 8), usz = be32(hdr + pos + 12), flags = be32(hdr + pos + 16);
    pos += 20;
    if (version >= 7) pos = (pos + 15) & ~size_t(15);
    _fseeki64(f, 0, SEEK_END);
    s64 total = length ? static_cast<s64>(length) : _ftelli64(f);
    s64 info_off = (flags & 0x80) ? total - csz : static_cast<s64>(pos);
    std::vector<u8> cinfo(csz), info(usz);
    _fseeki64(f, static_cast<s64>(base) + info_off, SEEK_SET);
    if (std::fread(cinfo.data(), 1, csz, f) != csz) return false;
    switch (flags & 0x3f) {
    case 0: info = cinfo; break;
    case 2:
    case 3:
        if (!lz4_block(cinfo.data(), csz, info.data(), usz)) return false;
        break;
    default: return false;
    }
    s64 data_off = (flags & 0x80) ? static_cast<s64>(pos) : info_off + csz;
    if (flags & 0x200) data_off = (data_off + 15) & ~s64(15);

    struct Block {
        u32 usize, csize;
        u16 flags;
    };
    size_t q = 16;
    if (q + 4 > info.size()) return false;
    u32 nblocks = be32(&info[q]);
    q += 4;
    std::vector<Block> blocks(nblocks);
    for (auto& b : blocks) {
        if (q + 10 > info.size()) return false;
        b = {be32(&info[q]), be32(&info[q + 4]), static_cast<u16>((info[q + 8] << 8) | info[q + 9])};
        q += 10;
    }
    u32 nnodes = be32(&info[q]);
    q += 4;
    u64 start = ~0ull;
    for (u32 i = 0; i < nnodes && q + 20 < info.size(); i++) {
        u64 off = be64(&info[q]), sz = be64(&info[q + 8]);
        q += 20;
        const char* name = reinterpret_cast<const char*>(&info[q]);
        q += std::strlen(name) + 1;
        if (std::strcmp(name, node) == 0 && offset + size <= sz) start = off + offset;
    }
    if (start == ~0ull) return false;

    out.assign(size, 0);
    u64 uoff = 0;
    s64 coff = data_off;
    std::vector<u8> cbuf, ubuf;
    for (const Block& b : blocks) {
        u64 lo = std::max(uoff, start), hi = std::min(uoff + b.usize, start + size);
        if (lo < hi) {
            cbuf.resize(b.csize);
            ubuf.resize(b.usize);
            _fseeki64(f, static_cast<s64>(base) + coff, SEEK_SET);
            if (std::fread(cbuf.data(), 1, b.csize, f) != b.csize) return false;
            if ((b.flags & 0x3f) == 0) ubuf = cbuf;
            else if (!lz4_block(cbuf.data(), b.csize, ubuf.data(), b.usize)) return false;
            std::memcpy(out.data() + (lo - start), ubuf.data() + (lo - uoff), hi - lo);
        }
        uoff += b.usize;
        coff += b.csize;
        if (uoff >= start + size) break;
    }
    return true;
}

// Decodes top-down rows [top, bottom] of the atlas (Unity stores textures bottom-up).
Image decode_rows(const std::vector<u8>& astc, int top, int bottom) {
    Image img;
    int data_lo = kAtlasH - 1 - bottom, data_hi = kAtlasH - 1 - top;  // inclusive, bottom-up
    int brow_lo = data_lo / 4, brow_hi = data_hi / 4;
    const int bw = kAtlasW / 4, rows = (brow_hi - brow_lo + 1) * 4;
    astcenc_config cfg;
    astcenc_context* ctx = nullptr;
    if (astcenc_config_init(ASTCENC_PRF_LDR_SRGB, 4, 4, 1, ASTCENC_PRE_FASTEST, ASTCENC_FLG_DECOMPRESS_ONLY, &cfg) !=
            ASTCENC_SUCCESS ||
        astcenc_context_alloc(&cfg, 1, &ctx, nullptr) != ASTCENC_SUCCESS)
        return img;
    std::vector<u8> rgba(static_cast<size_t>(kAtlasW) * rows * 4);
    void* slices[] = {rgba.data()};
    astcenc_image out{static_cast<unsigned>(kAtlasW), static_cast<unsigned>(rows), 1, ASTCENC_TYPE_U8, slices};
    astcenc_swizzle swz{ASTCENC_SWZ_R, ASTCENC_SWZ_G, ASTCENC_SWZ_B, ASTCENC_SWZ_A};
    const u8* src = astc.data() + static_cast<size_t>(brow_lo) * bw * 16;
    astcenc_error e = astcenc_decompress_image(ctx, src, static_cast<size_t>(brow_hi - brow_lo + 1) * bw * 16, &out, &swz, 0);
    astcenc_context_free(ctx);
    if (e != ASTCENC_SUCCESS) return img;
    img.w = kAtlasW;
    img.h = bottom - top + 1;
    img.px.resize(static_cast<size_t>(img.w) * img.h);
    for (int y = 0; y < img.h; y++) {
        int data_row = kAtlasH - 1 - (top + y) - brow_lo * 4;
        const u8* s = rgba.data() + static_cast<size_t>(data_row) * kAtlasW * 4;
        for (int x = 0; x < img.w; x++, s += 4)
            img.px[static_cast<size_t>(y) * img.w + x] = (u32(s[3]) << 24) | (u32(s[0]) << 16) | (u32(s[1]) << 8) | s[2];
    }
    return img;
}

// `game` is an extracted folder or an .apk (whose data.unity3d is stored uncompressed).
bool load_artwork(const std::wstring& game, bool is_apk, Image& bg, Image& logo) {
    std::vector<u8> astc;
    if (is_apk) {
        std::vector<apk::Entry> entries;
        std::string err;
        if (!apk::list(game, entries, err)) return false;
        const apk::Entry* e = apk::find(entries, "assets/bin/Data/data.unity3d");
        if (!e || e->method != 0 ||
            !read_bundle_node(game, e->data_offset, e->usize, kAtlasNode, kAtlasOffset, kAtlasSize, astc))
            return false;
    } else if (!read_bundle_node(game + L"\\assets\\bin\\Data\\data.unity3d", 0, 0, kAtlasNode, kAtlasOffset, kAtlasSize,
                                 astc)) {
        return false;
    }
    bg = decode_rows(astc, kBgTop, kBgBottom);
    logo = decode_rows(astc, kLogoTop, kLogoBottom);
    return bg.w && logo.w;
}

std::unique_ptr<Gdiplus::Bitmap> to_bitmap(const Image& img) {
    if (!img.w) return nullptr;
    auto bmp = std::make_unique<Gdiplus::Bitmap>(img.w, img.h, PixelFormat32bppARGB);
    Gdiplus::BitmapData bd;
    Gdiplus::Rect r(0, 0, img.w, img.h);
    if (bmp->LockBits(&r, Gdiplus::ImageLockModeWrite, PixelFormat32bppARGB, &bd) != Gdiplus::Ok) return nullptr;
    for (int y = 0; y < img.h; y++)
        std::memcpy(static_cast<u8*>(bd.Scan0) + static_cast<size_t>(y) * bd.Stride, &img.px[static_cast<size_t>(y) * img.w],
                    static_cast<size_t>(img.w) * 4);
    bmp->UnlockBits(&bd);
    return bmp;
}

// ---- settings -------------------------------------------------------------------------------
struct Settings {
    std::wstring game_dir;
    int resolution = 0;  // index into kResolutions
    bool fullscreen = false;
    int fps = 1;  // index into kFps
    bool vsync = true;
    bool accurate = false;
    bool dark = false;
};

// Windows' app theme (Settings > Personalization > Colors), used until the user picks one.
bool system_prefers_dark() {
    DWORD v = 1, n = sizeof v;
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                     L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &v, &n) != ERROR_SUCCESS)
        return false;
    return v == 0;
}
const struct {
    int w, h;
    const wchar_t* label;
} kResolutions[] = {{1280, 720, L"1280 \u00d7 720"},
                    {1600, 900, L"1600 \u00d7 900"},
                    {1920, 1080, L"1920 \u00d7 1080"},
                    {2560, 1440, L"2560 \u00d7 1440"},
                    {3840, 2160, L"3840 \u00d7 2160"}};
const struct {
    int fps;
    const wchar_t* label;
} kFps[] = {{30, L"30 fps"},   {60, L"60 fps"},   {90, L"90 fps"},   {120, L"120 fps"},
            {144, L"144 fps"}, {165, L"165 fps"}, {240, L"240 fps"}, {0, L"Unlimited"}};

std::wstring ini_path(const std::wstring& data_dir) { return data_dir + L"\\launcher.ini"; }

Settings load_settings(const std::wstring& ini) {
    Settings s;
    wchar_t buf[MAX_PATH * 2];
    GetPrivateProfileStringW(L"launcher", L"GameDir", L"", buf, static_cast<DWORD>(std::size(buf)), ini.c_str());
    s.game_dir = buf;
    s.resolution = std::clamp<int>(GetPrivateProfileIntW(L"launcher", L"Resolution", 0, ini.c_str()), 0,
                                   static_cast<int>(std::size(kResolutions)) - 1);
    s.fullscreen = GetPrivateProfileIntW(L"launcher", L"Fullscreen", 0, ini.c_str()) != 0;
    s.fps = std::clamp<int>(GetPrivateProfileIntW(L"launcher", L"FrameRate", 1, ini.c_str()), 0,
                            static_cast<int>(std::size(kFps)) - 1);
    s.vsync = GetPrivateProfileIntW(L"launcher", L"VSync", 1, ini.c_str()) != 0;
    s.accurate = GetPrivateProfileIntW(L"launcher", L"AccurateCpu", 0, ini.c_str()) != 0;
    int dark = static_cast<int>(GetPrivateProfileIntW(L"launcher", L"DarkMode", 2, ini.c_str()));
    s.dark = dark == 2 ? system_prefers_dark() : dark != 0;
    return s;
}

void save_settings(const std::wstring& ini, const Settings& s) {
    auto put = [&](const wchar_t* k, const std::wstring& v) { WritePrivateProfileStringW(L"launcher", k, v.c_str(), ini.c_str()); };
    put(L"GameDir", s.game_dir);
    put(L"Resolution", std::to_wstring(s.resolution));
    put(L"Fullscreen", s.fullscreen ? L"1" : L"0");
    put(L"FrameRate", std::to_wstring(s.fps));
    put(L"VSync", s.vsync ? L"1" : L"0");
    put(L"AccurateCpu", s.accurate ? L"1" : L"0");
    put(L"DarkMode", s.dark ? L"1" : L"0");
    WritePrivateProfileStringW(nullptr, nullptr, nullptr, ini.c_str());  // flush the profile cache
}

bool is_game_dir(const std::wstring& d) {
    return !d.empty() && GetFileAttributesW((d + L"\\lib\\arm64-v8a\\libunity.so").c_str()) != INVALID_FILE_ATTRIBUTES &&
           GetFileAttributesW((d + L"\\assets\\bin\\Data\\data.unity3d").c_str()) != INVALID_FILE_ATTRIBUTES;
}

// What the "Game" field points at: an extracted folder or an .apk file.
struct Source {
    bool is_apk = false, ok = false, unpacked = false;
    u64 unpack_bytes = 0;
    std::wstring error;
};

Source probe(const std::wstring& path, const std::wstring& data_dir) {
    Source s;
    if (path.empty()) return s;
    if (apk::is_apk_path(path)) {
        s.is_apk = true;
        apk::Info info;
        std::string err;
        s.ok = apk::check(path, info, err);
        s.unpack_bytes = info.unpacked_bytes;
        s.unpacked = s.ok && apk::is_unpacked(data_dir, path);
        if (!s.ok) s.error = widen(err);
        return s;
    }
    s.ok = is_game_dir(path);
    if (!s.ok) s.error = L"lib\\arm64-v8a\\libunity.so or assets\\bin\\Data not found here";
    return s;
}

// ---- window ---------------------------------------------------------------------------------
enum : int { IdGameDir = 100, IdBrowse, IdResolution, IdFullscreen, IdFps, IdVsync, IdAccurate, IdStart, IdTheme };
enum : int { IdPickApk = 200, IdPickFolder };
enum : UINT { WmUnpackProgress = WM_APP + 1, WmUnpackDone };

constexpr int kClientW = 520, kClientH = 596, kHeaderH = 190, kMargin = 22;

struct Palette {
    COLORREF body, label, muted, ok, err, field, field_text, toggle_off;
};
const Palette kLight{RGB(255, 255, 255), RGB(60, 66, 76),    RGB(120, 126, 136), RGB(46, 140, 54),
                     RGB(196, 48, 48),   RGB(255, 255, 255), RGB(24, 24, 28),    RGB(196, 200, 206)};
const Palette kDark{RGB(30, 32, 36),     RGB(226, 230, 236), RGB(150, 156, 166), RGB(104, 204, 112),
                    RGB(240, 110, 110),  RGB(44, 47, 53),    RGB(236, 238, 242), RGB(84, 88, 96)};

// Checkboxes are drawn without text (themed checkboxes ignore text colours); their
// labels are painted by the window and clicking them toggles the box.
struct CheckLabel {
    HWND box;
    int x, y;  // DIPs
    const wchar_t* text;
};

struct State {
    Settings s;
    std::wstring data_dir;
    std::unique_ptr<Gdiplus::Bitmap> bg, logo, icon;
    std::wstring art_for;  // game dir the artwork was loaded from
    HWND hwnd = nullptr, edit = nullptr, browse = nullptr, res = nullptr, full = nullptr, fps = nullptr, vsync = nullptr,
         accurate = nullptr, start = nullptr, theme = nullptr;
    HFONT font = nullptr, bold = nullptr, big = nullptr;
    HBRUSH body_brush = nullptr, field_brush = nullptr;
    std::vector<CheckLabel> labels;
    UINT dpi = 96;
    bool hover = false, started = false, valid = false;
    Source src;
    // APK unpacking (runs on a worker thread when START is pressed for a not-yet-unpacked APK).
    std::thread unpacker;
    std::atomic<bool> cancel{false};
    bool unpacking = false;
    int unpack_permille = 0;
    std::wstring unpacked_dir, unpack_error;
};
State* g = nullptr;

const Palette& pal() { return g->s.dark ? kDark : kLight; }

int S(int v) { return MulDiv(v, static_cast<int>(g->dpi), 96); }

void refresh_artwork() {
    if (g->art_for == g->s.game_dir) return;
    g->art_for = g->s.game_dir;
    g->bg.reset();
    g->logo.reset();
    g->icon.reset();
    if (!g->src.ok) return;
    Image bg, logo;
    if (load_artwork(g->s.game_dir, g->src.is_apk, bg, logo)) {
        g->bg = to_bitmap(bg);
        g->logo = to_bitmap(logo);
    }
    if (g->src.is_apk) {
        std::vector<u8> png;
        if (apk::read_entry(g->s.game_dir, "res/mipmap-xxxhdpi-v4/app_icon.png", png)) {
            if (IStream* stream = SHCreateMemStream(png.data(), static_cast<UINT>(png.size()))) {
                std::unique_ptr<Gdiplus::Bitmap> tmp(Gdiplus::Bitmap::FromStream(stream));
                if (tmp && tmp->GetLastStatus() == Gdiplus::Ok)  // copy so the stream can be released
                    g->icon.reset(tmp->Clone(0, 0, tmp->GetWidth(), tmp->GetHeight(), PixelFormat32bppARGB));
                tmp.reset();
                stream->Release();
            }
        }
    } else {
        g->icon.reset(Gdiplus::Bitmap::FromFile((g->s.game_dir + L"\\res\\mipmap-xxxhdpi-v4\\app_icon.png").c_str()));
    }
    if (g->icon && g->icon->GetLastStatus() == Gdiplus::Ok) {
        HICON hi = nullptr;
        if (g->icon->GetHICON(&hi) == Gdiplus::Ok) {
            SendMessageW(g->hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(hi));
            SendMessageW(g->hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(hi));
        }
    }
}

void update_state() {
    wchar_t buf[MAX_PATH * 2];
    GetWindowTextW(g->edit, buf, static_cast<int>(std::size(buf)));
    g->s.game_dir = buf;
    while (!g->s.game_dir.empty() && (g->s.game_dir.back() == L'\\' || g->s.game_dir.back() == L'/')) g->s.game_dir.pop_back();
    if (g->s.game_dir.size() >= 2 && g->s.game_dir.front() == L'"' && g->s.game_dir.back() == L'"')  // pasted "Copy as path"
        g->s.game_dir = g->s.game_dir.substr(1, g->s.game_dir.size() - 2);
    g->src = probe(g->s.game_dir, g->data_dir);
    g->valid = g->src.ok;
    g->unpacked_dir.clear();
    EnableWindow(g->start, g->valid && !g->unpacking);
    EnableWindow(g->res, !g->s.fullscreen);
    refresh_artwork();
    InvalidateRect(g->hwnd, nullptr, FALSE);
}

HFONT make_font(int pt, int weight) {
    return CreateFontW(-MulDiv(pt, static_cast<int>(g->dpi), 72), 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, 0, 0,
                       CLEARTYPE_QUALITY, 0, L"Segoe UI");
}

void layout() {
    if (g->font) DeleteObject(g->font), DeleteObject(g->bold), DeleteObject(g->big);
    g->font = make_font(10, FW_NORMAL);
    g->bold = make_font(10, FW_SEMIBOLD);
    g->big = make_font(17, FW_BOLD);
    const int x = kMargin, w = kClientW - 2 * kMargin, ch = 28;
    auto place = [](HWND h, int x, int y, int w, int hh) {
        SetWindowPos(h, nullptr, S(x), S(y), S(w), S(hh), SWP_NOZORDER | SWP_NOACTIVATE);
        SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(g->font), TRUE);
    };
    place(g->edit, x, 232, w - 104, ch);
    place(g->browse, x + w - 96, 232, 96, ch);
    place(g->res, x, 312, 220, 300);
    place(g->full, x + 240, 316, 20, 20);
    place(g->fps, x, 376, 220, 300);
    place(g->vsync, x + 240, 380, 20, 20);
    place(g->accurate, x, 440, 20, 20);
    g->labels = {{g->full, x + 264, 316, L"Fullscreen"},
                 {g->vsync, x + 264, 380, L"VSync (no tearing)"},
                 {g->accurate, x + 24, 440, L"Accurate CPU mode (slower, for troubleshooting)"}};
    SetWindowPos(g->start, nullptr, S(x), S(476), S(w), S(60), SWP_NOZORDER | SWP_NOACTIVATE);
    SetWindowPos(g->theme, nullptr, S(kClientW - kMargin - 132), S(552), S(132), S(30), SWP_NOZORDER | SWP_NOACTIVATE);
    RECT rc{0, 0, S(kClientW), S(kClientH)};
    AdjustWindowRectExForDpi(&rc, GetWindowLongW(g->hwnd, GWL_STYLE), FALSE, 0, g->dpi);
    SetWindowPos(g->hwnd, nullptr, 0, 0, rc.right - rc.left, rc.bottom - rc.top, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
}

RECT label_rect(const CheckLabel& l) {
    HDC dc = GetDC(g->hwnd);
    HGDIOBJ old = SelectObject(dc, g->font);
    SIZE sz{};
    GetTextExtentPoint32W(dc, l.text, static_cast<int>(wcslen(l.text)), &sz);
    SelectObject(dc, old);
    ReleaseDC(g->hwnd, dc);
    return {S(l.x), S(l.y) + (S(20) - sz.cy) / 2, S(l.x) + sz.cx, S(l.y) + (S(20) + sz.cy) / 2};
}

void apply_theme() {
    const bool dark = g->s.dark;
    const Palette& p = pal();
    if (g->body_brush) DeleteObject(g->body_brush), DeleteObject(g->field_brush);
    g->body_brush = CreateSolidBrush(p.body);
    g->field_brush = CreateSolidBrush(p.field);
    BOOL dwm_dark = dark;
    DwmSetWindowAttribute(g->hwnd, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dwm_dark, sizeof dwm_dark);
    for (HWND h : {g->browse, g->full, g->vsync, g->accurate}) SetWindowTheme(h, dark ? L"DarkMode_Explorer" : nullptr, nullptr);
    for (HWND h : {g->edit, g->res, g->fps}) SetWindowTheme(h, dark ? L"DarkMode_CFD" : nullptr, nullptr);
    SetWindowPos(g->hwnd, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    RedrawWindow(g->hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_FRAME | RDW_ALLCHILDREN);
}

void draw_header(Gdiplus::Graphics& gr, int w, int h) {
    using namespace Gdiplus;
    gr.SetInterpolationMode(InterpolationModeHighQualityBicubic);
    gr.SetPixelOffsetMode(PixelOffsetModeHighQuality);
    if (g->bg) {
        // Scale to cover the header, anchored a little above the middle of the scene.
        float bw = static_cast<float>(g->bg->GetWidth()), bh = static_cast<float>(g->bg->GetHeight());
        float scale = std::max(w / bw, h / bh);
        float sw = w / scale, sh = h / scale;
        gr.DrawImage(g->bg.get(), RectF(0, 0, static_cast<REAL>(w), static_cast<REAL>(h)), (bw - sw) / 2, (bh - sh) * 0.35f,
                     sw, sh, UnitPixel);
    } else {
        LinearGradientBrush sky(Point(0, 0), Point(0, h), Color(255, 64, 156, 230), Color(255, 22, 72, 140));
        gr.FillRectangle(&sky, 0, 0, w, h);
    }
    LinearGradientBrush shade(Point(0, h / 2), Point(0, h + 1), Color(0, 0, 0, 0), Color(110, 0, 0, 0));
    gr.FillRectangle(&shade, 0, h / 2, w, h - h / 2);
    if (g->logo) {
        float lw = static_cast<float>(g->logo->GetWidth()), lh = static_cast<float>(g->logo->GetHeight());
        float tw = w * 0.84f, th = tw * lh / lw;
        if (th > h * 0.8f) th = h * 0.8f, tw = th * lw / lh;
        gr.DrawImage(g->logo.get(), RectF((w - tw) / 2, (h - th) / 2, tw, th));
    } else {
        FontFamily ff(L"Segoe UI");
        Font f(&ff, static_cast<REAL>(S(30)), FontStyleBold, UnitPixel);
        SolidBrush white(Color(255, 255, 255, 255));
        StringFormat sf;
        sf.SetAlignment(StringAlignmentCenter);
        sf.SetLineAlignment(StringAlignmentCenter);
        gr.DrawString(L"Angry Birds Reloaded", -1, &f, RectF(0, 0, static_cast<REAL>(w), static_cast<REAL>(h)), &sf, &white);
    }
}

void paint(HDC dc) {
    const Palette& p = pal();
    RECT rc;
    GetClientRect(g->hwnd, &rc);
    HDC mem = CreateCompatibleDC(dc);
    HBITMAP bmp = CreateCompatibleBitmap(dc, rc.right, rc.bottom);
    HGDIOBJ old = SelectObject(mem, bmp);
    FillRect(mem, &rc, g->body_brush);
    {
        Gdiplus::Graphics gr(mem);
        draw_header(gr, rc.right, S(kHeaderH));
    }
    SetBkMode(mem, TRANSPARENT);
    auto text = [&](int x, int y, const wchar_t* t, HFONT f, COLORREF c) {
        SelectObject(mem, f);
        SetTextColor(mem, c);
        TextOutW(mem, S(x), S(y), t, static_cast<int>(wcslen(t)));
    };
    text(kMargin, 208, L"Game (APK file or extracted folder)", g->bold, p.label);
    if (g->unpacking) {
        wchar_t buf[160];
        std::swprintf(buf, 160, L"Unpacking the APK (first start only)\u2026 %d%%", g->unpack_permille / 10);
        text(kMargin, 264, buf, g->font, p.muted);
    } else if (!g->unpack_error.empty()) {
        text(kMargin, 264, (L"\u2716 Unpacking failed: " + g->unpack_error).c_str(), g->font, p.err);
    } else if (g->s.game_dir.empty()) {
        text(kMargin, 264, L"Choose the game's .apk, or a folder you extracted it to.", g->font, p.muted);
    } else if (g->valid && g->src.is_apk && !g->src.unpacked) {
        wchar_t buf[160];
        std::swprintf(buf, 160, L"\u2714 APK found (unpacks once on first start, %.1f GB)", g->src.unpack_bytes / 1e9);
        text(kMargin, 264, buf, g->font, p.ok);
    } else if (g->valid) {
        text(kMargin, 264, g->src.is_apk ? L"\u2714 APK ready" : L"\u2714 Game files found", g->font, p.ok);
    } else {
        text(kMargin, 264, (L"\u2716 " + g->src.error).c_str(), g->font, p.err);
    }
    text(kMargin, 290, L"Window size", g->bold, p.label);
    text(kMargin, 354, L"Frame rate", g->bold, p.label);
    text(kMargin, 416, L"Emulation", g->bold, p.label);
    for (const CheckLabel& l : g->labels) {
        RECT r = label_rect(l);
        SelectObject(mem, g->font);
        SetTextColor(mem, IsWindowEnabled(l.box) ? p.label : p.muted);
        TextOutW(mem, r.left, r.top, l.text, static_cast<int>(wcslen(l.text)));
    }
    BitBlt(dc, 0, 0, rc.right, rc.bottom, mem, 0, 0, SRCCOPY);
    SelectObject(mem, old);
    DeleteObject(bmp);
    DeleteDC(mem);
}

// Bottom-right "Dark mode" switch.
void draw_theme_toggle(const DRAWITEMSTRUCT* di) {
    using namespace Gdiplus;
    const Palette& p = pal();
    const RECT& r = di->rcItem;
    int w = r.right - r.left, h = r.bottom - r.top;
    HDC mem = CreateCompatibleDC(di->hDC);
    HBITMAP bmp = CreateCompatibleBitmap(di->hDC, w, h);
    HGDIOBJ old = SelectObject(mem, bmp);
    RECT all{0, 0, w, h};
    FillRect(mem, &all, g->body_brush);
    const int sw = S(36), sh = S(20), sx = w - sw - S(2), sy = (h - sh) / 2;
    {
        Graphics gr(mem);
        gr.SetSmoothingMode(SmoothingModeAntiAlias);
        GraphicsPath pill;
        REAL d = static_cast<REAL>(sh);
        pill.AddArc(static_cast<REAL>(sx), static_cast<REAL>(sy), d, d, 90, 180);
        pill.AddArc(static_cast<REAL>(sx + sw) - d, static_cast<REAL>(sy), d, d, 270, 180);
        pill.CloseFigure();
        Color track = g->s.dark ? Color(255, 76, 140, 230) : Color(255, GetRValue(p.toggle_off), GetGValue(p.toggle_off), GetBValue(p.toggle_off));
        SolidBrush tb(track);
        gr.FillPath(&tb, &pill);
        REAL k = d - S(6);
        REAL kx = g->s.dark ? static_cast<REAL>(sx + sw - S(3)) - k : static_cast<REAL>(sx + S(3));
        SolidBrush knob(Color(255, 255, 255, 255));
        gr.FillEllipse(&knob, kx, static_cast<REAL>(sy + S(3)), k, k);
    }
    SetBkMode(mem, TRANSPARENT);
    SelectObject(mem, g->font);
    SetTextColor(mem, p.label);
    RECT tr{0, 0, sx - S(8), h};
    DrawTextW(mem, L"Dark mode", -1, &tr, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
    if (di->itemState & ODS_FOCUS) {
        RECT fr{0, 0, w, h};
        DrawFocusRect(mem, &fr);
    }
    BitBlt(di->hDC, r.left, r.top, w, h, mem, 0, 0, SRCCOPY);
    SelectObject(mem, old);
    DeleteObject(bmp);
    DeleteDC(mem);
}

void draw_start(const DRAWITEMSTRUCT* di) {
    using namespace Gdiplus;
    const RECT& r = di->rcItem;
    int w = r.right - r.left, h = r.bottom - r.top;
    HDC mem = CreateCompatibleDC(di->hDC);
    HBITMAP bmp = CreateCompatibleBitmap(di->hDC, w, h);
    HGDIOBJ old = SelectObject(mem, bmp);
    {
        Graphics gr(mem);
        gr.SetSmoothingMode(SmoothingModeAntiAlias);
        const COLORREF body = pal().body;
        SolidBrush bgb(Color(255, GetRValue(body), GetGValue(body), GetBValue(body)));
        gr.FillRectangle(&bgb, 0, 0, w, h);
        bool enabled = !(di->itemState & ODS_DISABLED), pressed = (di->itemState & ODS_SELECTED) != 0;
        Color top = !enabled ? Color(255, 182, 190, 182) : pressed ? Color(255, 62, 150, 34) : g->hover ? Color(255, 120, 214, 72) : Color(255, 98, 200, 56);
        Color bottom = !enabled ? Color(255, 160, 168, 160) : pressed ? Color(255, 44, 120, 24) : Color(255, 58, 158, 34);
        float rad = static_cast<float>(S(10));
        GraphicsPath path;
        RectF rr(1, 1, static_cast<REAL>(w - 3), static_cast<REAL>(h - 3));
        path.AddArc(rr.X, rr.Y, rad * 2, rad * 2, 180, 90);
        path.AddArc(rr.GetRight() - rad * 2, rr.Y, rad * 2, rad * 2, 270, 90);
        path.AddArc(rr.GetRight() - rad * 2, rr.GetBottom() - rad * 2, rad * 2, rad * 2, 0, 90);
        path.AddArc(rr.X, rr.GetBottom() - rad * 2, rad * 2, rad * 2, 90, 90);
        path.CloseFigure();
        LinearGradientBrush fill(PointF(0, 0), PointF(0, static_cast<REAL>(h)), top, bottom);
        gr.FillPath(&fill, &path);
        Pen edge(enabled ? Color(255, 40, 120, 26) : Color(255, 140, 148, 140), 1.5f);
        gr.DrawPath(&edge, &path);
    }
    SetBkMode(mem, TRANSPARENT);
    SelectObject(mem, g->big);
    RECT tr{0, 0, w, h};
    SetTextColor(mem, RGB(30, 90, 16));
    OffsetRect(&tr, 0, S(1));
    DrawTextW(mem, L"START", -1, &tr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    OffsetRect(&tr, 0, -S(1));
    SetTextColor(mem, RGB(255, 255, 255));
    DrawTextW(mem, L"START", -1, &tr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    BitBlt(di->hDC, r.left, r.top, w, h, mem, 0, 0, SRCCOPY);
    SelectObject(mem, old);
    DeleteObject(bmp);
    DeleteDC(mem);
}

LRESULT CALLBACK start_proc(HWND h, UINT m, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR) {
    if (m == WM_MOUSEMOVE && !g->hover) {
        g->hover = true;
        TRACKMOUSEEVENT t{sizeof t, TME_LEAVE, h, 0};
        TrackMouseEvent(&t);
        InvalidateRect(h, nullptr, FALSE);
    } else if (m == WM_MOUSELEAVE) {
        g->hover = false;
        InvalidateRect(h, nullptr, FALSE);
    } else if (m == WM_SETCURSOR && IsWindowEnabled(h)) {
        SetCursor(LoadCursorW(nullptr, MAKEINTRESOURCEW(32649)));
        return TRUE;
    }
    return DefSubclassProc(h, m, wp, lp);
}

void pick(bool folder) {
    IFileOpenDialog* dlg = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) return;
    DWORD opts = 0;
    dlg->GetOptions(&opts);
    if (folder) {
        dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
        dlg->SetTitle(L"Select the extracted Angry Birds Reloaded APK folder");
    } else {
        const COMDLG_FILTERSPEC types[] = {{L"Android package (*.apk)", L"*.apk"}, {L"All files", L"*.*"}};
        dlg->SetOptions(opts | FOS_FILEMUSTEXIST | FOS_FORCEFILESYSTEM);
        dlg->SetFileTypes(2, types);
        dlg->SetTitle(L"Select the Angry Birds Reloaded .apk");
    }
    if (SUCCEEDED(dlg->Show(g->hwnd))) {
        IShellItem* item = nullptr;
        if (SUCCEEDED(dlg->GetResult(&item))) {
            PWSTR path = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
                g->unpack_error.clear();
                SetWindowTextW(g->edit, path);
                CoTaskMemFree(path);
            }
            item->Release();
        }
    }
    dlg->Release();
}

// Browse… offers both kinds of game source.
void browse() {
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING, IdPickApk, L"Choose .apk file\u2026");
    AppendMenuW(menu, MF_STRING, IdPickFolder, L"Choose extracted folder\u2026");
    RECT r;
    GetWindowRect(g->browse, &r);
    int cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTALIGN | TPM_TOPALIGN | TPM_NONOTIFY, r.right, r.bottom, 0,
                             g->hwnd, nullptr);
    DestroyMenu(menu);
    if (cmd == IdPickApk) pick(false);
    else if (cmd == IdPickFolder) pick(true);
}

void set_busy(bool busy) {
    g->unpacking = busy;
    for (HWND h : {g->edit, g->browse, g->res, g->full, g->fps, g->vsync, g->accurate}) EnableWindow(h, !busy);
    if (!busy) EnableWindow(g->res, !g->s.fullscreen);
    EnableWindow(g->start, !busy && g->valid);
    InvalidateRect(g->hwnd, nullptr, FALSE);
}

void start_unpack() {
    g->unpack_error.clear();
    g->unpack_permille = 0;
    g->cancel = false;
    set_busy(true);
    HWND hwnd = g->hwnd;
    std::wstring apk_path = g->s.game_dir, data_dir = g->data_dir;
    std::atomic<bool>* cancel = &g->cancel;
    std::wstring* out_dir = &g->unpacked_dir;
    std::wstring* out_err = &g->unpack_error;
    g->unpacker = std::thread([=] {
        int last = -1;
        std::string err;
        bool ok = apk::unpack(apk_path, data_dir, *out_dir, err, [&](u64 done, u64 total) {
            int pm = total ? static_cast<int>(done * 1000 / total) : 0;
            if (pm != last) PostMessageW(hwnd, WmUnpackProgress, static_cast<WPARAM>(last = pm), 0);
            return !cancel->load();
        });
        if (!ok) *out_err = widen(err);
        PostMessageW(hwnd, WmUnpackDone, ok, 0);
    });
}

void start_game() {
    g->s.resolution = ComboBox_GetCurSel(g->res);
    g->s.fps = ComboBox_GetCurSel(g->fps);
    g->s.fullscreen = Button_GetCheck(g->full) == BST_CHECKED;
    g->s.vsync = Button_GetCheck(g->vsync) == BST_CHECKED;
    g->s.accurate = Button_GetCheck(g->accurate) == BST_CHECKED;
    if (g->src.is_apk && g->unpacked_dir.empty()) {
        start_unpack();  // finishes with WmUnpackDone
        return;
    }
    g->started = true;
    DestroyWindow(g->hwnd);
}

LRESULT CALLBACK wnd_proc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
    switch (m) {
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(h, &ps);
        paint(dc);
        EndPaint(h, &ps);
        return 0;
    }
    case WM_ERASEBKGND: return 1;
    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLORBTN:
        SetTextColor(reinterpret_cast<HDC>(wp), pal().label);
        SetBkColor(reinterpret_cast<HDC>(wp), pal().body);
        return reinterpret_cast<LRESULT>(g->body_brush);
    case WM_CTLCOLOREDIT:
    case WM_CTLCOLORLISTBOX:
        SetTextColor(reinterpret_cast<HDC>(wp), pal().field_text);
        SetBkColor(reinterpret_cast<HDC>(wp), pal().field);
        return reinterpret_cast<LRESULT>(g->field_brush);
    case WM_LBUTTONDOWN: {
        POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
        for (const CheckLabel& l : g->labels) {
            RECT r = label_rect(l);
            InflateRect(&r, S(2), S(3));
            if (PtInRect(&r, pt) && IsWindowEnabled(l.box)) {
                SendMessageW(l.box, BM_CLICK, 0, 0);
                break;
            }
        }
        return 0;
    }
    case WM_SETCURSOR:
        if (reinterpret_cast<HWND>(wp) == h) {
            POINT pt;
            GetCursorPos(&pt);
            ScreenToClient(h, &pt);
            for (const CheckLabel& l : g->labels) {
                RECT r = label_rect(l);
                if (PtInRect(&r, pt)) {
                    SetCursor(LoadCursorW(nullptr, MAKEINTRESOURCEW(32649)));
                    return TRUE;
                }
            }
        } else if (reinterpret_cast<HWND>(wp) == g->theme) {
            SetCursor(LoadCursorW(nullptr, MAKEINTRESOURCEW(32649)));
            return TRUE;
        }
        break;
    case WM_DRAWITEM:
        if (wp == IdStart) {
            draw_start(reinterpret_cast<DRAWITEMSTRUCT*>(lp));
            return TRUE;
        }
        if (wp == IdTheme) {
            draw_theme_toggle(reinterpret_cast<DRAWITEMSTRUCT*>(lp));
            return TRUE;
        }
        break;
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case IdGameDir:
            if (HIWORD(wp) == EN_CHANGE) update_state();
            break;
        case IdBrowse: browse(); break;
        case IdTheme:
            g->s.dark = !g->s.dark;
            WritePrivateProfileStringW(L"launcher", L"DarkMode", g->s.dark ? L"1" : L"0", ini_path(g->data_dir).c_str());
            apply_theme();
            break;
        case IdFullscreen:
            g->s.fullscreen = Button_GetCheck(g->full) == BST_CHECKED;
            update_state();
            break;
        case IdStart:
            if (!g->valid || g->unpacking) break;
            start_game();
            break;
        }
        return 0;
    case WmUnpackProgress:
        g->unpack_permille = static_cast<int>(wp);
        {
            RECT r{0, S(258), S(kClientW), S(286)};
            InvalidateRect(h, &r, FALSE);
        }
        return 0;
    case WmUnpackDone:
        if (g->unpacker.joinable()) g->unpacker.join();
        set_busy(false);
        if (g->cancel) {  // window was closed while unpacking
            DestroyWindow(h);
            return 0;
        }
        if (wp) {
            g->src.unpacked = true;
            start_game();
        } else {
            g->unpacked_dir.clear();
            InvalidateRect(h, nullptr, FALSE);
        }
        return 0;
    case WM_CLOSE:
        if (g->unpacking) {  // stop the worker first; WmUnpackDone then closes the window
            g->cancel = true;
            return 0;
        }
        break;
    case WM_DPICHANGED: {
        g->dpi = HIWORD(wp);
        const RECT* r = reinterpret_cast<RECT*>(lp);
        SetWindowPos(h, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        layout();
        InvalidateRect(h, nullptr, TRUE);
        return 0;
    }
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, m, wp, lp);
}

}  // namespace

bool run(const std::string& data_dir, std::vector<std::string>& args) {
    // Per-monitor DPI awareness only for the launcher's windows (the game window keeps the
    // process default).
    DPI_AWARENESS_CONTEXT prev = SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    INITCOMMONCONTROLSEX icc{sizeof icc, ICC_STANDARD_CLASSES | ICC_WIN95_CLASSES};
    InitCommonControlsEx(&icc);
    Gdiplus::GdiplusStartupInput gsi;
    ULONG_PTR gtoken = 0;
    Gdiplus::GdiplusStartup(&gtoken, &gsi, nullptr);

    State st;
    g = &st;
    st.data_dir = widen(data_dir);
    CreateDirectoryW(st.data_dir.c_str(), nullptr);
    st.s = load_settings(ini_path(st.data_dir));
    if (st.s.game_dir.empty()) {
        // First run: a folder next to the executable is a reasonable guess.
        wchar_t exe[MAX_PATH];
        GetModuleFileNameW(nullptr, exe, MAX_PATH);
        std::wstring dir = exe;
        dir = dir.substr(0, dir.find_last_of(L'\\'));
        for (const wchar_t* sub : {L"\\game", L"\\Angry-Birds-Reloaded", L""})
            if (is_game_dir(dir + sub)) {
                st.s.game_dir = dir + sub;
                break;
            }
        if (st.s.game_dir.empty()) {  // ...or an APK next to it
            WIN32_FIND_DATAW fd;
            HANDLE fh = FindFirstFileW((dir + L"\\*.apk").c_str(), &fd);
            if (fh != INVALID_HANDLE_VALUE) {
                do {
                    apk::Info info;
                    std::string err;
                    std::wstring p = dir + L"\\" + fd.cFileName;
                    if (apk::check(p, info, err)) {
                        st.s.game_dir = p;
                        break;
                    }
                } while (FindNextFileW(fh, &fd));
                FindClose(fh);
            }
        }
    }

    HINSTANCE inst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{sizeof wc};
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));  // embedded exe icon, if the build had one
    wc.lpszClassName = L"AbrLauncher";
    RegisterClassExW(&wc);
    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN;
    st.hwnd = CreateWindowExW(0, wc.lpszClassName, L"Angry Birds Reloaded", style, CW_USEDEFAULT, CW_USEDEFAULT, 600, 600,
                              nullptr, nullptr, inst, nullptr);
    st.dpi = GetDpiForWindow(st.hwnd);
    auto child = [&](const wchar_t* cls, const wchar_t* text, DWORD s, int id) {
        return CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | WS_TABSTOP | s, 0, 0, 10, 10, st.hwnd,
                               reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), inst, nullptr);
    };
    st.edit = child(WC_EDITW, L"", WS_BORDER | ES_AUTOHSCROLL, IdGameDir);
    st.browse = child(WC_BUTTONW, L"Browse\u2026", BS_PUSHBUTTON, IdBrowse);
    st.res = child(WC_COMBOBOXW, L"", CBS_DROPDOWNLIST | WS_VSCROLL, IdResolution);
    st.full = child(WC_BUTTONW, L"", BS_AUTOCHECKBOX, IdFullscreen);
    st.fps = child(WC_COMBOBOXW, L"", CBS_DROPDOWNLIST | WS_VSCROLL, IdFps);
    st.vsync = child(WC_BUTTONW, L"", BS_AUTOCHECKBOX, IdVsync);
    st.accurate = child(WC_BUTTONW, L"", BS_AUTOCHECKBOX, IdAccurate);
    st.start = child(WC_BUTTONW, L"START", BS_OWNERDRAW, IdStart);
    st.theme = child(WC_BUTTONW, L"Dark mode", BS_OWNERDRAW, IdTheme);
    SetWindowSubclass(st.start, start_proc, 1, 0);
    for (auto& r : kResolutions) SendMessageW(st.res, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(r.label));
    for (auto& f : kFps) SendMessageW(st.fps, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(f.label));
    ComboBox_SetCurSel(st.res, st.s.resolution);
    ComboBox_SetCurSel(st.fps, st.s.fps);
    Button_SetCheck(st.full, st.s.fullscreen ? BST_CHECKED : BST_UNCHECKED);
    Button_SetCheck(st.vsync, st.s.vsync ? BST_CHECKED : BST_UNCHECKED);
    Button_SetCheck(st.accurate, st.s.accurate ? BST_CHECKED : BST_UNCHECKED);
    Edit_SetCueBannerText(st.edit, L"C:\\Games\\Angry-Birds-Reloaded.apk");
    layout();
    apply_theme();
    SetWindowTextW(st.edit, st.s.game_dir.c_str());  // triggers update_state()
    update_state();

    // Center on the monitor under the cursor.
    RECT wr;
    GetWindowRect(st.hwnd, &wr);
    POINT pt;
    GetCursorPos(&pt);
    MONITORINFO mi{sizeof mi};
    GetMonitorInfoW(MonitorFromPoint(pt, MONITOR_DEFAULTTOPRIMARY), &mi);
    SetWindowPos(st.hwnd, nullptr, (mi.rcWork.left + mi.rcWork.right - (wr.right - wr.left)) / 2,
                 (mi.rcWork.top + mi.rcWork.bottom - (wr.bottom - wr.top)) / 2, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
    ShowWindow(st.hwnd, SW_SHOW);
    SetFocus(st.valid ? st.start : st.edit);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (IsDialogMessageW(st.hwnd, &msg)) continue;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    bool started = st.started;
    if (started) {
        const Settings& s = st.s;
        save_settings(ini_path(st.data_dir), s);
        args = {"--game-dir", narrow_w(st.unpacked_dir.empty() ? s.game_dir : st.unpacked_dir)};
        args.push_back("--width");
        args.push_back(std::to_string(kResolutions[s.resolution].w));
        args.push_back("--height");
        args.push_back(std::to_string(kResolutions[s.resolution].h));
        if (s.fullscreen) args.push_back("--fullscreen");
        args.push_back("--fps=" + std::to_string(kFps[s.fps].fps));
        if (!s.vsync) args.push_back("--no-vsync");
        if (s.accurate) args.push_back("--cpu-accurate");
    }
    if (st.font) DeleteObject(st.font), DeleteObject(st.bold), DeleteObject(st.big);
    if (st.body_brush) DeleteObject(st.body_brush), DeleteObject(st.field_brush);
    st.bg.reset();
    st.logo.reset();
    st.icon.reset();
    g = nullptr;
    Gdiplus::GdiplusShutdown(gtoken);
    CoUninitialize();
    SetThreadDpiAwarenessContext(prev);
    return started;
}

}  // namespace abr::launcher

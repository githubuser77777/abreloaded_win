// libandroid: ALooper, AChoreographer, ANativeWindow, sensors and image stubs.
#include "android.h"
#include "bionic.h"
#include "memory.h"

#include <windows.h>

#include <map>
#include <mutex>
#include <thread>
#include <vector>

namespace abr {

namespace fs {
bool pipe_has_data(int fd);
void notify_io();
}  // namespace fs
s64 clock_now_ns(int clock);

namespace android {

std::atomic<int> g_width{1280}, g_height{720};

namespace {

// ---- ALooper -------------------------------------------------------------------
struct LooperFd {
    int fd, ident, events;
    u64 callback, data;
};
struct Looper {
    u32 magic = 0x100b3e12;
    std::mutex m;
    std::vector<LooperFd> fds;
    std::atomic<bool> woken{false};
    std::atomic<int> refs{1};
};
thread_local Looper* tl_looper = nullptr;
Looper* g_main_looper = nullptr;

u64 g_looper_prepare(int) {
    if (!tl_looper) tl_looper = new Looper();
    return gaddr(tl_looper);
}
u64 g_looper_for_thread() { return gaddr(tl_looper); }
void g_looper_acquire(u64 l) { gptr<Looper>(l)->refs++; }
void g_looper_release(u64 l) { gptr<Looper>(l)->refs--; }
int g_looper_add_fd(u64 l, int fd, int ident, int events, u64 cb, u64 data) {
    Looper* lp = gptr<Looper>(l);
    if (!lp) return -1;
    std::lock_guard lk(lp->m);
    for (auto& e : lp->fds)
        if (e.fd == fd) {
            e = {fd, ident, events, cb, data};
            return 1;
        }
    lp->fds.push_back({fd, ident, events, cb, data});
    ABR_TRACE("looper", "[looper] addFd fd=%d ident=%d cb=%s\n", fd, ident, cpu::describe_addr(cb).c_str());
    return 1;
}
int g_looper_remove_fd(u64 l, int fd) {
    Looper* lp = gptr<Looper>(l);
    if (!lp) return -1;
    std::lock_guard lk(lp->m);
    auto it = std::remove_if(lp->fds.begin(), lp->fds.end(), [&](auto& e) { return e.fd == fd; });
    int removed = it != lp->fds.end();
    lp->fds.erase(it, lp->fds.end());
    return removed;
}
void g_looper_wake(u64 l) {
    if (Looper* lp = gptr<Looper>(l)) {
        lp->woken = true;
        fs::notify_io();
    }
}

// Returns ALOOPER_POLL_* or an ident; dispatches callbacks.
int looper_poll(Looper* lp, int timeout_ms, u64 out_fd, u64 out_events, u64 out_data) {
    constexpr int POLL_WAKE = -1, POLL_CALLBACK = -2, POLL_TIMEOUT = -3, POLL_ERROR = -4;
    if (!lp) return POLL_ERROR;
    ULONGLONG start = GetTickCount64();
    for (;;) {
        if (lp->woken.exchange(false)) return POLL_WAKE;
        std::vector<LooperFd> ready;
        {
            std::lock_guard lk(lp->m);
            for (auto& e : lp->fds)
                if (fs::pipe_has_data(e.fd)) ready.push_back(e);
        }
        bool any_cb = false;
        for (auto& e : ready) {
            if (e.callback) {
                u64 keep = cpu::call(e.callback, {static_cast<u64>(e.fd), 1, e.data});
                if (static_cast<s32>(keep) == 0) g_looper_remove_fd(gaddr(lp), e.fd);
                any_cb = true;
            } else {
                if (out_fd) *gptr<s32>(out_fd) = e.fd;
                if (out_events) *gptr<s32>(out_events) = 1;
                if (out_data) *gptr<u64>(out_data) = e.data;
                return e.ident;
            }
        }
        if (any_cb) return POLL_CALLBACK;
        if (timeout_ms == 0) return POLL_TIMEOUT;
        if (timeout_ms > 0 && static_cast<int>(GetTickCount64() - start) >= timeout_ms) return POLL_TIMEOUT;
        if (cpu::deliver_pending_now()) continue;
        Sleep(1);
    }
}
int g_looper_poll_once(int timeout, u64 out_fd, u64 out_events, u64 out_data) {
    return looper_poll(tl_looper, timeout, out_fd, out_events, out_data);
}

// ---- AChoreographer --------------------------------------------------------------
struct FrameCb {
    u64 cb, data;
    bool is64;
    s64 due_ns;
};
std::mutex g_choreo_mutex;
std::vector<FrameCb> g_frame_cbs;
u8 g_choreographer_obj[16];
std::once_flag g_vsync_once;

// Fires queued frame callbacks at ~60 Hz, like the display's vsync on Android.
void vsync_thread() {
    cpu::self();
    std::snprintf(cpu::self()->name, sizeof cpu::self()->name, "vsync");
    const s64 period = 16666667;
    s64 next = clock_now_ns(1) + period;
    for (;;) {
        s64 now = clock_now_ns(1);
        if (now < next) {
            Sleep(static_cast<DWORD>(std::max<s64>((next - now) / 1000000, 1)));
            continue;
        }
        next += period;
        if (next < now) next = now + period;
        std::vector<FrameCb> cbs;
        {
            std::lock_guard lk(g_choreo_mutex);
            cbs.swap(g_frame_cbs);
        }
        for (auto& c : cbs) cpu::call(c.cb, {static_cast<u64>(now), c.data});
    }
}

void start_vsync() {
    std::call_once(g_vsync_once, [] { std::thread(vsync_thread).detach(); });
}

u64 g_choreo_instance() {
    start_vsync();
    return gaddr(g_choreographer_obj);
}
void g_choreo_post(u64, u64 cb, u64 data) {
    start_vsync();
    std::lock_guard lk(g_choreo_mutex);
    g_frame_cbs.push_back({cb, data, false, 0});
}
void g_choreo_post64(u64, u64 cb, u64 data) {
    start_vsync();
    std::lock_guard lk(g_choreo_mutex);
    g_frame_cbs.push_back({cb, data, true, 0});
}

// ---- ANativeWindow ------------------------------------------------------------------
struct NativeWindow {
    u32 magic = 0x77696e64;
    std::atomic<int> refs{1};
};
NativeWindow g_window;
u64 g_window_from_surface(u64, u64) { return gaddr(&g_window); }
u64 g_window_to_surface(u64, u64) { return 0x5f5f5f5f; }
void g_window_acquire(u64) {}
void g_window_release(u64) {}
int g_window_width(u64) { return g_width.load(); }
int g_window_height(u64) { return g_height.load(); }
int g_window_set_geometry(u64, int, int, int) { return 0; }

// ---- sensors (none) ------------------------------------------------------------------
u8 g_sensor_manager[16], g_sensor_queue[16];
u64 g_sensor_mgr_instance() { return gaddr(g_sensor_manager); }
u64 g_sensor_default(u64, int) { return 0; }
int g_sensor_list(u64, u64 list) {
    if (list) *gptr<u64>(list) = 0;
    return 0;
}
u64 g_sensor_create_queue(u64, u64, int, u64, u64) { return gaddr(g_sensor_queue); }
int g_sensor_zero() { return 0; }
int g_sensor_fail() { return -1; }
u64 g_sensor_name(u64) {
    static char n[] = "none";
    return gaddr(n);
}
float g_sensor_resolution(u64) { return 0.0f; }

// ---- image reader / hardware buffers (unsupported) --------------------------------------
int g_media_unsupported() { return -10000; }  // AMEDIA_ERROR_UNSUPPORTED
void g_noop() {}

}  // namespace

u64 native_window() { return gaddr(&g_window); }

void pump_choreographer(s64) {}

void pump_main_looper() {
    if (tl_looper) looper_poll(tl_looper, 0, 0, 0, 0);
}

}  // namespace android

void register_android() {
    using namespace android;
    ABR_REG("ALooper_prepare", g_looper_prepare);
    ABR_REG("ALooper_forThread", g_looper_for_thread);
    ABR_REG("ALooper_acquire", g_looper_acquire);
    ABR_REG("ALooper_release", g_looper_release);
    ABR_REG("ALooper_addFd", g_looper_add_fd);
    ABR_REG("ALooper_removeFd", g_looper_remove_fd);
    ABR_REG("ALooper_wake", g_looper_wake);
    ABR_REG("ALooper_pollOnce", g_looper_poll_once);
    ABR_REG("ALooper_pollAll", g_looper_poll_once);
    ABR_REG("AChoreographer_getInstance", g_choreo_instance);
    ABR_REG("AChoreographer_postFrameCallback", g_choreo_post);
    ABR_REG("AChoreographer_postFrameCallback64", g_choreo_post64);
    ABR_REG("ANativeWindow_fromSurface", g_window_from_surface);
    ABR_REG("ANativeWindow_toSurface", g_window_to_surface);
    ABR_REG("ANativeWindow_acquire", g_window_acquire);
    ABR_REG("ANativeWindow_release", g_window_release);
    ABR_REG("ANativeWindow_getWidth", g_window_width);
    ABR_REG("ANativeWindow_getHeight", g_window_height);
    ABR_REG("ANativeWindow_setBuffersGeometry", g_window_set_geometry);
    ABR_REG("ASensorManager_getInstance", g_sensor_mgr_instance);
    ABR_REG("ASensorManager_getDefaultSensor", g_sensor_default);
    ABR_REG("ASensorManager_getSensorList", g_sensor_list);
    ABR_REG("ASensorManager_createEventQueue", g_sensor_create_queue);
    ABR_REG("ASensorManager_destroyEventQueue", g_sensor_zero);
    ABR_REG("ASensorEventQueue_enableSensor", g_sensor_fail);
    ABR_REG("ASensorEventQueue_disableSensor", g_sensor_zero);
    ABR_REG("ASensorEventQueue_setEventRate", g_sensor_zero);
    ABR_REG("ASensorEventQueue_hasEvents", g_sensor_zero);
    ABR_REG("ASensorEventQueue_getEvents", g_sensor_zero);
    ABR_REG("ASensor_getName", g_sensor_name);
    ABR_REG("ASensor_getVendor", g_sensor_name);
    ABR_REG("ASensor_getType", g_sensor_zero);
    ABR_REG("ASensor_getMinDelay", g_sensor_zero);
    ABR_REG("ASensor_getResolution", g_sensor_resolution);
    for (const char* n : {"AImageReader_newWithUsage", "AImageReader_acquireLatestImage", "AImageReader_getWindow",
                          "AImageReader_setImageListener", "AImageReader_setBufferRemovedListener",
                          "AImage_getHardwareBuffer", "AImage_getTimestamp", "AImage_getWidth"})
        ABR_REG(n, g_media_unsupported);
    for (const char* n : {"AImageReader_delete", "AImage_delete", "AImage_deleteAsync", "AHardwareBuffer_describe",
                          "AHardwareBuffer_release"})
        ABR_REG(n, g_noop);
}

// ---- libmediandk: cutscene video is not supported yet --------------------------------------
namespace {
u64 g_media_null() { return 0; }
s64 g_media_err() { return -10000; }
void g_media_void() {}
}  // namespace

void register_media() {
    static const char* keys[][2] = {
        {"AMEDIAFORMAT_KEY_CHANNEL_COUNT", "channel-count"}, {"AMEDIAFORMAT_KEY_COLOR_FORMAT", "color-format"},
        {"AMEDIAFORMAT_KEY_COLOR_RANGE", "color-range"}, {"AMEDIAFORMAT_KEY_COLOR_STANDARD", "color-standard"},
        {"AMEDIAFORMAT_KEY_DURATION", "durationUs"}, {"AMEDIAFORMAT_KEY_ENCODER_DELAY", "encoder-delay"},
        {"AMEDIAFORMAT_KEY_FRAME_RATE", "frame-rate"}, {"AMEDIAFORMAT_KEY_HEIGHT", "height"},
        {"AMEDIAFORMAT_KEY_LANGUAGE", "language"}, {"AMEDIAFORMAT_KEY_MIME", "mime"},
        {"AMEDIAFORMAT_KEY_ROTATION", "rotation-degrees"}, {"AMEDIAFORMAT_KEY_SAMPLE_RATE", "sample-rate"},
        {"AMEDIAFORMAT_KEY_SLICE_HEIGHT", "slice-height"}, {"AMEDIAFORMAT_KEY_STRIDE", "stride"},
        {"AMEDIAFORMAT_KEY_WIDTH", "width"},
    };
    for (auto& k : keys) {
        u64* var = static_cast<u64*>(mem::gmalloc(8));
        *var = gaddr(mem::gstrdup(k[1]));
        imports::add_data(k[0], gaddr(var));
    }
    for (const char* n : {"AMediaExtractor_new", "AMediaCodec_createDecoderByType", "AMediaDataSource_new",
                          "AMediaExtractor_getTrackFormat", "AMediaCodec_getOutputFormat", "AMediaCodec_getInputBuffer",
                          "AMediaCodec_getOutputBuffer"})
        ABR_REG(n, g_media_null);
    for (const char* n : {"AMediaExtractor_setDataSource", "AMediaExtractor_setDataSourceFd",
                          "AMediaExtractor_setDataSourceCustom", "AMediaExtractor_selectTrack", "AMediaExtractor_seekTo",
                          "AMediaExtractor_readSampleData", "AMediaExtractor_getSampleTrackIndex",
                          "AMediaCodec_configure", "AMediaCodec_start", "AMediaCodec_stop", "AMediaCodec_flush",
                          "AMediaCodec_dequeueInputBuffer", "AMediaCodec_dequeueOutputBuffer",
                          "AMediaCodec_queueInputBuffer", "AMediaCodec_releaseOutputBuffer",
                          "AMediaCodec_setOutputSurface", "AMediaExtractor_getSampleTime"})
        ABR_REG(n, g_media_err);
    for (const char* n : {"AMediaExtractor_getTrackCount", "AMediaExtractor_advance", "AMediaFormat_getInt32",
                          "AMediaFormat_getInt64", "AMediaFormat_getFloat", "AMediaFormat_getString"})
        ABR_REG(n, g_media_null);
    for (const char* n : {"AMediaExtractor_delete", "AMediaCodec_delete", "AMediaFormat_delete", "AMediaFormat_setInt32",
                          "AMediaDataSource_delete", "AMediaDataSource_setClose", "AMediaDataSource_setGetSize",
                          "AMediaDataSource_setReadAt", "AMediaDataSource_setUserdata"})
        ABR_REG(n, g_media_void);
}

}  // namespace abr

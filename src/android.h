// Shared state between the Android API shims, JNI and the SDL front end.
#pragma once

#include "common.h"

#include <atomic>

namespace abr::android {

// Surface/window size reported to the engine.
extern std::atomic<int> g_width, g_height;

// Frame pacing. g_target_fps is forced on Unity's Application.targetFrameRate:
// N > 0 caps at N, 0 means uncapped, -1 keeps whatever the game asks for. The emulated
// display (Display.getRefreshRate, Choreographer vsync) runs at refresh_hz().
extern std::atomic<int> g_target_fps;
extern std::atomic<bool> g_no_vsync;  // present without waiting for the host's vblank
double refresh_hz();
s64 vsync_period_ns();

// Opaque native window handed to EGL (ANativeWindow*).
u64 native_window();

// Run queued AChoreographer frame callbacks (called once per frame on the main thread).
void pump_choreographer(s64 frame_time_ns);

// Run the main thread's looper callbacks without blocking.
void pump_main_looper();

}  // namespace abr::android

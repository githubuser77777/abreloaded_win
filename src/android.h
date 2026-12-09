// Shared state between the Android API shims, JNI and the SDL front end.
#pragma once

#include "common.h"

#include <atomic>

namespace abr::android {

// Surface/window size reported to the engine.
extern std::atomic<int> g_width, g_height;

// Opaque native window handed to EGL (ANativeWindow*).
u64 native_window();

// Run queued AChoreographer frame callbacks (called once per frame on the main thread).
void pump_choreographer(s64 frame_time_ns);

// Run the main thread's looper callbacks without blocking.
void pump_main_looper();

}  // namespace abr::android

// Host graphics front end shared between main.cpp and the EGL shim.
#pragma once

#include "common.h"

#include <atomic>

struct SDL_Window;

namespace abr::gfx {

extern SDL_Window* g_window;
extern std::atomic<u64> g_frames;  // eglSwapBuffers count

// Create `count` GL contexts sharing objects with each other. Leaves none current.
bool create_context_pool(SDL_Window* w, int count);

}  // namespace abr::gfx

namespace abr::vk {
// Load the host Vulkan loader and remember the window for surface creation.
bool init(SDL_Window* w);
}  // namespace abr::vk

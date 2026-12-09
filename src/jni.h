// Fake Java VM and JNI environment for the Unity runtime.
#pragma once

#include "common.h"

#include <string>

namespace abr::jni {

void init();
u64 vm();
u64 env();

// Object helpers.
u64 new_object(const std::string& cls);
u64 new_string(const std::string& utf8);
std::string string_value(u64 jstr);

// Well-known objects used to drive the UnityPlayer natives.
u64 context();       // the Activity (org.metalbridge.host.PortActivity)
u64 unity_player();  // com.unity3d.player.UnityPlayer instance
u64 surface();       // android.view.Surface

// Native method registered through RegisterNatives ("com/unity3d/player/UnityPlayer", "nativeRender").
u64 registered_native(const std::string& cls, const std::string& name);
void dump_registered_natives();

// Input: build an android.view.MotionEvent for nativeInjectEvent.
struct Pointer {
    int id;
    float x, y;
};
u64 motion_event(int action, int action_index, const Pointer* ptrs, int count, s64 event_time_ns);
u64 key_event(int action, int keycode);

// Persist SharedPreferences to disk.
void flush_prefs();

}  // namespace abr::jni

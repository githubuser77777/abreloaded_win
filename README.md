# abreloaded_win: Windows x64 wrapper

Runs the **ARM64 Android build of Angry Birds Reloaded 4.9.28163** (Unity
6000.0.77f1, IL2CPP) on 64-bit Windows from your own extracted APK. Nothing from
the game is included in this repository or produced by the build.

The Android libraries are ARM64-only, so the wrapper executes them under the
[dynarmic](https://github.com/azahar-emu/dynarmic) A64 JIT and supplies the
Android services they expect from the host:

| Guest expects | Provided by |
| --- | --- |
| bionic libc/libm/libdl, pthreads, signals | `libc_*.cpp` (LP64 bionic layouts, futex-style locks on `WaitOnAddress`, emulated signals for the Boehm GC) |
| `libvulkan.so` + `VK_KHR_android_surface` | `vulkan.cpp`, bridged to the host `vulkan-1.dll` with a Win32 surface |
| EGL / GLES 3.2 (`--gfx=gles`, older builds) | `egl_gles.cpp`, on SDL2 GL contexts |
| Java VM / JNI, `UnityPlayer`, Handlers, Choreographer, SharedPreferences, AssetManager | `jni.cpp` (fake Java object model; Unity's `JNIBridge` proxies are called back) |
| `ALooper`, `AChoreographer`, `ANativeWindow` | `android.cpp` |

Guest virtual addresses are host addresses (dynarmic fastmem with base 0), so
pointers cross between guest code and host shims unchanged. Imports are SVC stubs
whose host implementations are generated from C++ signatures (`abi.h`).

## Requirements

* Windows 10/11 x64 with a Vulkan 1.1 capable GPU driver.
* Visual Studio 2022 or newer with the *Desktop development with C++* workload
  (MSVC, Windows SDK, CMake and Ninja are used from it), plus Git.
* Internet access on the first configure: CMake downloads dynarmic, SDL2, zlib,
  Boost headers, Vulkan-Headers and the Khronos GLES/EGL headers at pinned
  revisions.

## Build

From the repository root in PowerShell:

```powershell
powershell -ExecutionPolicy Bypass -File windows\build.ps1
```

The executable is `windows\build\abreloaded_win.exe` (with `SDL2.dll` beside it).
`-Config Release` or `-Clean` can be passed to the script.

## Run

Extract the APK (it is a zip archive) to a folder and point the wrapper at it:

```powershell
windows\build\abreloaded_win.exe --game-dir C:\Games\Angry-Birds-Reloaded-v4.9.28163
```

The folder must contain `lib\arm64-v8a\libmain.so`, `libunity.so`,
`libil2cpp.so` (and `libCloudKitBridgeMac.so`) and the complete `assets\`
directory. It is only read, never modified. Saves, preferences, extracted
il2cpp metadata and `debug.log` go to `%LOCALAPPDATA%\abreloaded_win`
(`--data-dir` changes this).

`libAPKVISION.so` is **not** part of the official game; it is typically added by
APK repack sites. The wrapper never loads it and warns when it is present.

### Controls

| Input | Action |
| --- | --- |
| Left mouse button | Touch (tap, drag the slingshot) |
| Esc | Android Back |

### Useful options

```text
--width N --height N     window size (default 1280x720)
--fullscreen             borderless fullscreen
--trace=a,b              extra logging: jni,natives,io,assets,dl,egl,vk,thread,signal,
                         mmap,syscall,prop,missing,looper,media,audio,svc,verbose,all
--stop-after=STAGE       load | init | jnionload | lifecycle | frames:N (bring-up checks)
--hidden                 do not show the window (automated tests)
--screenshot=N[,M]       save presented frames as BMP files in the data dir
--tap=FRAME:X:Y          scripted tap once FRAME frames were presented
--drag=FRAME:X1:Y1:X2:Y2 scripted drag (e.g. the slingshot) starting at FRAME
--audio-dump=FILE        also write the mixed output (f32 stereo) to FILE
--trace-icall=SUBSTR[,…] log Unity internal calls whose name contains SUBSTR
--selftest               check the host<->guest call bridge and exit
--dump-after=SECONDS     log every guest thread's location, then exit
```

## Status

Verified with 4.9.28163 on an RTX 5080 / Core Ultra 9 285K:

* All four libraries load, relocate and run their initializers; `JNI_OnLoad`
  registers Unity's natives.
* Unity and il2cpp boot, read `assets\bin\Data`, create a Vulkan device and
  swapchain, and render the title screen and Legal Terms dialog about 30 s after
  launch, then run at roughly 30 fps.
* Mouse input works: accepting the terms loads the first level and its tutorial;
  a level can be played to completion. Settings and progress persist in the data dir.
* **Audio**: FMOD's AAudio output runs on SDL2 audio (24 kHz stereo float).
* **Video**: Unity's `VideoPlayer` decodes through `libmediandk`, implemented on
  Windows Media Foundation (`src/media.cpp`, decoded to NV12/PCM in the extractor,
  buffer-mode `AMediaCodec`). Verified: the HEVC splash video with sound, and the
  H.264 bird tutorial videos in the pause menu. Videos from `assets\Videos` and
  `assets\Cutscenes` are opened from disk (their `jar:` URLs are rewritten).
  The splash video is HEVC, which Media Foundation decodes only when Windows'
  *HEVC Video Extensions* are installed; otherwise its picture track is dropped
  (untested). H.264/AAC is decoded by Windows out of the box.

Not done yet:

* Performance tuning (boot time, JIT translation is per thread), keyboard text
  input, multi-touch/gestures, and broader testing of gameplay and saves.
* Story cutscenes (`assets\Cutscenes`) use the same path as the tutorial videos
  but have not been reached in a test run yet.
* The Apple GameKit/CloudKit plugins that the MetalBridge build references are
  unavailable on Android too and report `DllNotFoundException` in the log.

## Regenerating bridge tables

`src/gl_funcs.inc` and `src/vk_funcs.inc` list the bridged GLES/Vulkan entry
points. After a configure, regenerate them with:

```powershell
python windows\tools\gen_gl_funcs.py windows\build\khronos
python windows\tools\gen_vk_funcs.py windows\build\_deps\vulkan_headers-src\include
```

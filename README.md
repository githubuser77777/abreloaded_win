# abreloaded_win: Angry Birds Reloaded on Windows

Runs the **ARM64 Android build of Angry Birds Reloaded 4.9.28163** (Unity
6000.0.77f1, IL2CPP) on 64-bit Windows from your own APK. Nothing from
the game is included in this repository, in the release downloads, or produced by
the build.

> Not affiliated with or endorsed by Rovio Entertainment or Unity. You need your
> own legally obtained copy of the game's Android APK.

## Quick start

1. Download `abreloaded_win-<version>-windows-x64.exe` from
   [Releases](../../releases) (and optionally its `.sha256` to verify it). It is a
   single self-contained file.
2. Double-click it, click **Browse… → Choose .apk file…**, pick the game's `.apk`,
   and press **START**. An extracted APK folder works too
   (**Choose extracted folder…**).

On the first start an APK is unpacked once (about 1 GB, under a minute) into
`%LOCALAPPDATA%\abreloaded_win\games`; later starts reuse it. After that the game
takes about 15 seconds to reach the title screen.

## How it works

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

To play: Windows 10/11 x64 with a Vulkan 1.1 capable GPU driver, and about 1 GB of
free disk space when starting from an APK. Release builds link the C++ runtime
statically, so no redistributable is needed.

To build:

* Visual Studio 2022 or newer with the *Desktop development with C++* workload
  (MSVC, Windows SDK, CMake and Ninja are used from it), plus Git.
* Internet access on the first configure: CMake downloads dynarmic, SDL2, zlib,
  astc-encoder, lz4, Boost headers, Vulkan-Headers and the Khronos GLES/EGL headers
  at pinned revisions (see [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)).

## Build

From the repository root in PowerShell:

```powershell
powershell -ExecutionPolicy Bypass -File build.ps1
```

The executable is `build\abreloaded_win.exe`; it is self-contained (SDL2 is linked in,
and the license texts of this project and every bundled library are embedded:
`abreloaded_win.exe --licenses`). `-Config Release` or `-Clean` can be passed to the
script. `build.ps1 -Release` makes the release files in `build\dist`: a separate
Release build with a static runtime and no game icon, as
`abreloaded_win-<version>-windows-x64.exe` plus its `.sha256`.

## Run

Double-click `build\abreloaded_win.exe` (or start it without arguments) to open the
launcher: pick the game's `.apk` or an extracted APK folder once (**Browse…**),
choose the window size, frame rate, VSync and CPU mode, and press **START**. The
choices are saved in `%LOCALAPPDATA%\abreloaded_win\launcher.ini`. The launcher's
header artwork (the title-screen background and logo) and window icon are decoded at
runtime from your own game files (read directly from the APK); nothing from the game
is stored in this repository.

An APK is unpacked on its first START into
`%LOCALAPPDATA%\abreloaded_win\games\<apk name>-<id>` with a progress display (only
`lib\arm64-v8a`, `assets` and `res` entries are written, CRC-checked) and reused while
the APK file is unchanged. Only the most recently used APK is kept there; deleting the
folder is safe and just causes another unpack.

The executable's icon is generated at build time from the game's
`res\mipmap-xxxhdpi-v4\app_icon.png` (`build.ps1 -GameDir <apk or folder>`, or the
game the launcher remembered); it is written to `build` only and never committed.

Starting with arguments skips the launcher, e.g.:

```powershell
build\abreloaded_win.exe --apk C:\Games\Angry-Birds-Reloaded-v4.9.28163.apk
build\abreloaded_win.exe --game-dir C:\Games\Angry-Birds-Reloaded-v4.9.28163
```

An extracted folder must contain `lib\arm64-v8a\libmain.so`, `libunity.so`,
`libil2cpp.so` (and `libCloudKitBridgeMac.so`) and the complete `assets\`
directory. The game files are only read, never modified. Saves, preferences, extracted
il2cpp metadata, unpacked APKs and `debug.log` go to `%LOCALAPPDATA%\abreloaded_win`
(`--data-dir` changes this).

`libAPKVISION.so` is **not** part of the official game; it is typically added by
APK repack sites. The wrapper never loads it (or unpacks it from an APK) and warns
when it is present in a folder.

### Controls

| Input | Action |
| --- | --- |
| Left mouse button | Touch (tap, drag the slingshot) |
| Mouse wheel | Zoom in/out (sent as a two-finger pinch around the cursor) |
| Esc | Android Back |

### Useful options

```text
--width N --height N     window size (default 1280x720)
--fullscreen             borderless fullscreen
--fps=N                  frame-rate cap (default 60). --fps=0 = uncapped, --fps=game = the
                         game's own setting (it asks for Android's default of 30 in places)
--no-vsync               present immediately (tearing) instead of waiting for the monitor
--cpu-accurate           turn off the JIT's unsafe floating-point/monitor optimizations
--trace=a,b              extra logging: jni,natives,io,assets,dl,egl,vk,thread,signal,
                         mmap,syscall,prop,missing,looper,media,audio,astc,futex,svc,verbose,all
--stop-after=STAGE       load | init | jnionload | lifecycle | frames:N (bring-up checks)
--hidden                 do not show the window (automated tests)
--screenshot=N[,M]       save presented frames as BMP files in the data dir
--tap=FRAME:X:Y          scripted tap once FRAME frames were presented
--drag=FRAME:X1:Y1:X2:Y2 scripted drag (e.g. the slingshot) starting at FRAME
--wheel=FRAME:X:Y:N      scripted mouse wheel, N notches (positive zooms in)
--audio-dump=FILE        also write the mixed output (f32 stereo) to FILE
--trace-icall=SUBSTR[,…] log Unity internal calls whose name contains SUBSTR
--profile[=SECONDS]      sampling profile of all guest threads, logged per window
--selftest               check the host<->guest call bridge and exit
--dump-after=SECONDS     log every guest thread's location, then exit
```

### Performance

* **Frame rate**: 60 fps by default (the game itself requests Android's 30 fps
  default in most scenes). With `--fps=0` the emulated display runs at 1 kHz and
  frames are presented through Vulkan MAILBOX (or IMMEDIATE): roughly 300 fps on
  the title screen of the test machine. Uncapped play is still limited by the
  emulated CPU in busy levels.
* **Textures**: desktop Vulkan drivers have no ASTC support, so Unity decodes
  ASTC on the CPU. That decoder is redirected to a native AVX2 build of
  astc-encoder (`src/astc.cpp`) instead of running under emulation.
* **Native hot paths** (`src/hotpaths.cpp`, found with `--profile`): libunity's
  `LZ4_decompress_safe` (asset bundle blocks) runs on the official lz4 library,
  and FMOD's IMA-ADPCM block decoder runs natively (cross-checked against the
  game's own decoder on its first calls, falling back to it on any mismatch).
  This also removed ~0.25 s hitches in levels when sounds were first decoded.
* **JIT**: dynarmic runs with its "unsafe" floating-point/monitor optimizations
  (as Yuzu-family emulators do; FMA stays fused), is compiled with full
  inlining, and skips its per-block IR verification pass. Dynarmic keeps one
  code cache per JIT instance, so translated code is not shared between threads.
* Measured on the test machine (fresh data dir, `--hidden`): first frame after
  ~5.5 s (was ~7.5 s); title screen ready after ~14.5 s (was ~31 s).
* `--profile` attributes samples in JIT code to the guest ARM64 block they came
  from (via a perf-map hook patched into dynarmic, `patches/`).

## Status

Verified with 4.9.28163 on an RTX 5080 / Core Ultra 9 285K:

* All four libraries load, relocate and run their initializers; `JNI_OnLoad`
  registers Unity's natives.
* Unity and il2cpp boot, read `assets\bin\Data`, create a Vulkan device and
  swapchain, and reach the title screen and Legal Terms dialog about 16 s after
  launch; menus and levels run at 60 fps.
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

* Further performance work (JIT translation is per guest thread and starts cold
  on every launch), keyboard text input, multi-touch/gestures, and broader
  testing of gameplay and saves.
* Story cutscenes (`assets\Cutscenes`) use the same path as the tutorial videos
  but have not been reached in a test run yet.
* The Apple GameKit/CloudKit plugins that the MetalBridge build references are
  unavailable on Android too and report `DllNotFoundException` in the log.

## Regenerating bridge tables

`src/gl_funcs.inc` and `src/vk_funcs.inc` list the bridged GLES/Vulkan entry
points. After a configure, regenerate them with:

```powershell
python tools\gen_gl_funcs.py build\khronos
python tools\gen_vk_funcs.py build\_deps\vulkan_headers-src\include
```

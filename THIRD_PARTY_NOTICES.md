# Third-party notices

`abreloaded_win.exe` statically links the libraries below (including SDL2).
They are downloaded at configure time (CMake FetchContent, pinned commits) and are not
part of this repository. The release executable embeds each license text; print them with `abreloaded_win.exe --licenses`.

| Library | Use | License |
| --- | --- | --- |
| [dynarmic](https://github.com/azahar-emu/dynarmic) | ARM64 JIT (with its bundled fmt, mcl, robin-map, xbyak, Zydis, Zycore) | 0BSD (fmt: MIT, mcl: MIT, robin-map: MIT, xbyak: BSD-3-Clause, Zydis/Zycore: MIT) |
| [SDL2](https://github.com/libsdl-org/SDL) 2.32.10 | Window, input, audio | zlib |
| [zlib](https://github.com/madler/zlib) 1.3.1 | Guest `inflate`/`deflate` | zlib |
| [astc-encoder](https://github.com/ARM-software/astc-encoder) 5.7.1 | Native ASTC texture decoding, launcher artwork | Apache-2.0 |
| [lz4](https://github.com/lz4/lz4) 1.10.0 | Native LZ4 decompression | BSD-2-Clause |
| [Boost](https://www.boost.org/) 1.87 (headers) | Used by dynarmic | BSL-1.0 |
| [Vulkan-Headers](https://github.com/KhronosGroup/Vulkan-Headers) | Vulkan bridge declarations | Apache-2.0 / MIT |
| Khronos EGL / GLES headers | GLES bridge declarations | MIT / Apache-2.0 |

`patches/dynarmic_perf_map.cpp` is a modified copy of dynarmic's `perf_map.cpp` (0BSD).

Angry Birds and all related game code, artwork, audio and names belong to Rovio
Entertainment. This project is not affiliated with or endorsed by Rovio or Unity.

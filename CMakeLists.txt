# Angry Birds Reloaded -- Windows x64 wrapper.
#
# Runs the ARM64 Android libraries (libmain/libunity/libil2cpp) from the
# user's own extracted APK under the dynarmic A64 JIT. Nothing from the game is
# built or bundled here. See README.md.
cmake_minimum_required(VERSION 3.25)
project(abreloaded_win VERSION 1.0.2 LANGUAGES C CXX)

# Release builds link the C/C++ runtime statically so the exe runs without the Visual C++
# redistributable. Applied to every fetched dependency too (CMP0091 forced on for them).
option(ABR_STATIC_CRT "Link the MSVC runtime statically" OFF)
if(ABR_STATIC_CRT)
  set(CMAKE_POLICY_DEFAULT_CMP0091 NEW)
  set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8 OR NOT WIN32)
  message(FATAL_ERROR "abreloaded_win targets 64-bit Windows (x64) only")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "" FORCE)
endif()
if(MSVC)
  # CMake's RelWithDebInfo uses /Ob1, which inlines almost nothing; dynarmic's compiler (tiny
  # register-allocator and hash-map helpers) is markedly faster with full inlining.
  foreach(lang C CXX)
    string(REPLACE "/Ob1" "/Ob2" CMAKE_${lang}_FLAGS_RELWITHDEBINFO "${CMAKE_${lang}_FLAGS_RELWITHDEBINFO}")
  endforeach()
endif()

include(FetchContent)
set(FETCHCONTENT_QUIET OFF)
if(POLICY CMP0169)
  cmake_policy(SET CMP0169 OLD) # allow FetchContent_Populate for header-only Boost
endif()

# ---- Boost (headers only; dynarmic needs icl + variant) ---------------------
# CMake 4 removed FindBoost, so expose the extracted headers through a tiny
# BoostConfig.cmake that defines Boost::boost / Boost::headers.
FetchContent_Declare(boost_headers
  URL https://github.com/boostorg/boost/releases/download/boost-1.87.0/boost-1.87.0-b2-nodocs.tar.xz
  URL_HASH SHA256=3abd7a51118a5dd74673b25e0a3f0a4ab1752d8d618f4b8cea84a603aeecc680
  DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
FetchContent_GetProperties(boost_headers)
if(NOT boost_headers_POPULATED)
  FetchContent_Populate(boost_headers)
endif()
set(ABR_BOOST_SHIM_DIR "${CMAKE_BINARY_DIR}/boost-shim")
file(WRITE "${ABR_BOOST_SHIM_DIR}/BoostConfig.cmake"
"set(Boost_FOUND TRUE)
set(Boost_VERSION 1.87.0)
set(Boost_INCLUDE_DIRS \"${boost_headers_SOURCE_DIR}\")
if(NOT TARGET Boost::headers)
  add_library(Boost::headers INTERFACE IMPORTED GLOBAL)
  set_target_properties(Boost::headers PROPERTIES INTERFACE_INCLUDE_DIRECTORIES \"${boost_headers_SOURCE_DIR}\")
endif()
if(NOT TARGET Boost::boost)
  add_library(Boost::boost INTERFACE IMPORTED GLOBAL)
  set_target_properties(Boost::boost PROPERTIES INTERFACE_LINK_LIBRARIES Boost::headers)
endif()
")
file(WRITE "${ABR_BOOST_SHIM_DIR}/BoostConfigVersion.cmake"
"set(PACKAGE_VERSION 1.87.0)
set(PACKAGE_VERSION_COMPATIBLE TRUE)
")
set(Boost_DIR "${ABR_BOOST_SHIM_DIR}" CACHE PATH "" FORCE)

# ---- dynarmic (A64 frontend, x64 backend) ----------------------------------
set(DYNARMIC_FRONTENDS "A64" CACHE STRING "" FORCE)
set(DYNARMIC_TESTS OFF CACHE BOOL "" FORCE)
set(DYNARMIC_WARNINGS_AS_ERRORS OFF CACHE BOOL "" FORCE)
set(DYNARMIC_USE_PRECOMPILED_HEADERS OFF CACHE BOOL "" FORCE)
set(DYNARMIC_USE_BUNDLED_EXTERNALS ON CACHE BOOL "" FORCE)
FetchContent_Declare(dynarmic
  GIT_REPOSITORY https://github.com/azahar-emu/dynarmic.git
  GIT_TAG a46601580d5512d324104f985b5f0209dc980ddc
  GIT_SUBMODULES externals/fmt externals/mcl externals/robin-map externals/xbyak
                 externals/zycore externals/zydis
  EXCLUDE_FROM_ALL)
FetchContent_MakeAvailable(dynarmic)
# Local adjustments to the fetched dynarmic sources (idempotent):
#  * perf_map.cpp: forward JIT block registrations to a hook (used by --profile).
#  * a64_interface.cpp: skip the IR VerificationPass, a consistency check that runs on every
#    compiled block in release builds and only slows translation down.
configure_file("${CMAKE_CURRENT_SOURCE_DIR}/patches/dynarmic_perf_map.cpp"
  "${dynarmic_SOURCE_DIR}/src/dynarmic/backend/x64/perf_map.cpp" COPYONLY)
set(_abr_a64if "${dynarmic_SOURCE_DIR}/src/dynarmic/backend/x64/a64_interface.cpp")
file(READ "${_abr_a64if}" _abr_src)
string(REPLACE "        Optimization::VerificationPass(ir_block);\n" "" _abr_patched "${_abr_src}")
if(NOT _abr_patched STREQUAL _abr_src)
  file(WRITE "${_abr_a64if}" "${_abr_patched}")
endif()

# ---- SDL2 (window, GLES context, input, audio) -----------------------------
# Linked statically (zlib license) so abreloaded_win.exe is the only file needed.
set(SDL_SHARED OFF CACHE BOOL "" FORCE)
set(SDL_STATIC ON CACHE BOOL "" FORCE)
set(SDL_TEST OFF CACHE BOOL "" FORCE)
set(SDL2_DISABLE_SDL2MAIN ON CACHE BOOL "" FORCE)
FetchContent_Declare(SDL2
  GIT_REPOSITORY https://github.com/libsdl-org/SDL.git
  GIT_TAG 5d249570393f7a37e037abf22cd6012a4cc56a71 # release-2.32.10
  EXCLUDE_FROM_ALL)
FetchContent_MakeAvailable(SDL2)

# ---- zlib (guest inflate* imports are bridged to it) -----------------------
set(ZLIB_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
FetchContent_Declare(zlib
  GIT_REPOSITORY https://github.com/madler/zlib.git
  GIT_TAG 51b7f2abdade71cd9bb0e7a373ef2610ec6f9daf # v1.3.1
  EXCLUDE_FROM_ALL)
FetchContent_MakeAvailable(zlib)

# ---- Vulkan headers (the host loader vulkan-1.dll is loaded at runtime via SDL) ----
FetchContent_Declare(vulkan_headers
  GIT_REPOSITORY https://github.com/KhronosGroup/Vulkan-Headers.git
  GIT_TAG 6802bb4733b63ed5efd3adb308a6c885ef180ea1 # vulkan-sdk-1.4.363.0
  GIT_SHALLOW FALSE)
FetchContent_GetProperties(vulkan_headers)
if(NOT vulkan_headers_POPULATED)
  FetchContent_Populate(vulkan_headers)
endif()

# ---- Khronos GLES/EGL headers (types/prototypes for the GLES bridge) -------
set(ABR_KHR_DIR "${CMAKE_BINARY_DIR}/khronos")
set(ABR_GL_REG "https://raw.githubusercontent.com/KhronosGroup/OpenGL-Registry/6af574a14089ccfee87efe230ebcdd8742859813")
set(ABR_EGL_REG "https://raw.githubusercontent.com/KhronosGroup/EGL-Registry/aa39a34729e6d20b0b982e279c351976a5c91075")
function(abr_fetch_header base hdr)
  if(NOT EXISTS "${ABR_KHR_DIR}/${hdr}")
    file(DOWNLOAD "${base}/api/${hdr}" "${ABR_KHR_DIR}/${hdr}" STATUS st TLS_VERIFY ON)
    list(GET st 0 rc)
    if(NOT rc EQUAL 0)
      file(REMOVE "${ABR_KHR_DIR}/${hdr}")
      message(FATAL_ERROR "Failed to download ${hdr}: ${st}")
    endif()
  endif()
endfunction()
foreach(hdr IN ITEMS GLES3/gl32.h GLES3/gl3platform.h GLES2/gl2ext.h GLES2/gl2platform.h)
  abr_fetch_header("${ABR_GL_REG}" "${hdr}")
endforeach()
foreach(hdr IN ITEMS KHR/khrplatform.h EGL/egl.h EGL/eglplatform.h EGL/eglext.h)
  abr_fetch_header("${ABR_EGL_REG}" "${hdr}")
endforeach()

# ---- astc-encoder (host decoding of the game's ASTC textures) ----------------
# The RTX/desktop Vulkan drivers have no ASTC support, so Unity decompresses every
# ASTC texture with its embedded astcenc on the CPU. src/astc.cpp redirects that to a
# native build of the same library.
set(ASTCENC_ISA_AVX2 ON CACHE BOOL "" FORCE)
set(ASTCENC_DECOMPRESSOR ON CACHE BOOL "" FORCE)
set(ASTCENC_CLI OFF CACHE BOOL "" FORCE)
set(ASTCENC_SHAREDLIB OFF CACHE BOOL "" FORCE)
set(ASTCENC_UNITTEST OFF CACHE BOOL "" FORCE)
FetchContent_Declare(astcenc
  GIT_REPOSITORY https://github.com/ARM-software/astc-encoder.git
  GIT_TAG 0affb51aaf0e0de3a8b038fa32487d59754a1eed # 5.7.1
  EXCLUDE_FROM_ALL)
FetchContent_MakeAvailable(astcenc)

# ---- lz4 (native replacement for libunity's LZ4_decompress_safe, see src/hotpaths.cpp) ----
FetchContent_Declare(lz4
  GIT_REPOSITORY https://github.com/lz4/lz4.git
  GIT_TAG ebb370ca83af193212df4dcbadcc5d87bc0de2f0 # v1.10.0
  GIT_SHALLOW FALSE)
FetchContent_GetProperties(lz4)
if(NOT lz4_POPULATED)
  FetchContent_Populate(lz4)
endif()
add_library(abr_lz4 STATIC "${lz4_SOURCE_DIR}/lib/lz4.c")
target_include_directories(abr_lz4 PUBLIC "${lz4_SOURCE_DIR}/lib")



# ---- wrapper ---------------------------------------------------------------
file(GLOB ABR_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp")
add_executable(abreloaded_win ${ABR_SOURCES})
target_include_directories(abreloaded_win PRIVATE src "${ABR_KHR_DIR}" "${zlib_SOURCE_DIR}" "${zlib_BINARY_DIR}"
  "${vulkan_headers_SOURCE_DIR}/include")
target_compile_definitions(abreloaded_win PRIVATE ABR_VERSION="${PROJECT_VERSION}"
  NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS _CRT_NONSTDC_NO_WARNINGS)
target_link_libraries(abreloaded_win PRIVATE dynarmic SDL2::SDL2-static zlibstatic synchronization ws2_32 shlwapi
  mfplat mfreadwrite mfuuid ole32 dbghelp winmm astcdec-avx2-static abr_lz4 comctl32 gdiplus dwmapi uxtheme)
if(MSVC)
  target_compile_options(abreloaded_win PRIVATE /W3 /utf-8 /permissive- /Zc:preprocessor /bigobj)
  target_link_options(abreloaded_win PRIVATE /STACK:16777216
    "/MANIFESTDEPENDENCY:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'")
endif()

# ---- executable icon ---------------------------------------------------------------
# Taken from the user's own game at build time (-DABR_GAME_DIR=<extracted folder or .apk>,
# which build.ps1 fills in from -GameDir or the launcher's saved game). The generated
# .ico lives in the build directory only; without the game files the exe has no icon.
set(ABR_GAME_DIR "" CACHE PATH "Angry Birds Reloaded .apk or extracted APK folder (source of the exe icon)")
set(_abr_icon_png "${ABR_GAME_DIR}/res/mipmap-xxxhdpi-v4/app_icon.png")
set(_abr_icon_args -Png "${_abr_icon_png}")
if(ABR_GAME_DIR MATCHES "\\.[aA][pP][kK]$" AND NOT IS_DIRECTORY "${ABR_GAME_DIR}")
  set(_abr_icon_png "${ABR_GAME_DIR}")
  set(_abr_icon_args -Apk "${ABR_GAME_DIR}")
endif()
if(MSVC)
  enable_language(RC)
endif()
if(MSVC AND ABR_GAME_DIR AND EXISTS "${_abr_icon_png}")
  set(_abr_ico "${CMAKE_BINARY_DIR}/app_icon/app_icon.ico")
  set(_abr_rc "${CMAKE_BINARY_DIR}/app_icon/app_icon.rc")
  add_custom_command(OUTPUT "${_abr_ico}"
    COMMAND powershell -NoProfile -ExecutionPolicy Bypass -File "${CMAKE_CURRENT_SOURCE_DIR}/tools/make_icon.ps1"
            ${_abr_icon_args} -Out "${_abr_ico}"
    DEPENDS "${_abr_icon_png}" "${CMAKE_CURRENT_SOURCE_DIR}/tools/make_icon.ps1"
    COMMENT "Generating the executable icon from the game's app_icon.png")
  file(WRITE "${_abr_rc}" "1 ICON \"app_icon.ico\"\n")
  set_source_files_properties("${_abr_rc}" PROPERTIES OBJECT_DEPENDS "${_abr_ico}")
  target_sources(abreloaded_win PRIVATE "${_abr_rc}")
  message(STATUS "Executable icon: ${_abr_icon_png}")
else()
  message(STATUS "Executable icon: none (set ABR_GAME_DIR to the game .apk or an extracted APK folder)")
endif()

# ---- license texts ------------------------------------------------------------------
# The project's and every statically linked library's license, embedded so the single-file
# release carries them (printed by --licenses).
if(MSVC)
  set(_abr_lic_files
    "abreloaded_win|${CMAKE_CURRENT_SOURCE_DIR}/LICENSE"
    "Third-party notices|${CMAKE_CURRENT_SOURCE_DIR}/THIRD_PARTY_NOTICES.md"
    "dynarmic|${dynarmic_SOURCE_DIR}/LICENSE.txt"
    "fmt|${dynarmic_SOURCE_DIR}/externals/fmt/LICENSE"
    "mcl|${dynarmic_SOURCE_DIR}/externals/mcl/LICENSE"
    "robin-map|${dynarmic_SOURCE_DIR}/externals/robin-map/LICENSE"
    "xbyak|${dynarmic_SOURCE_DIR}/externals/xbyak/COPYRIGHT"
    "Zydis|${dynarmic_SOURCE_DIR}/externals/zydis/LICENSE"
    "Zycore|${dynarmic_SOURCE_DIR}/externals/zycore/LICENSE"
    "SDL2|${sdl2_SOURCE_DIR}/LICENSE.txt"
    "zlib|${zlib_SOURCE_DIR}/LICENSE"
    "astc-encoder|${astcenc_SOURCE_DIR}/LICENSE.txt"
    "LZ4|${lz4_SOURCE_DIR}/lib/LICENSE"
    "Boost|${boost_headers_SOURCE_DIR}/LICENSE_1_0.txt"
    "Vulkan-Headers|${vulkan_headers_SOURCE_DIR}/LICENSE.md")
  set(_abr_lic_text "")
  set(_abr_lic_deps "")
  foreach(_entry IN LISTS _abr_lic_files)
    string(REPLACE "|" ";" _parts "${_entry}")
    list(GET _parts 0 _title)
    list(GET _parts 1 _file)
    if(NOT EXISTS "${_file}")
      message(FATAL_ERROR "license file not found: ${_file}")
    endif()
    file(READ "${_file}" _txt)
    string(APPEND _abr_lic_text "==============================================================================\n"
                                "${_title}\n"
                                "==============================================================================\n\n${_txt}\n\n")
    list(APPEND _abr_lic_deps "${_file}")
  endforeach()
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${_abr_lic_deps})
  file(WRITE "${CMAKE_BINARY_DIR}/licenses/licenses.txt.in" "${_abr_lic_text}")
  configure_file("${CMAKE_BINARY_DIR}/licenses/licenses.txt.in" "${CMAKE_BINARY_DIR}/licenses/licenses.txt" COPYONLY)
  file(WRITE "${CMAKE_BINARY_DIR}/licenses/licenses.rc" "100 RCDATA \"licenses.txt\"\n")
  set_source_files_properties("${CMAKE_BINARY_DIR}/licenses/licenses.rc" PROPERTIES
    OBJECT_DEPENDS "${CMAKE_BINARY_DIR}/licenses/licenses.txt")
  target_sources(abreloaded_win PRIVATE "${CMAKE_BINARY_DIR}/licenses/licenses.rc")
endif()

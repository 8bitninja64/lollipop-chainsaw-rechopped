cmake_minimum_required(VERSION 3.24)
project(LollipopChainsawRecomp LANGUAGES CXX)

if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8 OR NOT (WIN32 OR CMAKE_SYSTEM_NAME STREQUAL "Linux"))
    message(FATAL_ERROR "Lollipop Chainsaw Rechopped requires 64-bit Windows or Linux")
endif()
if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
    message(FATAL_ERROR "Use Clang (Windows: the ClangCL toolset, -T ClangCL); generated code relies on Clang extensions")
endif()
# Linux: Direct3D 11 through DXVK-native, HLSL through vkd3d-shader, window/audio/input
# through SDL3 (tools/setup_linux_deps.sh builds them into build/deps-linux).
if(WIN32)
    set(LOLLIPOP_DEPS "${CMAKE_SOURCE_DIR}/build/deps")
else()
    set(LOLLIPOP_DEPS "${CMAKE_SOURCE_DIR}/build/deps-linux" CACHE PATH "Linux dependencies (tools/setup_linux_deps.sh)")
    set(LOLLIPOP_DXVK "${LOLLIPOP_DEPS}/dxvk")
    set(LOLLIPOP_VKD3D "${LOLLIPOP_DEPS}/vkd3d")
    # Windows types and the small Win32 calls the host code uses (runtime/platform/win32_compat.h).
    set(LOLLIPOP_COMPAT_OPTIONS -include "${CMAKE_SOURCE_DIR}/runtime/platform/win32_compat.h")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(CMAKE_GENERATOR MATCHES "Visual Studio")
    add_compile_options(/MP)
endif()

set(LOLLIPOP_GENERATED_DIR "${CMAKE_SOURCE_DIR}/build/generated" CACHE PATH "XenonRecomp output (tools/recompile.py)")
set(LOLLIPOP_SIMDE_DIR "${CMAKE_SOURCE_DIR}/../_Tools/XenonRecomp/thirdparty/simde" CACHE PATH "simde headers")
if(NOT EXISTS "${LOLLIPOP_SIMDE_DIR}/x86/avx.h")
    message(FATAL_ERROR "simde is missing at ${LOLLIPOP_SIMDE_DIR}: run tools/build.ps1 (or python tools/setup_generator.py)")
endif()
if(WIN32)
    add_compile_definitions(NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
    add_compile_options(/EHsc)
else()
    set(CMAKE_POSITION_INDEPENDENT_CODE ON)
    add_compile_options(-msse4.1 -g -fno-strict-aliasing)
endif()

# Translated game code: the game module (lollipop_game.dll, runtime/guest/module_abi.h),
# built when tools/recompile.py has generated its sources. Players build it on first start
# with tools/make_module.ps1, which must use the same flags.
if(EXISTS "${LOLLIPOP_GENERATED_DIR}/sources.cmake")
    include("${LOLLIPOP_GENERATED_DIR}/sources.cmake")
    add_library(lollipop_game SHARED ${LOLLIPOP_PPC_SOURCES} runtime/guest/module_rt.cpp)
    target_include_directories(lollipop_game PRIVATE "${LOLLIPOP_GENERATED_DIR}" "${CMAKE_SOURCE_DIR}/runtime/guest"
                               "${LOLLIPOP_SIMDE_DIR}")
    # Debugging: per-function entry counts (control commands countstart/countstop). Costs a
    # test in every guest call, so it is off by default.
    option(LOLLIPOP_ENTRY_COUNTS "Count guest function entries (debugging)" OFF)
    if(LOLLIPOP_ENTRY_COUNTS)
        target_compile_definitions(lollipop_game PRIVATE LOLLIPOP_ENTRY_COUNTS)
    endif()
    # Exact floating point; SSSE3 byte shuffles are exact and fast.
    if(WIN32)
        target_compile_options(lollipop_game PRIVATE /fp:strict /clang:-mssse3 /clang:-msse4.1 -Wno-everything /Z7)
        target_link_options(lollipop_game PRIVATE /DEBUG /OPT:REF /OPT:NOICF)
    else()
        target_compile_options(lollipop_game PRIVATE -ffp-model=strict -mssse3 -msse4.1 -Wno-everything -fvisibility=hidden)
        set_target_properties(lollipop_game PROPERTIES PREFIX "")  # lollipop_game.so
        # Its own symbols bind inside it (the runtime defines some of the same names).
        target_link_options(lollipop_game PRIVATE -Wl,-Bsymbolic -Wl,--no-undefined)
    endif()
endif()

# The F1 menu's "Buy me a coffee" mug (assets/ko-fi/README.md), built into the program.
set(LOLLIPOP_MUG "${CMAKE_SOURCE_DIR}/assets/ko-fi/rainbow-mug.png")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${LOLLIPOP_MUG}")
file(READ "${LOLLIPOP_MUG}" LOLLIPOP_MUG_BYTES HEX)
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," LOLLIPOP_MUG_BYTES "${LOLLIPOP_MUG_BYTES}")
file(CONFIGURE OUTPUT "${CMAKE_BINARY_DIR}/coffee_mug.cpp" @ONLY CONTENT [[#include <cstddef>
extern const unsigned char kCoffeeMugPng[] = {@LOLLIPOP_MUG_BYTES@};
extern const size_t kCoffeeMugPngSize = sizeof(kCoffeeMugPng);
]])

# Kernel, devices and host integration. An object library: the host functions register
# themselves by name (runtime/guest/host.h), so no object may be dropped.
add_library(LollipopRuntime OBJECT
    runtime/kernel/memory.cpp
    runtime/kernel/fault.cpp
    runtime/platform/crypto.cpp
    runtime/kernel/xex.cpp
    runtime/kernel/kernel.cpp
    runtime/kernel/control.cpp
    runtime/kernel/script_trace.cpp
    runtime/kernel/option_menu.cpp
    runtime/kernel/host_profiler.cpp
    runtime/host/settings.cpp
    runtime/host/settings_page.cpp
    runtime/host/aspect.cpp
    runtime/host/input.cpp
    runtime/host/gamepad.cpp
    runtime/host/overlay.cpp
    "${CMAKE_BINARY_DIR}/coffee_mug.cpp"
    runtime/host/menu_look.cpp runtime/host/pad_picture.cpp
    runtime/host/launcher_art.cpp
    runtime/host/launcher_link.cpp
    runtime/host/trainer.cpp
    runtime/host/thong_mode.cpp
    runtime/host/frame_pacing.cpp
    runtime/host/update_check.cpp
    runtime/kernel/kernel_data.cpp
    runtime/kernel/format.cpp
    runtime/kernel/imports_ke.cpp
    runtime/kernel/imports_rtl.cpp
    runtime/kernel/imports_io.cpp
    runtime/kernel/imports_xam.cpp
    runtime/kernel/imports_net.cpp
    runtime/kernel/mmio_fault.cpp
    runtime/kernel/host_registry.cpp
    runtime/kernel/module_loader.cpp
    runtime/kernel/xdvdfs.cpp
    runtime/gpu/null_gpu.cpp
    runtime/gpu/disc_shaders.cpp
    runtime/gpu/shader_prepare.cpp
    runtime/gpu/d3d11/renderer.cpp
    runtime/gpu/d3d11/xenos_backend.cpp
    runtime/gpu/d3d11/texture_cache.cpp
    runtime/gpu/d3d11/post_effects.cpp
    runtime/audio/audio_driver.cpp
    runtime/audio/xma.cpp)
target_include_directories(LollipopRuntime PUBLIC "${CMAKE_SOURCE_DIR}/runtime" "${LOLLIPOP_SIMDE_DIR}")
# libmspack's LZX decoder (LGPL-2.1, from the XenonRecomp checkout) reads the game's
# compressed packages for shader prefetching (runtime/gpu/disc_shaders.cpp).
set(LOLLIPOP_MSPACK_DIR "${CMAKE_SOURCE_DIR}/../_Tools/XenonRecomp/thirdparty/libmspack/libmspack/mspack" CACHE PATH "libmspack sources")
if(NOT EXISTS "${LOLLIPOP_MSPACK_DIR}/lzxd.c")
    message(FATAL_ERROR "libmspack is missing at ${LOLLIPOP_MSPACK_DIR}: run tools/build.ps1 (or python tools/setup_generator.py)")
endif()
# Windows build directories configure clang-cl only: its C mode (/TC) builds these two files as
# CXX sources. clang++ refuses -x c with the C++ standard flag, so Linux enables C instead.
set(LOLLIPOP_MSPACK_SOURCES "${LOLLIPOP_MSPACK_DIR}/lzxd.c" "${LOLLIPOP_MSPACK_DIR}/system.c")
if(MSVC)
    set_source_files_properties(${LOLLIPOP_MSPACK_SOURCES} PROPERTIES LANGUAGE CXX)
else()
    enable_language(C)
endif()
add_library(LollipopMspack STATIC ${LOLLIPOP_MSPACK_SOURCES})
target_include_directories(LollipopMspack PUBLIC "${LOLLIPOP_MSPACK_DIR}")
if(MSVC)
    target_compile_options(LollipopMspack PRIVATE /TC /w)
else()
    target_compile_options(LollipopMspack PRIVATE -w)
endif()
target_link_libraries(LollipopRuntime PUBLIC LollipopMspack)
target_include_directories(LollipopRuntime PRIVATE "${LOLLIPOP_MSPACK_DIR}")
# Translation-cache invalidation is automatic, including decoder/prelude/header changes.
file(GLOB shader_inputs CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/runtime/gpu/xenos/*.cpp" "${CMAKE_SOURCE_DIR}/runtime/gpu/xenos/*.h")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${shader_inputs})
set(shader_fingerprint_input "${CMAKE_SYSTEM_NAME};${CMAKE_CXX_COMPILER_ID};${CMAKE_CXX_COMPILER_VERSION}")
foreach(shader_input IN LISTS shader_inputs)
    file(SHA256 "${shader_input}" shader_input_hash)
    string(APPEND shader_fingerprint_input ";${shader_input_hash}")
endforeach()
string(SHA256 LOLLIPOP_SHADER_FINGERPRINT "${shader_fingerprint_input}")
configure_file(tools/shader_fingerprint.h.in "${CMAKE_CURRENT_BINARY_DIR}/shader_fingerprint.h" @ONLY)
target_include_directories(LollipopRuntime PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
if(WIN32)
    target_compile_options(LollipopRuntime PRIVATE /clang:-msse4.1 -Wno-unused-parameter /Z7)
else()
    target_sources(LollipopRuntime PRIVATE runtime/platform/d3dcompile_vkd3d.cpp runtime/platform/window_sdl.cpp)
    target_compile_options(LollipopRuntime PRIVATE -Wno-unused-parameter ${LOLLIPOP_COMPAT_OPTIONS})
endif()
# The version the F1 menu's updater compares with the latest release: the tag for releases.
set(_tenchu_version "dev")
if(DEFINED ENV{LOLLIPOP_VERSION} AND NOT "$ENV{LOLLIPOP_VERSION}" STREQUAL "")
    set(_tenchu_version "$ENV{LOLLIPOP_VERSION}")
endif()
set(LOLLIPOP_VERSION "${_tenchu_version}" CACHE STRING "Version of this build (a release tag such as v0.2.0)")
set_source_files_properties(runtime/host/update_check.cpp PROPERTIES COMPILE_DEFINITIONS "LOLLIPOP_VERSION=\"${LOLLIPOP_VERSION}\"")
if(WIN32)
    target_link_libraries(LollipopRuntime PUBLIC LollipopXenos winhttp bcrypt xinput winmm shell32 ole32 d3d11 dxgi d3dcompiler xaudio2 dbghelp)
else()
    # DXVK-native (d3d11, dxgi and their Windows-compatible headers) and vkd3d-shader.
    if(NOT EXISTS "${LOLLIPOP_DXVK}/include/dxvk/d3d11.h" OR NOT EXISTS "${LOLLIPOP_VKD3D}/include/vkd3d/vkd3d_shader.h")
        message(FATAL_ERROR "DXVK-native or vkd3d is missing in ${LOLLIPOP_DEPS}: run tools/setup_linux_deps.sh")
    endif()
    target_include_directories(LollipopRuntime PUBLIC "${LOLLIPOP_DXVK}/include/dxvk" "${LOLLIPOP_VKD3D}/include/vkd3d")
    target_link_libraries(LollipopRuntime PUBLIC LollipopXenos "${LOLLIPOP_DXVK}/lib/libdxvk_d3d11.so"
        "${LOLLIPOP_DXVK}/lib/libdxvk_dxgi.so" "${LOLLIPOP_VKD3D}/lib/libvkd3d-shader.so" dl pthread)
endif()

# FFmpeg (XMA and WMV decoding), built by tools/build_xma_codec.py.
set(LOLLIPOP_FFMPEG "${LOLLIPOP_DEPS}/ffmpeg")
if(NOT EXISTS "${LOLLIPOP_FFMPEG}/include/libavcodec/avcodec.h")
    message(FATAL_ERROR "FFmpeg is missing: run python tools/build_xma_codec.py")
endif()
target_include_directories(LollipopRuntime PUBLIC "${LOLLIPOP_FFMPEG}/include")
if(WIN32)
    target_link_libraries(LollipopRuntime PUBLIC
        "${LOLLIPOP_FFMPEG}/lib/avcodec-tenchu.lib" "${LOLLIPOP_FFMPEG}/lib/avutil-tenchu.lib"
        "${LOLLIPOP_FFMPEG}/lib/avformat-tenchu.lib")
    file(GLOB LOLLIPOP_FFMPEG_DLLS "${LOLLIPOP_FFMPEG}/bin/*.dll")
else()
    target_link_libraries(LollipopRuntime PUBLIC
        "${LOLLIPOP_FFMPEG}/lib/libavcodec-tenchu.so" "${LOLLIPOP_FFMPEG}/lib/libavutil-tenchu.so"
        "${LOLLIPOP_FFMPEG}/lib/libavformat-tenchu.so")
    file(GLOB LOLLIPOP_FFMPEG_DLLS "${LOLLIPOP_FFMPEG}/lib/lib*-tenchu.so.*" "${LOLLIPOP_DXVK}/lib/libdxvk_d3d11.so.0"
        "${LOLLIPOP_DXVK}/lib/libdxvk_dxgi.so.0" "${LOLLIPOP_VKD3D}/lib/libvkd3d-shader.so.1")
endif()

# Dear ImGui (F1 menu), fetched by tools/fetch_imgui.py.
set(LOLLIPOP_IMGUI "${CMAKE_SOURCE_DIR}/build/deps/imgui")
if(NOT EXISTS "${LOLLIPOP_IMGUI}/imgui.h")
    message(FATAL_ERROR "Dear ImGui is missing: run python tools/fetch_imgui.py")
endif()
add_library(LollipopImGui STATIC
    ${LOLLIPOP_IMGUI}/imgui.cpp ${LOLLIPOP_IMGUI}/imgui_draw.cpp ${LOLLIPOP_IMGUI}/imgui_tables.cpp
    ${LOLLIPOP_IMGUI}/imgui_widgets.cpp ${LOLLIPOP_IMGUI}/backends/imgui_impl_dx11.cpp)
if(WIN32)
    target_sources(LollipopImGui PRIVATE ${LOLLIPOP_IMGUI}/backends/imgui_impl_win32.cpp)
else()
    target_sources(LollipopImGui PRIVATE ${LOLLIPOP_IMGUI}/backends/imgui_impl_sdl3.cpp)
    target_include_directories(LollipopImGui PRIVATE "${LOLLIPOP_DXVK}/include/dxvk" "${LOLLIPOP_DEPS}/SDL3/include")
endif()
target_include_directories(LollipopImGui PUBLIC "${LOLLIPOP_IMGUI}")
# The menu reads controllers itself (SDL); the Win32 backend's XInput polling stays out.
target_compile_definitions(LollipopImGui PUBLIC IMGUI_IMPL_WIN32_DISABLE_GAMEPAD)
target_compile_options(LollipopImGui PRIVATE -Wno-everything)
target_link_libraries(LollipopRuntime PUBLIC LollipopImGui)

# SDL3 (game controllers), fetched by tools/fetch_sdl.py.
set(LOLLIPOP_SDL "${LOLLIPOP_DEPS}/SDL3")
if(NOT EXISTS "${LOLLIPOP_SDL}/include/SDL3/SDL.h")
    message(FATAL_ERROR "SDL3 is missing: run python tools/fetch_sdl.py (Linux: tools/setup_linux_deps.sh)")
endif()
target_include_directories(LollipopRuntime PUBLIC "${LOLLIPOP_SDL}/include")
if(WIN32)
    target_link_libraries(LollipopRuntime PUBLIC "${LOLLIPOP_SDL}/lib/x64/SDL3.lib")
    list(APPEND LOLLIPOP_FFMPEG_DLLS "${LOLLIPOP_SDL}/lib/x64/SDL3.dll")
else()
    target_link_libraries(LollipopRuntime PUBLIC "${LOLLIPOP_SDL}/lib/libSDL3.so")
    list(APPEND LOLLIPOP_FFMPEG_DLLS "${LOLLIPOP_SDL}/lib/libSDL3.so.0")
endif()
list(APPEND LOLLIPOP_FFMPEG_DLLS "${CMAKE_SOURCE_DIR}/assets/gamecontrollerdb.txt")

add_executable(LollipopChainsaw app/main.cpp app/boot.cpp app/prepare_shaders.cpp)
if(WIN32)
    target_sources(LollipopChainsaw PRIVATE app/LollipopChainsaw.manifest)
    target_link_libraries(LollipopChainsaw PRIVATE LollipopRuntime comdlg32)
else()
    target_link_libraries(LollipopChainsaw PRIVATE LollipopRuntime)
    target_sources(LollipopChainsaw PRIVATE app/first_start_linux.cpp)
    target_compile_options(LollipopChainsaw PRIVATE ${LOLLIPOP_COMPAT_OPTIONS})
    # The libraries sit next to the executable.
    set_target_properties(LollipopChainsaw PROPERTIES BUILD_RPATH "$ORIGIN" INSTALL_RPATH "$ORIGIN")
endif()
if(TARGET lollipop_game)
    add_dependencies(LollipopChainsaw lollipop_game)
endif()
add_custom_command(TARGET LollipopChainsaw POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${LOLLIPOP_FFMPEG_DLLS} "$<TARGET_FILE_DIR:LollipopChainsaw>")
# Translated code recurses deeply on the host stack (Linux: guest threads get their own size).
if(WIN32)
    target_link_options(LollipopChainsaw PRIVATE /STACK:16777216 /DEBUG /OPT:REF /OPT:NOICF
        /PDBALTPATH:%_PDB%)  # no build path of this PC in the shipped file
endif()

# Shader microcode tools.
add_library(LollipopXenos STATIC runtime/gpu/xenos/ucode.cpp runtime/gpu/xenos/translator.cpp
    runtime/gpu/xenos/vertex_templates.cpp runtime/gpu/xenos/dxbc_emitter.cpp)
target_include_directories(LollipopXenos PUBLIC "${CMAKE_SOURCE_DIR}/runtime")
if(NOT WIN32)
    target_include_directories(LollipopXenos PUBLIC "${LOLLIPOP_DXVK}/include/dxvk")
    target_compile_options(LollipopXenos PRIVATE ${LOLLIPOP_COMPAT_OPTIONS})
endif()
if(WIN32)
    add_executable(XenosDisasm tools/xenos_disasm/main.cpp)
    target_link_libraries(XenosDisasm PRIVATE LollipopXenos d3dcompiler)
endif()

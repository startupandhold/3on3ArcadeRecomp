# nhl3on3 - ReXGlue Recompiled Project
#
# The SDK package provides rexglue_project and the rexglue_setup_* functions.

cmake_minimum_required(VERSION 3.25)
project(nhl3on3 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# The Windows clang presets leave the per-config flags empty, which builds the
# host code at -O0.
add_compile_options($<$<CONFIG:RelWithDebInfo>:-O2>)

# Release is the shipping build: ThinLTO over the host code and a portable
# x86-64-v3 (AVX2) target. Never -march=native: on AMD it enables SSE4a, whose
# EXTRQ/INSERTQ crash on Intel CPUs.
set(NHL3ON3_RELEASE_ARCH "x86-64-v3" CACHE STRING "-march for Release builds")
add_compile_options(
    $<$<CONFIG:Release>:-O3>
    $<$<CONFIG:Release>:-DNDEBUG>
    $<$<CONFIG:Release>:-march=${NHL3ON3_RELEASE_ARCH}>
    $<$<CONFIG:Release>:-flto=thin>)
add_link_options($<$<CONFIG:Release>:-flto=thin>)

if (REXSDK_DIR)
  add_subdirectory("${REXSDK_DIR}" rexglue-sdk)
else ()
  find_package(rexglue 0.14.0 REQUIRED CONFIG)
endif ()
rexglue_project(nhl3on3 OUTPUT_DIR generated/default)

# Host sources. src/main.cpp stays on the executable.
set(NHL3ON3_HOST_SOURCES
    src/nhl3on3_config.cpp
    src/nhl3on3_guest.cpp
    src/nhl3on3_job_queue.cpp
    src/nhl3on3_settings.cpp
    src/nhl3on3_stfs.cpp
    src/nhl3on3_ui_patch.cpp
    src/nhl3on3_username.cpp
    src/nhl3on3_roster.cpp
    src/nhl3on3_roster_fetch.cpp
    src/nhl3on3_ui.cpp
    src/nhl3on3_guest_log.cpp
    src/nhl3on3_save_trace.cpp
    src/nhl3on3_remote_pad.cpp
    src/xam_input_lock.cpp
    src/nhl3on3_dist_trace.cpp
    src/nhl3on3_lobby_link.cpp
    src/nhl3on3_lockstep_relay.cpp
    src/nhl3on3_match_link.cpp
    src/nhl3on3_team_lobby.cpp
    src/nhl3on3_audio.cpp
    src/nhl3on3_camera.cpp
    src/nhl3on3_display.cpp
    src/nhl3on3_gpu_pending.cpp
    src/nhl3on3_d3d_spike.cpp
    src/nhl3on3_native_renderer.cpp
    src/nhl3on3_gpu_d3d12.cpp
    src/nhl3on3_gpu_vulkan.cpp
    src/nhl3on3_shader_library.cpp
    src/nhl3on3_chat_keyboard.cpp
    src/nhl3on3_vr.cpp
    src/nhl3on3_net.cpp
    src/nhl3on3_win_condition.cpp
    src/nhl3on3_items.cpp
    src/nhl3on3_window_keys.cpp
)

# Not yet ported to the 0.14 SDK; see the migration notes in the README.
set(NHL3ON3_PENDING_SOURCES
    src/nhl3on3_widescreen.cpp
)

# OBJECT and never STATIC, an archive drops the REX_EXPORT symbols.
add_library(nhl3on3_common OBJECT ${NHL3ON3_HOST_SOURCES})
rexglue_setup_host_library(nhl3on3_common)

# The native renderer reuses the SDK's Xenos microcode parser and texture layout code, and builds
# its shader compiler for Vulkan (glslang, with HLSL input). Those are not in the SDK package, so
# this needs a source tree of the same SDK commit, with its submodules; it need not be built.
# A rexglue-sdk-0.14.0 folder beside this one is found by itself, any other is given with
# NHL3ON3_SDK_SOURCE. Without one the native renderer is not built.
get_filename_component(_sdk_source "${CMAKE_CURRENT_SOURCE_DIR}/../rexglue-sdk-0.14.0" ABSOLUTE)
if(NOT EXISTS "${_sdk_source}/src/xenos/ucode.cpp")
  set(_sdk_source "")
endif()
set(NHL3ON3_SDK_SOURCE "${_sdk_source}" CACHE PATH "ReXGlue SDK source tree, for the native renderer")
if(NHL3ON3_SDK_SOURCE)
  if(NOT EXISTS "${NHL3ON3_SDK_SOURCE}/src/xenos/ucode.cpp" OR
     NOT EXISTS "${NHL3ON3_SDK_SOURCE}/thirdparty/glslang/CMakeLists.txt")
    message(FATAL_ERROR "NHL3ON3_SDK_SOURCE: no SDK sources with submodules in ${NHL3ON3_SDK_SOURCE}")
  endif()
  set(_xenos "${NHL3ON3_SDK_SOURCE}/src/xenos")
  set(_shader "${NHL3ON3_SDK_SOURCE}/src/gpu/xenos/pipeline/shader")
  add_library(nhl3on3_xenos STATIC
      ${_xenos}/format.cpp ${_xenos}/register.cpp ${_xenos}/register_file.cpp ${_xenos}/ucode.cpp
      ${_xenos}/texture_info.cpp ${_xenos}/texture_info_format.cpp ${_xenos}/texture_extent.cpp
      ${_xenos}/texture_layout.cpp ${_xenos}/texture_conversion.cpp
      ${_shader}/shader.cpp ${_shader}/translator.cpp ${_shader}/translator_disasm.cpp)
  rexglue_setup_host_library(nhl3on3_xenos)
  target_compile_options(nhl3on3_xenos PRIVATE -w)
  target_compile_definitions(nhl3on3_xenos PRIVATE REX_BUILDING_GPU_XENOS REX_GPU_XENOS_STATIC)
  target_include_directories(nhl3on3_xenos PRIVATE
      "${NHL3ON3_SDK_SOURCE}/src" "${NHL3ON3_SDK_SOURCE}"
      "${NHL3ON3_SDK_SOURCE}/thirdparty/renderdoc" "${NHL3ON3_SDK_SOURCE}/thirdparty/xxHash")
  target_precompile_headers(nhl3on3_xenos PRIVATE
      <algorithm> <array> <chrono> <cstddef> <cstdint> <cstring> <expected> <filesystem> <format>
      <functional> <memory> <mutex> <optional> <span> <string> <string_view> <unordered_map>
      <utility> <vector> <rex/platform.h> <rex/types.h> <rex/assert.h> <rex/logging/log_category.h>
      <rex/math.h> <rex/memory.h> <rex/xenos/fetch.h> <rex/xenos/format.h> <rex/xenos/packet.h>
      <rex/xenos/state.h> <rex/xenos/register.h> <rex/xenos/ucode.h>)

  target_sources(nhl3on3_common PRIVATE src/nhl3on3_xenos_hlsl.cpp
      "${NHL3ON3_SDK_SOURCE}/thirdparty/glslang/StandAlone/ResourceLimits.cpp")
  target_include_directories(nhl3on3_common PRIVATE "${NHL3ON3_SDK_SOURCE}/src" "${NHL3ON3_SDK_SOURCE}/thirdparty/xxHash")
  target_compile_definitions(nhl3on3_common PRIVATE NHL3ON3_HAS_SDK_INTERNALS=1 REX_GPU_XENOS_STATIC)
  target_link_libraries(nhl3on3_common PRIVATE nhl3on3_xenos)

  set(ENABLE_HLSL ON CACHE BOOL "" FORCE)
  set(ENABLE_OPT OFF CACHE BOOL "" FORCE)
  set(ENABLE_GLSLANG_BINARIES OFF CACHE BOOL "" FORCE)
  set(ENABLE_SPVREMAPPER OFF CACHE BOOL "" FORCE)
  set(SKIP_GLSLANG_INSTALL ON CACHE BOOL "" FORCE)
  set(CMAKE_POLICY_VERSION_MINIMUM 3.10)
  set(CMAKE_INSTALL_PREFIX_INITIALIZED_TO_DEFAULT OFF)  # or glslang changes the install prefix
  add_subdirectory("${NHL3ON3_SDK_SOURCE}/thirdparty/glslang" glslang EXCLUDE_FROM_ALL SYSTEM)
  target_link_libraries(nhl3on3_common PRIVATE glslang SPIRV)
  target_include_directories(nhl3on3_common SYSTEM PRIVATE
      "${NHL3ON3_SDK_SOURCE}/thirdparty/glslang"
      "${NHL3ON3_SDK_SOURCE}/thirdparty/Vulkan-Headers/include"
      "${NHL3ON3_SDK_SOURCE}/thirdparty/VulkanMemoryAllocator/include")
  target_compile_definitions(nhl3on3_common PRIVATE NHL3ON3_HAS_VULKAN=1)
  if(UNIX)
    target_link_libraries(nhl3on3_common PRIVATE ${CMAKE_DL_LIBS})
  endif()
endif()
if(WIN32)
    target_compile_definitions(nhl3on3_common PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()

if(WIN32)
    add_executable(nhl3on3 WIN32 src/main.cpp)
else()
    add_executable(nhl3on3 src/main.cpp)
endif()

rexglue_setup_target(nhl3on3)
target_link_libraries(nhl3on3 PRIVATE nhl3on3_common)
if(NHL3ON3_SDK_SOURCE)
    target_compile_definitions(nhl3on3 PRIVATE NHL3ON3_HAS_SDK_INTERNALS=1)
endif()

if(WIN32)
    target_compile_definitions(nhl3on3 PRIVATE _CRT_SECURE_NO_WARNINGS)
    target_link_libraries(nhl3on3 PRIVATE ws2_32)
    target_link_libraries(nhl3on3_common PRIVATE ws2_32 d3d12 dxgi d3dcompiler urlmon)
endif()

# VR (OpenXR): headers only; openxr_loader.dll is loaded at runtime when vr is on.
if(WIN32)
    target_include_directories(nhl3on3_common PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/thirdparty/openxr/include")
    add_custom_command(TARGET nhl3on3 POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/thirdparty/openxr/bin/openxr_loader.dll"
            $<TARGET_FILE_DIR:nhl3on3>
        VERBATIM)
endif()

# The window that asks for the online username, on every system: SDL3 (a shared
# library in the 0.14 SDK, staged beside the game) + Dear ImGui.
find_package(SDL3 CONFIG REQUIRED)
set(NHL3ON3_IMGUI "${CMAKE_CURRENT_SOURCE_DIR}/launcher/thirdparty/imgui")
add_executable(nhl3on3-username
    launcher/nhl3on3_username.cpp
    launcher/nhl3on3_launcher_window.cpp
    ${NHL3ON3_IMGUI}/imgui.cpp
    ${NHL3ON3_IMGUI}/imgui_draw.cpp
    ${NHL3ON3_IMGUI}/imgui_tables.cpp
    ${NHL3ON3_IMGUI}/imgui_widgets.cpp
    ${NHL3ON3_IMGUI}/backends/imgui_impl_sdl3.cpp
    ${NHL3ON3_IMGUI}/backends/imgui_impl_vulkan.cpp)
target_include_directories(nhl3on3-username BEFORE PRIVATE
    ${NHL3ON3_IMGUI} ${NHL3ON3_IMGUI}/backends
    "${CMAKE_CURRENT_SOURCE_DIR}/launcher/thirdparty/vulkan-headers")
target_compile_definitions(nhl3on3-username PRIVATE IMGUI_IMPL_VULKAN_NO_PROTOTYPES)
target_link_libraries(nhl3on3-username PRIVATE SDL3::SDL3)
# Text input for the game's on-screen keyboard (the SDK's window is SDL's).
target_link_libraries(nhl3on3_common PRIVATE SDL3::SDL3)
set_target_properties(nhl3on3-username PROPERTIES
    WIN32_EXECUTABLE ON
    BUILD_RPATH "$ORIGIN"
    INSTALL_RPATH "$ORIGIN"
    RUNTIME_OUTPUT_DIRECTORY $<TARGET_FILE_DIR:nhl3on3>)
add_dependencies(nhl3on3 nhl3on3-username)

# Settings launcher (writes nhl3on3.toml, which the game loads at startup).
add_executable(nhl3on3-launcher
    launcher/nhl3on3_launcher.cpp
    launcher/nhl3on3_launcher_window.cpp
    launcher/nhl3on3_updater.cpp
    ${NHL3ON3_IMGUI}/imgui.cpp
    ${NHL3ON3_IMGUI}/imgui_draw.cpp
    ${NHL3ON3_IMGUI}/imgui_tables.cpp
    ${NHL3ON3_IMGUI}/imgui_widgets.cpp
    ${NHL3ON3_IMGUI}/backends/imgui_impl_sdl3.cpp
    ${NHL3ON3_IMGUI}/backends/imgui_impl_vulkan.cpp)
target_include_directories(nhl3on3-launcher BEFORE PRIVATE
    ${NHL3ON3_IMGUI} ${NHL3ON3_IMGUI}/backends
    "${CMAKE_CURRENT_SOURCE_DIR}/launcher/thirdparty/vulkan-headers")
target_compile_definitions(nhl3on3-launcher PRIVATE IMGUI_IMPL_VULKAN_NO_PROTOTYPES)
set_target_properties(nhl3on3-launcher PROPERTIES
    WIN32_EXECUTABLE ON
    RUNTIME_OUTPUT_DIRECTORY $<TARGET_FILE_DIR:nhl3on3>)
if(WIN32)
    enable_language(RC)
    target_sources(nhl3on3-launcher PRIVATE
        launcher/nhl3on3_launcher_platform_win.cpp
        launcher/nhl3on3_launcher.rc)
    set_target_properties(nhl3on3-launcher PROPERTIES OUTPUT_NAME "NHL3on3 Launcher")
    target_link_libraries(nhl3on3-launcher PRIVATE SDL3::SDL3 winhttp bcrypt)
else()
    target_sources(nhl3on3-launcher PRIVATE launcher/nhl3on3_launcher_platform_posix.cpp)
    find_package(Threads REQUIRED)
    if(TARGET SDL3::SDL3-static)
        target_link_libraries(nhl3on3-launcher PRIVATE SDL3::SDL3-static Threads::Threads)
    else()
        target_link_libraries(nhl3on3-launcher PRIVATE SDL3::SDL3 Threads::Threads)
        add_custom_command(TARGET nhl3on3-launcher POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                $<TARGET_FILE:SDL3::SDL3>
                $<TARGET_FILE_DIR:nhl3on3-launcher>
            VERBATIM)
        set_target_properties(nhl3on3-launcher PROPERTIES
            BUILD_RPATH "$ORIGIN"
            INSTALL_RPATH "$ORIGIN")
    endif()
endif()
add_dependencies(nhl3on3 nhl3on3-launcher)

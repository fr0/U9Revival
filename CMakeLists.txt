cmake_minimum_required(VERSION 3.25)
project(U9Revival LANGUAGES C CXX)

if(NOT CMAKE_SIZEOF_VOID_P EQUAL 4)
  message(FATAL_ERROR "u9.exe is 32-bit: configure with -A Win32 (use the x86 preset).")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

add_compile_options(/W4 /permissive- /utf-8)
# Release keeps symbols (glide2x.pdb) so TraceFrames stack samples can be attributed inside our DLL;
# /OPT:REF,ICF restore the optimizations /DEBUG would otherwise turn off.
add_compile_options($<$<CONFIG:Release>:/Zi>)
add_link_options($<$<CONFIG:Release>:/DEBUG> $<$<CONFIG:Release>:/OPT:REF> $<$<CONFIG:Release>:/OPT:ICF>)
add_compile_definitions(WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE)

include(FetchContent)
FetchContent_Declare(minhook
  URL https://github.com/TsudaKageyu/minhook/archive/refs/tags/v1.3.3.tar.gz
  DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
FetchContent_GetProperties(minhook)
if(NOT minhook_POPULATED)
  FetchContent_Populate(minhook)
endif()
add_library(minhook STATIC
  ${minhook_SOURCE_DIR}/src/buffer.c
  ${minhook_SOURCE_DIR}/src/hook.c
  ${minhook_SOURCE_DIR}/src/trampoline.c
  ${minhook_SOURCE_DIR}/src/hde/hde32.c
)
set_target_properties(minhook PROPERTIES LINKER_LANGUAGE C)
target_compile_options(minhook PRIVATE /W0)
target_include_directories(minhook PUBLIC ${minhook_SOURCE_DIR}/include)

add_library(u9r_core STATIC
  src/core/log.cpp
  src/core/config.cpp
  src/core/iat.cpp
  src/core/hook.cpp
  src/core/crash_log.cpp
  src/core/hotkey.cpp
)
target_include_directories(u9r_core PUBLIC src)
target_link_libraries(u9r_core PUBLIC minhook)

add_library(glide2x SHARED
  src/glide2x/dllmain.cpp
  src/glide2x/quest_trace.cpp
  src/glide2x/hit_trace.cpp
  src/glide2x/orb_target.cpp
  src/glide2x/game_text.cpp
  src/glide2x/quest_data.cpp
  src/glide2x/quest_log.cpp
  src/glide2x/quick_save.cpp
  src/glide2x/music.cpp
  src/glide2x/proxy.cpp
  src/glide2x/glide_api.cpp
  src/glide2x/renderer.cpp
  src/glide2x/post.cpp
  src/glide2x/shadows.cpp
  src/glide2x/taa.cpp
  src/glide2x/hbao.cpp
  src/glide2x/xegtao.cpp
  src/glide2x/water_sim.cpp
  src/glide2x/sky_sweep.cpp
  src/glide2x/planar.cpp
  src/glide2x/interp.cpp
  src/glide2x/interp_replay.cpp
  src/glide2x/anim.cpp
  src/glide2x/textures.cpp
  src/glide2x/world_probe.cpp
  src/glide2x/gpu_water.cpp
  src/glide2x/gpu_mesh.cpp
  src/glide2x/window_input.cpp
  src/glide2x/strafe.cpp
  src/glide2x/input_trace.cpp
  src/glide2x/input_inject.cpp
  src/glide2x/overlay.cpp
  src/glide2x/screenshot.cpp
  src/glide2x/camera_patch.cpp
  src/glide2x/cpu_patches.cpp
  src/glide2x/draw_distance.cpp
  src/glide2x/actor_check.cpp
  src/glide2x/memory_log.cpp
  src/glide2x/d3d_account.cpp
  src/glide2x/texture_slots.cpp
  src/glide2x/frame_trace.cpp
  src/glide2x/game_timing.cpp
  src/glide2x/mesh_path.cpp
  src/glide2x/lighting_budget.cpp
  src/glide2x/night_lights.cpp
  src/glide2x/actor_height.cpp
  src/glide2x/npc_placement.cpp
  src/glide2x/sail_guard.cpp
  src/glide2x/bind_ritual.cpp
  src/glide2x/shader_cache.cpp
  src/glide2x/respawn.cpp
  src/glide2x/rest_trace.cpp
  src/glide2x/shield.cpp
  src/glide2x/space_trace.cpp
  src/glide2x/interior_view.cpp
  src/glide2x/bench.cpp
  src/glide2x/collision_fast.cpp
  src/glide2x/sound_pump.cpp
  src/glide2x/cell_cache.cpp
  src/glide2x/object_fade.cpp
  src/glide2x/journal_live.cpp
  src/glide2x/activation_budget.cpp
  src/glide2x/resource_spin.cpp
  src/glide2x/pop_trace.cpp
  src/glide2x/follow_trace.cpp
  src/glide2x/camera_shake.cpp
  src/glide2x/combat_load.cpp
  src/glide2x/damage_numbers.cpp
  src/glide2x/glide2x.def
)
target_link_libraries(glide2x PRIVATE u9r_core imgui d3d11 dxgi d3dcompiler winmm shlwapi)

# u9revival_boot.dll: imported by the launcher's u9_laa.exe so it loads at process start, before the
# game reads its static data (glide2x.dll loads too late for that). Community patch 1.19h redirect only.
add_library(u9revival_boot SHARED src/boot/boot.cpp src/boot/community_patch.cpp src/core/iat.cpp src/boot/boot.def)
target_include_directories(u9revival_boot PRIVATE src)
target_link_libraries(u9revival_boot PRIVATE bcrypt)
# NVIDIA HBAO+ (SsaoMode=hbao): header only at build time, GFSDK_SSAO_D3D11.win32.dll loaded at run time.
target_include_directories(glide2x PRIVATE third_party/hbaoplus third_party/xegtao)
# [Debug] RenderDoc captures go to <repo>/re/captures (dev builds only).
target_compile_definitions(glide2x PRIVATE U9R_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
set_target_properties(glide2x PROPERTIES OUTPUT_NAME glide2x)

# U9Revival.exe: launcher window (Dear ImGui on D3D11) that writes u9revival.ini / Options.ini and
# starts u9_laa.exe.
FetchContent_Declare(imgui
  URL https://github.com/ocornut/imgui/archive/refs/tags/v1.91.9b.tar.gz
  DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
FetchContent_GetProperties(imgui)
if(NOT imgui_POPULATED)
  FetchContent_Populate(imgui)
endif()
add_library(imgui STATIC
  ${imgui_SOURCE_DIR}/imgui.cpp
  ${imgui_SOURCE_DIR}/imgui_draw.cpp
  ${imgui_SOURCE_DIR}/imgui_tables.cpp
  ${imgui_SOURCE_DIR}/imgui_widgets.cpp
  ${imgui_SOURCE_DIR}/backends/imgui_impl_win32.cpp
  ${imgui_SOURCE_DIR}/backends/imgui_impl_dx11.cpp
)
target_include_directories(imgui PUBLIC ${imgui_SOURCE_DIR} ${imgui_SOURCE_DIR}/backends)
target_compile_definitions(imgui PUBLIC IMGUI_DISABLE_DEMO_WINDOWS IMGUI_DISABLE_DEBUG_TOOLS)
target_compile_options(imgui PRIVATE /W0)

add_executable(U9Revival WIN32 src/launcher/main.cpp src/launcher/options.cpp src/launcher/art.cpp src/launcher/keymap.cpp
  src/launcher/launcher.rc)
target_compile_definitions(U9Revival PRIVATE UNICODE _UNICODE)
target_include_directories(U9Revival PRIVATE src)
target_link_libraries(U9Revival PRIVATE imgui d3d11 dxgi dwmapi windowscodecs ole32)

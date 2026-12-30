# sst_rematch - ReXGlue Recompiled Project

cmake_minimum_required(VERSION 3.25)
# The release version (GitHub release tag v<version>): bump it here for each release
project(sst_rematch VERSION 0.7.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(REXSDK_DIR "" CACHE PATH "ReXGlue SDK v0.12.0 source tree")

# macOS cross-compilation uses host-native rexglue, SPIR-V packs (SST_SPIRV_PACK_DIR)
# and Metal shader conversion tools, like the iOS build
set(SST_MAC_CROSS OFF)

if(APPLE AND NOT CMAKE_SYSTEM_NAME STREQUAL "iOS" AND CMAKE_OSX_ARCHITECTURES)
  string(TOLOWER "${CMAKE_HOST_SYSTEM_PROCESSOR}" _sst_host_cpu)

  if(_sst_host_cpu STREQUAL "amd64")
    set(_sst_host_cpu "x86_64")
  elseif(_sst_host_cpu STREQUAL "aarch64")
    set(_sst_host_cpu "arm64")
  endif()

  if(NOT _sst_host_cpu IN_LIST CMAKE_OSX_ARCHITECTURES)
    set(SST_MAC_CROSS ON)
    message(STATUS "sst_rematch: macOS ${CMAKE_OSX_ARCHITECTURES} built on ${_sst_host_cpu}: the build machine's own build supplies codegen and the SPIR-V packs")

    # Find rexglue from an existing host-native SDK build
    if(NOT REXGLUE_HOST_REXGLUE)
      if(_sst_host_cpu STREQUAL "x86_64")
        set(_sst_host_platform "mac-amd64")
      else()
        set(_sst_host_platform "mac-${_sst_host_cpu}")
      endif()

      file(GLOB _sst_host_rexglue "${CMAKE_CURRENT_SOURCE_DIR}/out/build/*/rexglue-sdk-sst/out/${_sst_host_platform}/rexglue" "${REXSDK_DIR}/out/${_sst_host_platform}/rexglue")

      if(_sst_host_rexglue)
        list(GET _sst_host_rexglue 0 _sst_host_rexglue)
        set(REXGLUE_HOST_REXGLUE "${_sst_host_rexglue}" CACHE FILEPATH "iOS / macOS for another CPU: a macOS / Linux build of the rexglue tool for the build machine, run for codegen during the build")
        message(STATUS "sst_rematch: codegen with the build machine's ${_sst_host_rexglue}")
      endif()
    endif()
  endif()
endif()
# Android: codegen runs the build machine's rexglue (from a Linux build of this tree), as for iOS; without one, generated/ is used as it is
if(ANDROID AND NOT REXGLUE_HOST_REXGLUE)
  file(GLOB _sst_host_rexglue "${CMAKE_CURRENT_SOURCE_DIR}/out/build/*/rexglue-sdk-sst/out/linux-amd64/rexglue" "${CMAKE_CURRENT_SOURCE_DIR}/out/build/*/rexglue-sdk-sst/out/linux-arm64/rexglue" "${REXSDK_DIR}/out/linux-*/rexglue")

  if(_sst_host_rexglue)
    list(GET _sst_host_rexglue 0 _sst_host_rexglue)
    set(REXGLUE_HOST_REXGLUE "${_sst_host_rexglue}" CACHE FILEPATH "iOS / Android / macOS for another CPU: a macOS / Linux build of the rexglue tool for the build machine, run for codegen during the build")
    message(STATUS "sst_rematch: Android codegen with the build machine's ${_sst_host_rexglue}")
  endif()
endif()

include(cmake/sdk_copy.cmake)

if(REXSDK_DIR)
  add_subdirectory("${REXSDK_DIR}" rexglue-sdk)
else()
  find_package(rexglue 0.12.0 REQUIRED CONFIG)
endif()

# Runs codegen (generated/default) as part of the build
rexglue_project(sst_rematch OUTPUT_DIR generated/default)

# iOS and Android (and a macOS build for another CPU) can't run codegen without a host rexglue tool, so they need generated/ from a desktop build
if((CMAKE_SYSTEM_NAME STREQUAL "iOS" OR ANDROID OR SST_MAC_CROSS) AND NOT REXGLUE_ENTRYPOINT_GENERATED_SOURCES)
  get_target_property(_sst_codegen_tool rex::rexglue IMPORTED_LOCATION)
  if(_sst_codegen_tool STREQUAL "/usr/bin/true")
    message(FATAL_ERROR "sst_rematch: generated/default has no recompiled code, and this build has no host rexglue tool to make it. "
                        "Copy the generated folder from a Windows, Linux or macOS build of this tree, or set REXGLUE_HOST_REXGLUE to a Linux / macOS rexglue")
  endif()
endif()

# Sources
set(SSTREMATCH_SOURCES
  src/main.cpp
  src/gpu/d3d_trace.cpp
  src/menu/graphics_menu.cpp
  src/menu/extras_settings.cpp
  src/menu/video_settings.cpp
  src/menu/video_page.cpp
  src/menu/natives.cpp
  src/menu/controls_page.cpp
  src/menu/script_start.cpp
  src/menu/scene_files.cpp
  src/menu/scene_hud_patches.cpp
  src/menu/scene_menu_patches.cpp
  src/menu/menu_texts.cpp
  src/menu/camera_aspect.cpp
  src/menu/achievements.cpp
  src/menu/language.cpp
  src/menu/port_text.cpp
  src/menu/pause_patch.cpp
  src/menu/restart.cpp
  src/menu/hud_anchor.cpp
  src/menu/scene_format.cpp
  src/menu/scene_widen.cpp
  src/menu/scene_rows.cpp
  src/menu/scene_settings_row.cpp
  src/menu/scene_achievements.cpp
  src/menu/script_asm.cpp
  src/menu/main_menu_quit.cpp
  src/menu/settings_row.cpp
  src/menu/vs_screen.cpp
  src/menu/touch_menus.cpp
  src/menu/touch/common.cpp
  src/menu/touch/main_menu.cpp
  src/menu/touch/char_select.cpp
  src/menu/touch/match_setup.cpp
  src/menu/touch/option_lists.cpp
  src/menu/touch/results.cpp
  src/menu/touch/pause_menu.cpp
  src/menu/touch/match_hud.cpp
  src/menu/touch/ball_hud.cpp
  src/menu/touch/message_box.cpp
  src/menu/touch/name_entry.cpp
  src/menu/touch/ball_menu.cpp
  src/menu/touch/mission_list.cpp
  src/menu/touch/generic_menus.cpp
  src/menu/touch/input_trace.cpp
  src/menu/planet_map.cpp
  src/menu/shadow_aspect.cpp
  src/movie/movie_debug.cpp
  src/movie/movie_audio.cpp
  src/movie/movie_native.cpp
  src/movie/movie_hw_apple.cpp
  src/movie/movie_hw_linux.cpp
  src/movie/movie_hw_android.cpp
  src/movie/movie_hw_win.cpp
  src/input/devices.cpp
  src/input/key_bindings.cpp
  src/input/touch_controls.cpp
  src/input/touch/common.cpp
  src/input/touch/layout.cpp
  src/input/touch/help_panel.cpp
  src/input/touch/layout_editor.cpp
  src/input/touch/menu_widgets.cpp
  src/input/touch/events.cpp
  src/input/touch/pad_state.cpp
  src/input/touch/pad_draw.cpp
  src/input/haptics.cpp
  src/game/court_collision.cpp
  src/game/frame_rate.cpp
  src/game/effects_reset.cpp
  src/game/music_trace.cpp
  src/game/ring_monitor_fritz.cpp
  src/game/virtua_squad_aim.cpp
  src/game/court_detail.cpp
  src/game/heap_guard.cpp
  src/game/hit_history_guard.cpp
  src/game/ball_trail.cpp
  src/debug/crash_log.cpp
  src/debug/thread_dump.cpp
  src/debug/guest_heaps.cpp
  src/perf/cpu_waits.cpp
  src/perf/thread_cpu.cpp
  src/perf/thermal.cpp
  src/debug/scene_guard.cpp
  src/input/cursor.cpp
  src/input/lightbar.cpp
  src/window/window_fit.cpp
)

# Where the recomp keeps its files
list(APPEND SSTREMATCH_SOURCES src/platform/paths.cpp src/platform/cvars.cpp)

# The native renderer uses D3D12 or Vulkan on Windows, Vulkan on Linux, Metal on iOS, Metal or Vulkan (MoltenVK) on macOS. SST_NATIVE_POSIX covers all but Windows...
# SST_NATIVE_LINUX / SST_NATIVE_MAC the parts that differ (iOS takes the macOS paths, plus SST_NATIVE_IOS)
if(UNIX)
  set(SST_NATIVE_POSIX ON)
else()
  set(SST_NATIVE_POSIX OFF)
endif()

if(SST_NATIVE_POSIX AND NOT APPLE AND NOT ANDROID)
  set(SST_NATIVE_LINUX ON)
else()
  set(SST_NATIVE_LINUX OFF)
endif()

# Android (presets android-arm64-*): the Linux C++ code paths (__linux__) plus __ANDROID__ for what differs, built as libmain.so for SDL's Java activity
# As for iOS, nothing built here can run on the build machine: no shader baking and no runtime DXC. The SPIR-V packs come from a Linux (or Windows Vulkan / macOS) build (SST_SPIRV_PACK_DIR)
if(SST_NATIVE_POSIX AND ANDROID)
  set(SST_NATIVE_ANDROID ON)
else()
  set(SST_NATIVE_ANDROID OFF)
endif()

if(SST_NATIVE_POSIX AND APPLE)
  set(SST_NATIVE_MAC ON)
else()
  set(SST_NATIVE_MAC OFF)
endif()

# iOS (preset ios-arm64-release): the macOS code paths (SST_NATIVE_MAC) plus SST_NATIVE_IOS for what differs
# Nothing built here can run on the Mac doing the build, so there is no shader baking and no DXC. The SPIR-V shader packs come from a macOS (or Linux / Windows Vulkan) build (SST_SPIRV_PACK_DIR), and only shaders in them are drawn
if(SST_NATIVE_MAC AND CMAKE_SYSTEM_NAME STREQUAL "iOS")
  set(SST_NATIVE_IOS ON)
else()
  set(SST_NATIVE_IOS OFF)
endif()

if(WIN32 OR SST_NATIVE_POSIX)
  # Game-thread capture (native, capture*, write_watch), render thread, renderer*
  list(APPEND SSTREMATCH_SOURCES
    src/gpu/native/native.cpp
    src/gpu/native/capture.cpp
    src/gpu/native/capture_textures.cpp
    src/gpu/native/capture_vertices.cpp
    src/gpu/native/capture_perf.cpp
    src/gpu/native/render_thread.cpp
    src/gpu/native/write_watch.cpp
    src/gpu/native/dxc.cpp
    src/gpu/native/gfx/hlsl_kernels.cpp
    src/gpu/native/renderer.cpp
    src/gpu/native/renderer_targets.cpp
    src/gpu/native/renderer_present.cpp
    src/gpu/native/renderer_pipelines.cpp
    src/gpu/native/renderer_draw.cpp
    src/gpu/native/renderer_vertices.cpp
    src/gpu/native/renderer_shaders.cpp
    src/gpu/native/renderer_constants.cpp
    src/gpu/native/renderer_textures.cpp
    src/gpu/native/renderer_geometry.cpp
    src/gpu/native/app_memory.cpp
    src/gpu/native/renderer_memexport.cpp
    src/gpu/native/renderer_gpu_memexport.cpp
    src/gpu/native/renderer_profile.cpp
    src/gpu/native/renderer_debug.cpp
    src/gpu/native/shader_cache.cpp
    src/gpu/native/vertex_format.cpp
    src/gpu/native/memexport.cpp
    src/gpu/native/memexport_blend.cpp
    src/gpu/native/memexport_gpu.cpp
    src/gpu/native/cpu_shader.cpp
    src/gpu/native/ucode_analysis.cpp
    src/gpu/native/texture_cache.cpp
    src/gpu/native/guest_watch.cpp
    src/gpu/native/hitch_profiler.cpp
    src/gpu/native/model_lod.cpp
    src/gpu/native/shadow_skip.cpp
    src/gpu/native/shadow_skip_hooks.cpp
    src/gpu/native/renderer_backdrop.cpp
    thirdparty/meshoptimizer/simplifier.cpp
    thirdparty/meshoptimizer/allocator.cpp
    src/gpu/native/prompts.cpp
    src/gpu/native/prompt_image.cpp
    src/gpu/native/prompt_keys.cpp
  )

  # D3D12: its backend, the DXGI present hook (VSync), device-removed diagnostics
  if(WIN32)
    list(APPEND SSTREMATCH_SOURCES
      src/gpu/native/gfx/d3d12/d3d12_gfx.cpp
      src/gpu/native/present_hook.cpp
      src/gpu/d3d12_setup.cpp
    )
  endif()

  # Vulkan backend of the native renderer (sst_gpu_api = vulkan) for all platforms other than iOS since iOS only has the Metal backend
  if(NOT SST_NATIVE_IOS)
    list(APPEND SSTREMATCH_SOURCES src/gpu/native/gfx/vulkan/vulkan_gfx.cpp)
    set(SST_VULKAN_RENDERER ON)
  else()
    set(SST_VULKAN_RENDERER OFF)
  endif()

  # Metal backend and the graphics driver's Metal provider (src/gpu/driver/metal_presenter.cpp): iOS's only one; macOS's on Apple silicon with macOS 15
  # The driver picks Vulkan / MoltenVK on other Macs, or with sst.gpu_api = vulkan
  if(SST_NATIVE_MAC)
    list(APPEND SSTREMATCH_SOURCES
      src/gpu/native/gfx/metal/metal_gfx.cpp
      src/gpu/native/gfx/metal/metal_shaders.cpp
      src/gpu/native/gfx/metal/metal_cpp.cpp
    )
    set(SST_METAL ON)
  else()
    set(SST_METAL OFF)
  endif()
else()
  list(APPEND SSTREMATCH_SOURCES src/gpu/native/native_stub.cpp)
endif()

# Android: the phone's GPU driver choice (stock or Turnip through adrenotools) and the launch glue
if(SST_NATIVE_ANDROID)
  list(APPEND SSTREMATCH_SOURCES src/platform/android_app.cpp src/gpu/driver/android_vulkan.cpp)
endif()

if(WIN32)
  list(APPEND SSTREMATCH_SOURCES icon/icon.rc)
  set_source_files_properties(icon/icon.rc PROPERTIES OBJECT_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/icon/icon.ico")
  add_executable(sst_rematch WIN32 ${SSTREMATCH_SOURCES})
elseif(SST_NATIVE_ANDROID)
  # SDL's Java activity loads libSDL3.so, then libmain.so, and calls its SDL_main (main.cpp includes SDL_main.h)
  add_library(sst_rematch SHARED ${SSTREMATCH_SOURCES})
  set_target_properties(sst_rematch PROPERTIES OUTPUT_NAME main)
  # The game's functions call each other directly: as exported functions of a shared library they went through its call table
  target_link_options(sst_rematch PRIVATE -Wl,-Bsymbolic-functions)
else()
  add_executable(sst_rematch ${SSTREMATCH_SOURCES})
endif()

target_compile_definitions(sst_rematch PRIVATE SST_VERSION="${sst_rematch_VERSION}")
target_include_directories(sst_rematch PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)

# The simplifier featured in meshoptimizer... This creates low poly models at runtime that can be toggled on to help with performance/power usage on mobile/low end devices
target_include_directories(sst_rematch PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/thirdparty/meshoptimizer)

if(SST_METAL)
  set(_spvc "${CMAKE_CURRENT_SOURCE_DIR}/thirdparty/spirv-cross")
  add_library(sst_spirv_cross STATIC
    ${_spvc}/spirv_cfg.cpp
    ${_spvc}/spirv_cross.cpp
    ${_spvc}/spirv_cross_parsed_ir.cpp
    ${_spvc}/spirv_glsl.cpp
    ${_spvc}/spirv_msl.cpp
    ${_spvc}/spirv_parser.cpp
  )
  target_include_directories(sst_spirv_cross PUBLIC "${_spvc}")
  target_compile_options(sst_spirv_cross PRIVATE -w)
  target_link_libraries(sst_rematch PRIVATE sst_spirv_cross)
  target_include_directories(sst_rematch PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/thirdparty/metal-cpp")
  target_compile_definitions(sst_rematch PRIVATE SST_HAS_METAL=1)
  set_source_files_properties(src/gpu/native/gfx/metal/metal_gfx.cpp src/gpu/native/gfx/metal/metal_cpp.cpp src/gpu/driver/metal_presenter.cpp PROPERTIES COMPILE_OPTIONS "-fblocks")
  target_link_libraries(sst_rematch PRIVATE "-framework Foundation")

  # iOS adds these with its other frameworks below
  if(NOT SST_NATIVE_IOS)
    target_link_libraries(sst_rematch PRIVATE "-framework Metal" objc)
  endif()
endif()

# The converted movies' hardware decoder using VideoToolbox's C API
if(APPLE)
  target_link_libraries(sst_rematch PRIVATE "-framework VideoToolbox" "-framework CoreMedia" "-framework CoreVideo" "-framework CoreFoundation")
endif()

if(WIN32 OR SST_NATIVE_POSIX)
  target_compile_definitions(sst_rematch PRIVATE SST_NATIVE_RENDERER=1)
endif()

if(SST_VULKAN_RENDERER)
  target_compile_definitions(sst_rematch PRIVATE SST_HAS_VULKAN_RENDERER=1)
endif()

# src/input/lightbar.cpp writes the PlayStation pads' HID output reports; src/window/window_fit.cpp subclasses the game window (comctl32)
if(WIN32)
  target_link_libraries(sst_rematch PRIVATE hid setupapi ole32 comctl32)
  target_link_libraries(sst_rematch PRIVATE mfplat mfuuid d3d11) # the converted movies' decoder (src/movie/movie_hw_win.cpp: Media Foundation, DXVA)
endif()

# Linker map next to the exe: turns the "sst_rematch.exe+0x..." frames of a crash report (sst_crash.txt) into function names
if(WIN32 AND (MSVC OR CMAKE_CXX_SIMULATE_ID STREQUAL "MSVC"))
  target_link_options(sst_rematch PRIVATE "LINKER:/MAP:$<TARGET_FILE_DIR:sst_rematch>/sst_rematch.map")
endif()

# SDL3 (the window, input, the iOS app events): the SDK's shared copy (the one its UI driver uses)
target_link_libraries(sst_rematch PRIVATE SDL3::SDL3)

# The native renderer's graphics driver is a code module of the exe (src/gpu/driver) built on the SDK's shared Xenos code (rexgpu-xenos-base: PM4, registers, fences, interrupts, vblanks) and its host presenters, with a command processor that draws nothing while the native renderer (src/gpu/native)
# records the game's D3D calls instead, and the driver presents its frame
if(WIN32 OR SST_NATIVE_POSIX)
  if(NOT REXSDK_DIR)
    message(FATAL_ERROR "sst_rematch: the graphics driver is built from the SDK sources; set REXSDK_DIR")
  endif()

  set(_sdk_host "${REXSDK_DIR}/src/gpu/xenos/host")
  target_sources(sst_rematch PRIVATE src/gpu/driver/sst_graphics_system.cpp src/gpu/driver/sst_driver_module.cpp)

  # Presenter: Vulkan (Linux and/or Windows), D3D12 (Windows), Metal (iOS)
  if(NOT SST_NATIVE_IOS)
    target_sources(sst_rematch PRIVATE
      ${_sdk_host}/vulkan/linked_type_descriptor_set_allocator.cpp
      ${_sdk_host}/vulkan/vulkan_moltenvk.cpp
      ${_sdk_host}/vulkan/single_layout_descriptor_set_pool.cpp
      ${_sdk_host}/vulkan/ui_sampler.cpp
      ${_sdk_host}/vulkan/vulkan_device.cpp
      ${_sdk_host}/vulkan/vulkan_immediate_drawer.cpp
      ${_sdk_host}/vulkan/vulkan_instance.cpp
      ${_sdk_host}/vulkan/vulkan_mem_alloc.cpp
      ${_sdk_host}/vulkan/vulkan_presenter.cpp
      ${_sdk_host}/vulkan/vulkan_provider.cpp
      ${_sdk_host}/vulkan/vulkan_submission_tracker.cpp
      ${_sdk_host}/vulkan/vulkan_upload_buffer_pool.cpp
      ${_sdk_host}/vulkan/vulkan_objects.cpp
    )
    target_link_libraries(sst_rematch PRIVATE rex-vma rex-vulkan-headers)
    target_compile_definitions(sst_rematch PRIVATE SST_DRIVER_VULKAN=1)
  endif()

  if(WIN32)
    target_sources(sst_rematch PRIVATE
      ${_sdk_host}/d3d12/d3d12_cpu_descriptor_pool.cpp
      ${_sdk_host}/d3d12/d3d12_descriptor_heap_pool.cpp
      ${_sdk_host}/d3d12/d3d12_immediate_drawer.cpp
      ${_sdk_host}/d3d12/d3d12_presenter.cpp
      ${_sdk_host}/d3d12/d3d12_provider.cpp
      ${_sdk_host}/d3d12/d3d12_submission_tracker.cpp
      ${_sdk_host}/d3d12/d3d12_upload_buffer_pool.cpp
      ${_sdk_host}/d3d12/d3d12_objects.cpp
    )
    target_link_libraries(sst_rematch PRIVATE d3d12 dxgi dxguid)
  endif()

  # The SDK's sources build with its own warnings off
  set_source_files_properties(${_sdk_host}/vulkan/vulkan_mem_alloc.cpp PROPERTIES COMPILE_OPTIONS "-w")

  # The achievements page's icons: PNGs in the title data, decoded as the SDK's overlay does
  target_sources(sst_rematch PRIVATE ${REXSDK_DIR}/src/ui/overlay/image_decode.cpp)
  set_source_files_properties(${REXSDK_DIR}/src/ui/overlay/image_decode.cpp PROPERTIES INCLUDE_DIRECTORIES "${REXSDK_DIR}/thirdparty/stb")
  target_compile_definitions(sst_rematch PRIVATE REX_GPU_XENOS_STATIC)
  target_include_directories(sst_rematch PRIVATE ${REXSDK_DIR}/src ${CMAKE_BINARY_DIR}/rexglue-sdk/include ${REXSDK_DIR}/thirdparty/renderdoc ${REXSDK_DIR})
  target_link_libraries(sst_rematch PRIVATE rexgpu-xenos-base rexgpu xxHash::xxhash)

  # The driver's Metal provider and presenter (iOS; macOS next to the Vulkan one)
  if(SST_NATIVE_MAC)
    target_sources(sst_rematch PRIVATE src/gpu/driver/metal_presenter.cpp)
    target_compile_definitions(sst_rematch PRIVATE SST_DRIVER_METAL=1)
    target_link_libraries(sst_rematch PRIVATE "-framework QuartzCore" "-framework CoreGraphics")
  endif()
endif()

# Native renderer: shader translation
if(WIN32 OR SST_NATIVE_POSIX)
  # Vendored XenosRecomp translator (thirdparty/xenosrecomp/README.md)
  set(_xr "${CMAKE_CURRENT_SOURCE_DIR}/thirdparty/xenosrecomp")

  # shader_common.h doubles as the HLSL prelude of every translated shader: embed it as bytes
  set(_xr_gen "${CMAKE_CURRENT_BINARY_DIR}/sst_generated")
  file(READ "${_xr}/shader_common.h" _xr_hex HEX)
  string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," _xr_bytes "${_xr_hex}")
  file(MAKE_DIRECTORY "${_xr_gen}")
  file(CONFIGURE OUTPUT "${_xr_gen}/shader_common_hlsl.inc" CONTENT "${_xr_bytes}\n")
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_xr}/shader_common.h")

  add_library(sst_xenosrecomp STATIC
    ${_xr}/shader_recompiler.cpp
    ${_xr}/sst_translate.cpp
  )
  target_include_directories(sst_xenosrecomp PUBLIC ${_xr} PRIVATE ${_xr_gen})
  target_compile_definitions(sst_xenosrecomp PRIVATE SST_RECOMP _CRT_SECURE_NO_WARNINGS)
  target_precompile_headers(sst_xenosrecomp PRIVATE ${_xr}/sst_prefix.h)
  target_compile_options(sst_xenosrecomp PRIVATE -Wno-switch -Wno-unused-variable -Wno-null-arithmetic -Wno-unused-function)

  target_link_libraries(sst_rematch PRIVATE sst_xenosrecomp xxHash::xxhash)

  # The renderer's own shaders (FXAA, FPS counter, debug shading)
  set(_rs_dir "${CMAKE_CURRENT_SOURCE_DIR}/src/gpu/native/renderer_shaders")
  set(_rs_gen "${_xr_gen}/renderer_shaders")
  set(_rs_list
    "blit_vs|vs_6_0|blit.vs.hlsl|0"
    "blit_ps|ps_6_0|blit.ps.hlsl|1"
    "blit_ms_ps|ps_6_0|blit_ms.ps.hlsl|2"
    "blit_fxaa_ps|ps_6_0|blit_fxaa.ps.hlsl|1"
    "blit_text_ps|ps_6_0|blit_text.ps.hlsl|1"
    "blit_bspline_ps|ps_6_0|blit_bspline.ps.hlsl|1"
    "blit_depth_ps|ps_6_0|blit_depth.ps.hlsl|1"
    "touch_ps|ps_6_0|touch.ps.hlsl|1"
    "debug_ps|ps_6_0|debug.ps.hlsl|0")
  file(MAKE_DIRECTORY "${_rs_gen}")
  file(READ "${_rs_dir}/blit_prelude.hlsli" _rs_prelude)
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_rs_dir}/blit_prelude.hlsli")
  set(_rs_inc "// Generated by CMakeLists.txt from src/gpu/native/renderer_shaders\n")
  set(_rs_table "")
  set(_rs_names "")
  set(_rs_profiles "")

  foreach(_rs IN LISTS _rs_list)
    string(REPLACE "|" ";" _rs "${_rs}")
    list(GET _rs 0 _rs_name)
    list(GET _rs 1 _rs_profile)
    list(GET _rs 2 _rs_file)
    list(GET _rs 3 _rs_mode)
    file(READ "${_rs_dir}/${_rs_file}" _rs_body)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_rs_dir}/${_rs_file}")
    set(_rs_full "")

    if(_rs_mode EQUAL 2)
      string(APPEND _rs_full "#define BLIT_MS\n")
    endif()

    if(_rs_mode GREATER 0)
      string(APPEND _rs_full "${_rs_prelude}")
    endif()

    string(APPEND _rs_full "${_rs_body}")
    file(CONFIGURE OUTPUT "${_rs_gen}/${_rs_name}.hlsl" CONTENT "${_rs_full}" @ONLY)
    file(READ "${_rs_gen}/${_rs_name}.hlsl" _rs_hex HEX)
    string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," _rs_bytes "${_rs_hex}")
    string(APPEND _rs_inc "static const char kRendererShader_${_rs_name}[] = {${_rs_bytes}0};\n")
    string(APPEND _rs_table "    {\"${_rs_name}\", L\"${_rs_profile}\", kRendererShader_${_rs_name}},\n")
    list(APPEND _rs_names "${_rs_name}")
    list(APPEND _rs_profiles "${_rs_profile}")
  endforeach()

  string(APPEND _rs_inc "static const RendererShaderSource kRendererShaderSources[] = {\n${_rs_table}};\n")
  file(CONFIGURE OUTPUT "${_xr_gen}/renderer_shader_sources.inc" CONTENT "${_rs_inc}" @ONLY)
  target_include_directories(sst_rematch PRIVATE "${_xr_gen}")
endif()

# Linux: the runtime shader compiler is libdxcompiler.so from a DirectXShaderCompiler release (SPIR-V), downloaded once (or taken from SST_DXC_SPIRV_DIR, the unpacked release) and copied next to the exe; its headers (dxcapi.h, WinAdapter.h) are used too
if(SST_NATIVE_LINUX)
  target_link_libraries(sst_rematch PRIVATE ${CMAKE_DL_LIBS})
  target_include_directories(sst_rematch PRIVATE ${REXSDK_DIR}/thirdparty/renderdoc)
  set(SST_DXC_SPIRV_DIR "" CACHE PATH "Unpacked DirectXShaderCompiler release (SPIR-V back end) for the Vulkan renderer (default: downloaded into the build folder)")
  set(_dxs "${SST_DXC_SPIRV_DIR}")

  if(NOT _dxs)
    set(_dxs "${CMAKE_BINARY_DIR}/dxc-spirv")

    if(NOT EXISTS "${_dxs}/lib/libdxcompiler.so")
      set(_dxs_url "https://github.com/microsoft/DirectXShaderCompiler/releases/download/v1.8.2505/linux_dxc_2025_05_24.x86_64.tar.gz")
      message(STATUS "sst_rematch: downloading DXC (SPIR-V) from ${_dxs_url}")
      file(DOWNLOAD "${_dxs_url}" "${CMAKE_BINARY_DIR}/dxc-spirv.tar.gz" EXPECTED_HASH SHA256=b99655f65215287825fcdd49102b17e2a1608eff79ffaf9457514c2676892aa5 STATUS _dxs_status)
      list(GET _dxs_status 0 _dxs_code)

      if(_dxs_code EQUAL 0)
        file(ARCHIVE_EXTRACT INPUT "${CMAKE_BINARY_DIR}/dxc-spirv.tar.gz" DESTINATION "${_dxs}")
      endif()
    endif()
  endif()

  if(EXISTS "${_dxs}/lib/libdxcompiler.so" AND EXISTS "${_dxs}/include/dxc/dxcapi.h")
    target_include_directories(sst_rematch PRIVATE "${_dxs}/include/dxc")
    set(_dxs_bin "${_dxs}/lib")
    add_custom_command(TARGET sst_rematch POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E copy_if_different "${_dxs}/lib/libdxcompiler.so" "$<TARGET_FILE_DIR:sst_rematch>"
      VERBATIM
    )
  else()
    message(FATAL_ERROR "sst_rematch: no DXC release for the Vulkan renderer (headers + libdxcompiler.so). Set SST_DXC_SPIRV_DIR to an unpacked linux_dxc_*.tar.gz from https://github.com/microsoft/DirectXShaderCompiler/releases")
  endif()
endif()

# For macOS, the runtime shader compiler is libdxcompiler.dylib (SPIR-V). DirectXShaderCompiler publishes no macOS release, so it comes from SST_DXC_SPIRV_DIR. The needed files are copied next to the Windows exe.
# For iOS and Android, there is no runtime shader compiler, but dxc.cpp still needs DXC's headers (dxcapi.h, WinAdapter.h) from SST_DXC_SPIRV_DIR, a macOS build folder's dxc-spirv (SST_SPIRV_PACK_DIR/), the Vulkan SDK, or the headers of the Linux DXC releases
if(SST_NATIVE_IOS OR SST_NATIVE_ANDROID)
  if(SST_NATIVE_IOS)
    set(_sst_mobile "iOS")
  else()
    set(_sst_mobile "Android")
  endif()

  target_include_directories(sst_rematch PRIVATE ${REXSDK_DIR}/thirdparty/renderdoc)
  set(SST_DXC_SPIRV_DIR "" CACHE PATH "iOS / Android: a folder with include/dxc/dxcapi.h (DXC's headers only)")

  # The packs are the same files from any Vulkan build (macOS, Linux, or Windows with Vulkan on)
  if(CMAKE_HOST_APPLE)
    set(_sst_pack_default "${CMAKE_CURRENT_SOURCE_DIR}/out/build/mac-amd64-release/shaders")
  else()
    set(_sst_pack_default "${CMAKE_CURRENT_SOURCE_DIR}/out/build/linux-amd64-release/shaders")
  endif()

  set(SST_SPIRV_PACK_DIR "${_sst_pack_default}" CACHE PATH "iOS / Android: folder with spirv.pack / spirv_fast.pack from a macOS, Linux or Windows Vulkan build of the same game files")
  set(_dxs "")

  get_filename_component(_sst_pack_parent "${SST_SPIRV_PACK_DIR}" DIRECTORY)
  foreach(_dxs_try IN ITEMS "${SST_DXC_SPIRV_DIR}" "${_sst_pack_parent}/dxc-spirv" "${CMAKE_CURRENT_SOURCE_DIR}/out/build/mac-arm64-release/dxc-spirv" "${CMAKE_CURRENT_SOURCE_DIR}/out/build/mac-amd64-release/dxc-spirv" "${CMAKE_CURRENT_SOURCE_DIR}/out/build/linux-amd64-release/dxc-spirv" "$ENV{VULKAN_SDK}" "${CMAKE_BINARY_DIR}/dxc-headers")
    if(_dxs_try AND EXISTS "${_dxs_try}/include/dxc/dxcapi.h" AND EXISTS "${_dxs_try}/include/dxc/WinAdapter.h")
      set(_dxs "${_dxs_try}")
      break()
    endif()
  endforeach()

  if(NOT _dxs)
    set(_dxs_url "https://github.com/microsoft/DirectXShaderCompiler/releases/download/v1.8.2505/linux_dxc_2025_05_24.x86_64.tar.gz")
    message(STATUS "sst_rematch: downloading DXC's headers (from the Linux release) from ${_dxs_url}")
    file(DOWNLOAD "${_dxs_url}" "${CMAKE_BINARY_DIR}/dxc-headers.tar.gz" EXPECTED_HASH SHA256=b99655f65215287825fcdd49102b17e2a1608eff79ffaf9457514c2676892aa5 STATUS _dxs_status)
    list(GET _dxs_status 0 _dxs_code)

    if(_dxs_code EQUAL 0)
      file(ARCHIVE_EXTRACT INPUT "${CMAKE_BINARY_DIR}/dxc-headers.tar.gz" DESTINATION "${CMAKE_BINARY_DIR}/dxc-headers")
      set(_dxs "${CMAKE_BINARY_DIR}/dxc-headers")
    endif()
  endif()

  if(NOT _dxs OR NOT EXISTS "${_dxs}/include/dxc/dxcapi.h")
    message(FATAL_ERROR "sst_rematch: no DXC headers for the ${_sst_mobile} build. Set SST_DXC_SPIRV_DIR to a folder with include/dxc/dxcapi.h (a Linux or macOS build's dxc-spirv folder)")
  endif()

  message(STATUS "sst_rematch: DXC headers from ${_dxs} (${_sst_mobile}: no runtime shader compiler)")
  target_include_directories(sst_rematch PRIVATE "${_dxs}/include/dxc")

  if(SST_NATIVE_IOS)
    target_link_libraries(sst_rematch PRIVATE "-framework CoreText" "-framework CoreFoundation" "-framework Metal" objc)
  endif()

  # The SPIR-V shader packs
  set(_sst_ios_packs "")
  foreach(_p IN ITEMS spirv.pack spirv_fast.pack spirv_kernels.pack)
    if(EXISTS "${SST_SPIRV_PACK_DIR}/${_p}")
      list(APPEND _sst_ios_packs "${SST_SPIRV_PACK_DIR}/${_p}")
    endif()
  endforeach()

  if(_sst_ios_packs)
    message(STATUS "sst_rematch: ${_sst_mobile} shader packs from ${SST_SPIRV_PACK_DIR}")

    # An old copy still draws, but settings made since (REFLECTIONS) do nothing and newer shaders are missing
    foreach(_p IN ITEMS spirv.pack spirv_fast.pack)
      if(EXISTS "${SST_SPIRV_PACK_DIR}/${_p}" AND EXISTS "${_sst_pack_default}/${_p}" AND NOT "${SST_SPIRV_PACK_DIR}/${_p}" IS_NEWER_THAN "${_sst_pack_default}/${_p}")
        message(WARNING "sst_rematch: ${SST_SPIRV_PACK_DIR}/${_p} is older than the one in ${_sst_pack_default}. Configure with -DSST_SPIRV_PACK_DIR=${_sst_pack_default} to use the new one")
      endif()
    endforeach()

    add_custom_command(TARGET sst_rematch POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:sst_rematch>/shaders"
      COMMAND ${CMAKE_COMMAND} -E copy_if_different ${_sst_ios_packs} "$<TARGET_FILE_DIR:sst_rematch>/shaders"
      VERBATIM
    )
  else()
    message(WARNING "sst_rematch: no spirv.pack in ${SST_SPIRV_PACK_DIR} (SST_SPIRV_PACK_DIR). ${_sst_mobile} can't compile shaders, so the game would draw nothing: point SST_SPIRV_PACK_DIR at the shaders folder of a macOS, Linux or Windows-Vulkan build (spirv.pack, spirv_fast.pack)")
  endif()

  # The renderer's own shaders, precompiled to SPIR-V with the build machine's DXC cmd compiler and embedded
  set(SST_DXC_CLI "" CACHE FILEPATH "iOS / Android: the build machine's dxc executable, for the renderer's own shaders (default: <DXC folder>/bin/dxc)")
  set(_dxc_cli "${SST_DXC_CLI}")

  if(NOT _dxc_cli AND EXISTS "${_dxs}/bin/dxc")
    set(_dxc_cli "${_dxs}/bin/dxc")
  endif()

  if(NOT _dxc_cli)
    find_program(_dxc_cli_found NAMES dxc HINTS "$ENV{VULKAN_SDK}/bin" NO_CMAKE_FIND_ROOT_PATH)
    set(_dxc_cli "${_dxc_cli_found}")
  endif()

  if(NOT _dxc_cli)
    message(FATAL_ERROR "sst_rematch: no dxc executable for the renderer's own shaders. Set SST_DXC_CLI (bin/dxc of a DirectXShaderCompiler release or the Vulkan SDK)")
  endif()

  message(STATUS "sst_rematch: renderer shaders precompiled with ${_dxc_cli}")
  set(_rs_spvs "")

  foreach(_rs_name _rs_profile IN ZIP_LISTS _rs_names _rs_profiles)
    set(_rs_args -T ${_rs_profile} -E main -Qstrip_debug -spirv -fvk-use-dx-layout -fspv-target-env=vulkan1.2)

    if(_rs_profile MATCHES "^vs")
      list(APPEND _rs_args -fvk-invert-y)
    endif()

    add_custom_command(
      OUTPUT "${_rs_gen}/${_rs_name}.spv"
      COMMAND "${_dxc_cli}" ${_rs_args} "${_rs_gen}/${_rs_name}.hlsl" -Fo "${_rs_gen}/${_rs_name}.spv"
      DEPENDS "${_rs_gen}/${_rs_name}.hlsl"
      COMMENT "Compiling renderer shader ${_rs_name} (SPIR-V)"
      VERBATIM
    )
    list(APPEND _rs_spvs "${_rs_gen}/${_rs_name}.spv")
  endforeach()

  add_custom_command(
    OUTPUT "${_xr_gen}/renderer_shaders_spirv.inc"
    COMMAND ${CMAKE_COMMAND} "-DOUT=${_xr_gen}/renderer_shaders_spirv.inc" "-DDIR=${_rs_gen}" "-DNAMES=${_rs_names}" -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_renderer_spirv.cmake"
    DEPENDS ${_rs_spvs} "${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_renderer_spirv.cmake"
    COMMENT "Embedding the renderer's SPIR-V"
    VERBATIM
  )
  add_custom_target(sst_renderer_spirv DEPENDS "${_xr_gen}/renderer_shaders_spirv.inc")
  add_dependencies(sst_rematch sst_renderer_spirv)
  target_compile_definitions(sst_rematch PRIVATE SST_PREBUILT_RENDERER_SPIRV=1)
  set_source_files_properties(src/gpu/native/renderer.cpp PROPERTIES OBJECT_DEPENDS "${_xr_gen}/renderer_shaders_spirv.inc")

  # The Metal shader pack's inputs (made in the "Metal shader pack" section, shared with macOS)
  if(SST_NATIVE_IOS)
    set(_sst_msl_packs ${_sst_ios_packs})
    set(_sst_msl_spvs ${_rs_spvs})
    set(_sst_msl_pack_dir "${SST_SPIRV_PACK_DIR}")
    set(_sst_msl_define SST_MSL_FOR_IOS=1)
  endif()
endif()

if(SST_NATIVE_MAC AND NOT SST_NATIVE_IOS)
  target_include_directories(sst_rematch PRIVATE ${REXSDK_DIR}/thirdparty/renderdoc)
  set(SST_DXC_SPIRV_DIR "" CACHE PATH "Folder with lib/libdxcompiler.dylib and include/dxc (SPIR-V back end) for the native renderer (default: the Vulkan SDK's, else built from source into the build folder)")
  option(SST_DXC_BUILD "macOS: build DXC from source when no copy is found (once, ~15-30 min)" ON)
  set(SST_DXC_NATIVE_BUILD "" CACHE PATH "macOS built for another CPU: a DXC build folder of the build machine's own (its bin/ has llvm-tblgen and clang-tblgen), so the DXC source build needn't make its own (default: the mac-amd64-release build's)")

  # The CPU(s) the app is for: the dylib must have them (lipo -archs)
  if(CMAKE_OSX_ARCHITECTURES)
    set(_dxs_archs ${CMAKE_OSX_ARCHITECTURES})
  else()
    string(TOLOWER "${CMAKE_HOST_SYSTEM_PROCESSOR}" _dxs_archs)
  endif()

  set(_dxs "")

  foreach(_dxs_try IN ITEMS "${SST_DXC_SPIRV_DIR}" "${CMAKE_BINARY_DIR}/dxc-spirv" "$ENV{VULKAN_SDK}")
    if(_dxs_try AND EXISTS "${_dxs_try}/lib/libdxcompiler.dylib" AND EXISTS "${_dxs_try}/include/dxc/dxcapi.h")
      execute_process(COMMAND lipo -archs "${_dxs_try}/lib/libdxcompiler.dylib" OUTPUT_VARIABLE _dxs_has ERROR_QUIET OUTPUT_STRIP_TRAILING_WHITESPACE)
      string(REPLACE " " ";" _dxs_has "${_dxs_has}")
      set(_dxs_ok ON)

      foreach(_a IN LISTS _dxs_archs)
        if(_dxs_has AND NOT _a IN_LIST _dxs_has)
          set(_dxs_ok OFF)
        endif()
      endforeach()

      if(_dxs_ok)
        set(_dxs "${_dxs_try}")
        break()
      endif()

      message(STATUS "sst_rematch: ${_dxs_try}/lib/libdxcompiler.dylib is for ${_dxs_has}, not ${_dxs_archs}: not used")
    endif()
  endforeach()

  if(NOT _dxs AND SST_DXC_BUILD)
    string(REPLACE ";" "," _dxs_arch "${_dxs_archs}")
    set(_dxs_native "")

    # Another CPU: DXC's build runs its own tablegen tools, so they come from the build machine's DXC build
    if(SST_MAC_CROSS)
      set(_dxs_native "${SST_DXC_NATIVE_BUILD}")

      if(NOT _dxs_native)
        set(_dxs_native "${CMAKE_CURRENT_SOURCE_DIR}/out/build/mac-amd64-release/dxc-spirv/_build")
      endif()

      if(NOT EXISTS "${_dxs_native}/bin/llvm-tblgen" OR NOT EXISTS "${_dxs_native}/bin/clang-tblgen")
        message(STATUS "sst_rematch: no build-machine DXC tablegen in ${_dxs_native}/bin: the DXC build makes its own first")
        set(_dxs_native "")
      endif()
    endif()

    message(STATUS "sst_rematch: no libdxcompiler.dylib for ${_dxs_arch} found: building DXC v1.8.2505 from source into ${CMAKE_BINARY_DIR}/dxc-spirv (once; ~15-30 min)")
    execute_process(
      COMMAND /bin/bash "${CMAKE_CURRENT_SOURCE_DIR}/tools/build_dxc_macos.sh" "${CMAKE_BINARY_DIR}/dxc-spirv" "${_dxs_arch}" "${_dxs_native}"
      RESULT_VARIABLE _dxs_result
    )

    if(_dxs_result EQUAL 0 AND EXISTS "${CMAKE_BINARY_DIR}/dxc-spirv/lib/libdxcompiler.dylib")
      set(_dxs "${CMAKE_BINARY_DIR}/dxc-spirv")
    endif()
  endif()

  if(_dxs)
    message(STATUS "sst_rematch: shader compiler (SPIR-V) from ${_dxs}")
    target_include_directories(sst_rematch PRIVATE "${_dxs}/include/dxc")
    set(_dxs_bin "${_dxs}/lib")
    add_custom_command(TARGET sst_rematch POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E copy_if_different "${_dxs}/lib/libdxcompiler.dylib" "$<TARGET_FILE_DIR:sst_rematch>"
      VERBATIM
    )
  else()
    message(FATAL_ERROR "sst_rematch: no DXC (libdxcompiler.dylib) for ${_dxs_archs}. Install the LunarG Vulkan SDK (VULKAN_SDK set), run tools/build_dxc_macos.sh <folder> <arch> and set SST_DXC_SPIRV_DIR to that folder, or leave SST_DXC_BUILD on")
  endif()

  # Another CPU: the build can't bake the SPIR-V packs (the bake tool would be for the other CPU), so they come from the build machine's own build, as for iOS
  if(SST_MAC_CROSS)
    set(SST_SPIRV_PACK_DIR "${CMAKE_CURRENT_SOURCE_DIR}/out/build/mac-amd64-release/shaders" CACHE PATH "macOS built for another CPU: folder with spirv.pack / spirv_fast.pack from the build machine's own macOS build (or a Linux / Windows Vulkan build) of the same game files")
    set(_sst_cross_packs "")

    foreach(_p IN ITEMS spirv.pack spirv_fast.pack)
      if(EXISTS "${SST_SPIRV_PACK_DIR}/${_p}")
        list(APPEND _sst_cross_packs "${SST_SPIRV_PACK_DIR}/${_p}")
      endif()
    endforeach()

    if(_sst_cross_packs)
      message(STATUS "sst_rematch: SPIR-V shader packs from ${SST_SPIRV_PACK_DIR}")
      add_custom_command(TARGET sst_rematch POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:sst_rematch>/shaders"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different ${_sst_cross_packs} "$<TARGET_FILE_DIR:sst_rematch>/shaders"
        VERBATIM
      )
    else()
      message(WARNING "sst_rematch: no spirv.pack in ${SST_SPIRV_PACK_DIR} (SST_SPIRV_PACK_DIR): build mac-amd64-release first, or point SST_SPIRV_PACK_DIR at its shaders folder. Without packs every shader compiles on first use")
    endif()
  endif()
endif()

# Windows: D3D12, the Windows SDK's DXC (DXIL) and the build-time shader pack
if(WIN32)
  target_link_libraries(sst_rematch PRIVATE d3d12 dxgi dxguid cabinet)

  if(TARGET dxc-headers)
    target_link_libraries(sst_rematch PRIVATE dxc-headers)
  endif()

  # Runtime shader compiler: dxcompiler.dll + dxil.dll (dxil.dll signs the DXIL; D3D12 rejects unsigned shaders). Taken from the Windows SDK unless SST_DXC_DIR points elsewhere
  set(SST_DXC_DIR "" CACHE PATH "Folder with dxcompiler.dll and dxil.dll (default: Windows SDK)")
  set(_dxc_dir "${SST_DXC_DIR}")

  if(NOT _dxc_dir AND DEFINED ENV{WindowsSdkVerBinPath} AND EXISTS "$ENV{WindowsSdkVerBinPath}/x64/dxcompiler.dll")
    set(_dxc_dir "$ENV{WindowsSdkVerBinPath}/x64")
  endif()

  if(NOT _dxc_dir)
    file(GLOB _dxc_found "C:/Program Files (x86)/Windows Kits/10/bin/10.*/x64/dxcompiler.dll")

    if(_dxc_found)
      list(SORT _dxc_found COMPARE NATURAL ORDER DESCENDING)
      list(GET _dxc_found 0 _dxc_first)
      get_filename_component(_dxc_dir "${_dxc_first}" DIRECTORY)
    endif()
  endif()

  if(_dxc_dir AND EXISTS "${_dxc_dir}/dxcompiler.dll" AND EXISTS "${_dxc_dir}/dxil.dll")
    file(TO_CMAKE_PATH "${_dxc_dir}" _dxc_dir)
    message(STATUS "sst_rematch: shader compiler DLLs from ${_dxc_dir}")
    add_custom_command(TARGET sst_rematch POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E copy_if_different "${_dxc_dir}/dxcompiler.dll" "${_dxc_dir}/dxil.dll" "$<TARGET_FILE_DIR:sst_rematch>"
      VERBATIM
    )
  else()
    message(WARNING "sst_rematch: dxcompiler.dll/dxil.dll not found; set SST_DXC_DIR. " "The native renderer can't compile new shaders without them.")
  endif()

  # For vulkan, the shaders compile to SPIR-V, which the Windows SDK's DXC can't produce. A DirectXShaderCompiler release can as it is downloaded once and its dxcompiler.dll is copied next to the exe as dxcompiler-spirv.dll...
  set(SST_DXC_SPIRV_DIR "" CACHE PATH "Unpacked DirectXShaderCompiler release (SPIR-V back end) for the Vulkan renderer (default: downloaded into the build folder)")
  set(_dxs "${SST_DXC_SPIRV_DIR}")

  if(NOT _dxs)
    set(_dxs "${CMAKE_BINARY_DIR}/dxc-spirv")

    if(NOT EXISTS "${_dxs}/bin/x64/dxcompiler.dll")
      set(_dxs_url "https://github.com/microsoft/DirectXShaderCompiler/releases/download/v1.8.2505/dxc_2025_05_24.zip")
      message(STATUS "sst_rematch: downloading DXC (SPIR-V) from ${_dxs_url}")
      file(DOWNLOAD "${_dxs_url}" "${CMAKE_BINARY_DIR}/dxc-spirv.zip" EXPECTED_HASH SHA256=81380f3eca156d902d6404fd6df9f4b0886f576ff3e18b2cc10d3075ffc9d119 STATUS _dxs_status)
      list(GET _dxs_status 0 _dxs_code)

      if(_dxs_code EQUAL 0)
        file(ARCHIVE_EXTRACT INPUT "${CMAKE_BINARY_DIR}/dxc-spirv.zip" DESTINATION "${_dxs}")
      endif()
    endif()
  endif()

  if(EXISTS "${_dxs}/bin/x64/dxcompiler.dll")
    set(_dxs_bin "${_dxs}/bin/x64")
    add_custom_command(TARGET sst_rematch POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E copy_if_different "${_dxs}/bin/x64/dxcompiler.dll" "$<TARGET_FILE_DIR:sst_rematch>/dxcompiler-spirv.dll"
      VERBATIM
    )
  else()
    message(WARNING "sst_rematch: no SPIR-V shader compiler (DXC release) - the Vulkan renderer can't compile shaders. Set SST_DXC_SPIRV_DIR to an unpacked release from https://github.com/microsoft/DirectXShaderCompiler/releases")
  endif()

endif()

# Build-time shader compilation, for D3D12 (Windows) and Vulkan (Windows, Linux, macOS)
if(WIN32 OR (SST_NATIVE_POSIX AND NOT SST_NATIVE_IOS AND NOT SST_NATIVE_ANDROID))
  # Build-time shader compilation (tools/shader_bake): translates and compiles every shader in the game's ShaderCache files (and every spec variant the renderer can ask for) during the build, and embeds the DXIL in the exe as RCDATA "SST_SHADER_PACK". Players never compile these shaders: no first-launch stutter and no missing materials while a slow CPU catches up. The pack is built from your own game files, like the recompiled code itself. Shaders the game generates at runtime (not in any game file) still compile on first use, ahead of everything else
  option(SST_SHADER_BAKE "Precompile the game's shaders at build time and embed them in the exe" ON)

  # VIDEO > SHADER PRECISION: FAST uses plain IEEE multiplies instead of the Xenos/D3D9 rule (0 * anything = 0), ~2-3 ms less GPU time a frame on integrated GPUs. It needs a second pack (~40 MB more exe, about twice the bake time on a clean build). Off: FAST falls back to ACCURATE
  option(SST_SHADER_BAKE_FAST "Also bake the SHADER PRECISION: FAST shader pack" ON)
  set(SST_GAME_DIR "${CMAKE_CURRENT_SOURCE_DIR}/assets" CACHE PATH "Extracted game (the folder holding default.xex): source of the ShaderCache files")
  set(SST_SHADER_DUMP_DIR "" CACHE PATH "Optional: more raw shader containers to bake, e.g. --sst_dump_shaders output (<exe>/d3d_trace/shaders) or another PC's cache/containers")

  # Shaders the game generates while running exist in no game file. The exe saves each one it had to compile to <exe>/cache/containers; the next build bakes them in. Play through the characters, courts and modes once with the exe in the build folder, then rebuild
  set(SST_SHADER_HARVEST_DIR "${CMAKE_CURRENT_BINARY_DIR}/cache/containers" CACHE PATH "Shaders the built exe saved because they weren't in its pack (<exe>/cache/containers); baked into the next build")

  add_executable(sst_shader_bake tools/shader_bake/shader_bake.cpp)
  target_include_directories(sst_shader_bake PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
  target_link_libraries(sst_shader_bake PRIVATE sst_xenosrecomp xxHash::xxhash)

  if(WIN32)
    target_link_libraries(sst_shader_bake PRIVATE cabinet)

    if(TARGET dxc-headers)
      target_link_libraries(sst_shader_bake PRIVATE dxc-headers)
    endif()

    # The tool runs during the build: put any DLLs it links (fmt, xxHash in shared SDK builds) next to it
    set(_bake_dlls "$<TARGET_RUNTIME_DLLS:sst_shader_bake>")
    add_custom_command(TARGET sst_shader_bake POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E $<IF:$<BOOL:${_bake_dlls}>,copy_if_different,true> ${_bake_dlls} $<$<BOOL:${_bake_dlls}>:$<TARGET_FILE_DIR:sst_shader_bake>>
      COMMAND_EXPAND_LISTS
    )
  else()
    target_link_libraries(sst_shader_bake PRIVATE ${CMAKE_DL_LIBS})
    target_include_directories(sst_shader_bake PRIVATE "${_dxs}/include/dxc")
  endif()

  set(_bake_inputs "")
  set(_bake_args "")

  if(SST_SHADER_BAKE AND EXISTS "${SST_GAME_DIR}")
    file(GLOB_RECURSE _bake_game_files "${SST_GAME_DIR}/*code_cache*.bin")

    if(_bake_game_files)
      list(APPEND _bake_inputs ${_bake_game_files})
      list(APPEND _bake_args --game "${SST_GAME_DIR}")
    endif()
  endif()

  foreach(_dump_dir IN ITEMS "${SST_SHADER_HARVEST_DIR}" "${SST_SHADER_DUMP_DIR}")
    if(SST_SHADER_BAKE AND _dump_dir)
      # CONFIGURE_DEPENDS: newly saved shaders re-run CMake and the bake on the next build
      file(GLOB_RECURSE _bake_dump_files CONFIGURE_DEPENDS "${_dump_dir}/*.bin")

      if(_bake_dump_files)
        list(LENGTH _bake_dump_files _dump_count)
        message(STATUS "sst_rematch: also baking ${_dump_count} saved shader(s) from ${_dump_dir}")
        list(APPEND _bake_inputs ${_bake_dump_files})
        list(APPEND _bake_args --dump "${_dump_dir}")
      endif()
    endif()
  endforeach()

  # DXIL packs (D3D12), embedded in the exe
  if(WIN32)
    if(NOT SST_SHADER_BAKE)
      message(STATUS "sst_rematch: shader baking off (SST_SHADER_BAKE=OFF): shaders compile on first use")
    elseif(NOT _bake_inputs)
      message(WARNING "sst_rematch: no ShaderCache files (*code_cache*.bin) under ${SST_GAME_DIR}: " "building without precompiled shaders. Extract the game there (or set SST_GAME_DIR) and re-run CMake.")
    elseif(NOT _dxc_dir OR NOT EXISTS "${_dxc_dir}/dxil.dll")
      message(WARNING "sst_rematch: shader baking needs dxcompiler.dll + dxil.dll (SST_DXC_DIR): building without precompiled shaders")
    else()
      list(LENGTH _bake_inputs _bake_count)
      message(STATUS "sst_rematch: baking shaders from ${_bake_count} file(s) into the exe")
      set(_pack "${_xr_gen}/sst_shaders.pack")
      add_custom_command(
        OUTPUT "${_pack}"
        COMMAND sst_shader_bake --out "${_pack}" --dxc "${_dxc_dir}" --work "${CMAKE_CURRENT_BINARY_DIR}/shader_bake_work" ${_bake_args}
        DEPENDS sst_shader_bake ${_bake_inputs}
        COMMENT "Compiling the game's shaders (sst_shader_bake)"
        VERBATIM
      )
      set(_packs "${_pack}")
      set(_pack_rc "SST_SHADER_PACK RCDATA \"${_pack}\"\n")

      if(SST_SHADER_BAKE_FAST)
        set(_pack_fast "${_xr_gen}/sst_shaders_fast.pack")
        add_custom_command(
          OUTPUT "${_pack_fast}"
          COMMAND sst_shader_bake --fast --out "${_pack_fast}" --dxc "${_dxc_dir}" --work "${CMAKE_CURRENT_BINARY_DIR}/shader_bake_work_fast" ${_bake_args}
          DEPENDS sst_shader_bake ${_bake_inputs}
          COMMENT "Compiling the game's shaders, SHADER PRECISION: FAST (sst_shader_bake --fast)"
          VERBATIM
        )
        list(APPEND _packs "${_pack_fast}")
        string(APPEND _pack_rc "SST_SHADER_PACK_FAST RCDATA \"${_pack_fast}\"\n")
      endif()

      add_custom_target(sst_shader_pack DEPENDS ${_packs})
      file(CONFIGURE OUTPUT "${_xr_gen}/sst_shader_pack.rc" CONTENT "${_pack_rc}")
      target_sources(sst_rematch PRIVATE "${_xr_gen}/sst_shader_pack.rc")
      set_source_files_properties("${_xr_gen}/sst_shader_pack.rc" PROPERTIES OBJECT_DEPENDS "${_packs}")
      add_dependencies(sst_rematch sst_shader_pack)
    endif()
  endif()

  # SPIR-V packs (Vulkan): the same shaders for the Vulkan renderer, one module per shader (variants are specialization constants), as files next to the exe (shaders/spirv.pack, shaders/spirv_fast.pack). Without them the Vulkan renderer compiles shaders on first use
  if(NOT SST_NATIVE_IOS AND NOT SST_MAC_CROSS AND SST_SHADER_BAKE AND _bake_inputs AND _dxs_bin)
    set(_spv_packs "${_xr_gen}/spirv.pack")
    add_custom_command(
      OUTPUT "${_xr_gen}/spirv.pack"
      COMMAND sst_shader_bake --spirv --out "${_xr_gen}/spirv.pack" --dxc "${_dxs_bin}" --work "${CMAKE_CURRENT_BINARY_DIR}/shader_bake_work_spirv" ${_bake_args}
      DEPENDS sst_shader_bake ${_bake_inputs}
      COMMENT "Compiling the game's shaders for Vulkan (sst_shader_bake --spirv)"
      VERBATIM
    )

    if(SST_SHADER_BAKE_FAST)
      list(APPEND _spv_packs "${_xr_gen}/spirv_fast.pack")
      add_custom_command(
        OUTPUT "${_xr_gen}/spirv_fast.pack"
        COMMAND sst_shader_bake --spirv --fast --out "${_xr_gen}/spirv_fast.pack" --dxc "${_dxs_bin}" --work "${CMAKE_CURRENT_BINARY_DIR}/shader_bake_work_spirv_fast" ${_bake_args}
        DEPENDS sst_shader_bake ${_bake_inputs}
        COMMENT "Compiling the game's shaders for Vulkan, SHADER PRECISION: FAST (sst_shader_bake --spirv --fast)"
        VERBATIM
      )
    endif()

    # Compute kernels (memexport on the GPU) saved by phones, which have no DXC: <phone>/files/cache/containers/kernels/*.hlsl -> shaders/spirv_kernels.pack
    set(SST_KERNEL_HARVEST_DIR "${CMAKE_BINARY_DIR}/cache/containers/kernels" CACHE PATH "Folder of compute kernels (*.hlsl) saved by Android / iOS runs, baked into shaders/spirv_kernels.pack")
    file(GLOB _kernel_files CONFIGURE_DEPENDS "${SST_KERNEL_HARVEST_DIR}/*.hlsl")

    if(_kernel_files)
      list(LENGTH _kernel_files _kernel_count)
      message(STATUS "sst_rematch: baking ${_kernel_count} saved compute kernel(s) from ${SST_KERNEL_HARVEST_DIR} into shaders/spirv_kernels.pack")
      list(APPEND _spv_packs "${_xr_gen}/spirv_kernels.pack")
      add_custom_command(
        OUTPUT "${_xr_gen}/spirv_kernels.pack"
        COMMAND sst_shader_bake --spirv --kernels "${SST_KERNEL_HARVEST_DIR}" --out "${_xr_gen}/spirv_kernels.pack" --dxc "${_dxs_bin}"
        DEPENDS sst_shader_bake ${_kernel_files}
        COMMENT "Compiling saved compute kernels for Vulkan (sst_shader_bake --kernels)"
        VERBATIM
      )
    endif()

    add_custom_target(sst_shader_pack_spirv DEPENDS ${_spv_packs})
    add_dependencies(sst_rematch sst_shader_pack_spirv)
    add_custom_command(TARGET sst_rematch POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:sst_rematch>/shaders"
      COMMAND ${CMAKE_COMMAND} -E copy_if_different ${_spv_packs} "$<TARGET_FILE_DIR:sst_rematch>/shaders"
      VERBATIM
    )
    message(STATUS "sst_rematch: baking SPIR-V shader packs for the Vulkan renderer (next to the exe, in shaders/)")
  endif()
endif()

# Build the Metal shader pack (shaders/msl.pack) for iOS and macOS using host-native sst_msl_bake.
# Includes recorded conversions and standard pixel shaders. Missing shaders are converted at runtime.
if(SST_NATIVE_MAC)
  if(NOT SST_NATIVE_IOS)
    # Use local SPIR-V packs or host build packs when cross-compiling
    if(SST_MAC_CROSS)
      set(_sst_msl_packs ${_sst_cross_packs})
      set(_sst_msl_pack_dir "${SST_SPIRV_PACK_DIR}")
    else()
      set(_sst_msl_packs ${_spv_packs})
      set(_sst_msl_pack_dir "${CMAKE_BINARY_DIR}/cache")
    endif()

    set(_sst_msl_spvs "")
    set(_sst_msl_define SST_MSL_FOR_MAC=1)
  endif()

  option(SST_MSL_PACK "Metal (iOS, macOS): convert the shader packs' SPIR-V to Metal source at build time (shaders/msl.pack)" ON)
  set(SST_HOST_CXX "" CACHE FILEPATH "iOS / macOS for another CPU: the build machine's C++ compiler, for tools run during the build (default: c++ / g++ / clang++ on PATH)")
  set(SST_MSL_REQUESTS_DIR "" CACHE PATH "Metal: one more folder with msl_requests*.txt for the MSL pack (a run's cache folder: the shaders it converted itself, e.g. a Mac's ~/Library/Application Support/SST Rematch/cache)")
  set(_sst_msl_pack_file "")

  list(FILTER _sst_msl_packs EXCLUDE REGEX "spirv_kernels\\.pack$") # (compute kernels: not shader packs)

  if(SST_MSL_PACK AND _sst_msl_packs)
    set(_host_cxx "${SST_HOST_CXX}")

    if(NOT _host_cxx)
      find_program(_sst_host_cxx_found NAMES c++ g++ clang++${SST_LLVM_SUFFIX} clang++ NO_CMAKE_FIND_ROOT_PATH)
      set(_host_cxx "${_sst_host_cxx_found}")
    endif()

    if(NOT _host_cxx)
      message(WARNING "sst_rematch: no C++ compiler for the build machine (SST_HOST_CXX): no MSL pack - the app converts every shader itself")
    else()
      set(_mb_dir "${CMAKE_BINARY_DIR}/host_tools/msl_bake")
      file(MAKE_DIRECTORY "${_mb_dir}")
      set(_mb_headers
        "${CMAKE_CURRENT_SOURCE_DIR}/src/gpu/native/gfx/metal/metal_shaders.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/gpu/native/gfx/metal/msl_pack.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/gpu/native/shader_pack.h")
      set(_mb_objs "")

      foreach(_src IN ITEMS
          thirdparty/spirv-cross/spirv_cfg.cpp thirdparty/spirv-cross/spirv_cross.cpp thirdparty/spirv-cross/spirv_cross_parsed_ir.cpp
          thirdparty/spirv-cross/spirv_glsl.cpp thirdparty/spirv-cross/spirv_msl.cpp thirdparty/spirv-cross/spirv_parser.cpp
          src/gpu/native/gfx/metal/metal_shaders.cpp tools/msl_bake/msl_bake.cpp)
        get_filename_component(_n "${_src}" NAME_WE)
        add_custom_command(
          OUTPUT "${_mb_dir}/${_n}.o"
          COMMAND "${_host_cxx}" -std=c++17 -O2 -w -D${_sst_msl_define} "-I${CMAKE_CURRENT_SOURCE_DIR}/src" "-I${CMAKE_CURRENT_SOURCE_DIR}/thirdparty/spirv-cross"
                  -c "${CMAKE_CURRENT_SOURCE_DIR}/${_src}" -o "${_mb_dir}/${_n}.o"
          DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/${_src}" ${_mb_headers}
          COMMENT "Compiling ${_n} for the build machine (sst_msl_bake)"
          VERBATIM
        )
        list(APPEND _mb_objs "${_mb_dir}/${_n}.o")
      endforeach()

      add_custom_command(
        OUTPUT "${_mb_dir}/sst_msl_bake"
        COMMAND "${_host_cxx}" ${_mb_objs} -o "${_mb_dir}/sst_msl_bake" -pthread
        DEPENDS ${_mb_objs}
        COMMENT "Linking sst_msl_bake (build machine)"
        VERBATIM
      )

      file(GLOB _msl_requests CONFIGURE_DEPENDS "${_sst_msl_pack_dir}/msl_requests*.txt")

      if(SST_MSL_REQUESTS_DIR)
        file(GLOB _msl_requests_more CONFIGURE_DEPENDS "${SST_MSL_REQUESTS_DIR}/msl_requests*.txt")
        list(APPEND _msl_requests ${_msl_requests_more})
      endif()

      set(_mb_args --out "${_xr_gen}/msl.pack")

      foreach(_p IN LISTS _sst_msl_packs)
        list(APPEND _mb_args --pack "${_p}")
      endforeach()

      foreach(_p IN LISTS _sst_msl_spvs)
        list(APPEND _mb_args --spv "${_p}")
      endforeach()

      foreach(_p IN LISTS _msl_requests)
        list(APPEND _mb_args --requests "${_p}")
      endforeach()

      # Prefer the FAST pack for standard pixel shader conversions
      list(GET _sst_msl_packs 0 _mb_pixel_pack)

      foreach(_p IN LISTS _sst_msl_packs)
        get_filename_component(_pn "${_p}" NAME)

        if(_pn STREQUAL "spirv_fast.pack")
          set(_mb_pixel_pack "${_p}")
        endif()
      endforeach()

      list(APPEND _mb_args --pixel-defaults "${_mb_pixel_pack}")

      list(LENGTH _msl_requests _msl_request_files)
      message(STATUS "sst_rematch: MSL pack made at build time (${_host_cxx}; ${_msl_request_files} msl_requests*.txt)")

      add_custom_command(
        OUTPUT "${_xr_gen}/msl.pack"
        COMMAND "${_mb_dir}/sst_msl_bake" ${_mb_args}
        DEPENDS "${_mb_dir}/sst_msl_bake" ${_sst_msl_packs} ${_sst_msl_spvs} ${_msl_requests}
        COMMENT "Converting the shaders to Metal source (msl.pack)"
        VERBATIM
      )
      add_custom_target(sst_msl_pack DEPENDS "${_xr_gen}/msl.pack")
      set(_sst_msl_pack_file "${_xr_gen}/msl.pack")

      # macOS: copy beside the executable; iOS handles this during packaging
      if(NOT SST_NATIVE_IOS)
        add_dependencies(sst_rematch sst_msl_pack)
        add_custom_command(TARGET sst_rematch POST_BUILD
          COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:sst_rematch>/shaders"
          COMMAND ${CMAKE_COMMAND} -E copy_if_different "${_xr_gen}/msl.pack" "$<TARGET_FILE_DIR:sst_rematch>/shaders"
          VERBATIM
        )
      endif()
    endif()
  endif()
endif()

# Recompiled code + SDK's libraries next to the exe
rexglue_setup_target(sst_rematch)

# Linux package: 'cmake --build <build> --target sst_package_linux' stages <build>/package/sst_rematch_linux (the exe, its libraries, the shader packs, a launcher and a menu-entry script) and packs it as sst_rematch_linux.tar.gz next to it
if(SST_NATIVE_LINUX)
  add_custom_target(sst_package_linux
    COMMAND ${CMAKE_COMMAND} -DEXE_DIR=$<TARGET_FILE_DIR:sst_rematch> -DSRC_DIR=${CMAKE_CURRENT_SOURCE_DIR}/packaging/linux
            -DOUT_DIR=${CMAKE_BINARY_DIR}/package -DNAME=sst_rematch_linux -P ${CMAKE_CURRENT_SOURCE_DIR}/packaging/linux/package.cmake
    DEPENDS sst_rematch
    COMMENT "Packaging the Linux build"
    VERBATIM
  )
endif()

# Windows package: 'cmake --build <build> --target sst_package_windows' stages <build>/package/sst_rematch_windows (the exe, its DLLs minus the emulated xenos GPU DLLs, the Vulkan shader packs, and the Visual C++ runtime from the VS developer shell's VCToolsRedistDir) and zips it as sst_rematch_windows.zip next to it, with the linker map beside it
if(WIN32)
  set(_sst_crt "")
  if(DEFINED ENV{VCToolsRedistDir})
    file(GLOB _sst_crt "$ENV{VCToolsRedistDir}/x64/Microsoft.VC14*.CRT")
  endif()
  add_custom_target(sst_package_windows
    COMMAND ${CMAKE_COMMAND} -DEXE_DIR=$<TARGET_FILE_DIR:sst_rematch> -DSRC_DIR=${CMAKE_CURRENT_SOURCE_DIR}/packaging/windows
            -DOUT_DIR=${CMAKE_BINARY_DIR}/package -DNAME=sst_rematch_windows "-DCRT_DIR=${_sst_crt}" -P ${CMAKE_CURRENT_SOURCE_DIR}/packaging/windows/package.cmake
    DEPENDS sst_rematch
    COMMENT "Packaging the Windows build"
    VERBATIM
  )
endif()

# macOS package: 'cmake --build <build> --target sst_package_macos' stages <build>/package/sst_rematch_macos_<cpu>/SST Rematch.app (the exe, its libraries, MoltenVK, the SPIR-V and Metal shader packs) and zips it as sst_rematch_macos_<cpu>.zip next to it
if(SST_NATIVE_MAC AND NOT SST_NATIVE_IOS)
  if(NOT CMAKE_OSX_DEPLOYMENT_TARGET)
    set(_sst_min_macos "13.3")
  else()
    set(_sst_min_macos "${CMAKE_OSX_DEPLOYMENT_TARGET}")
  endif()

  # The CPU in the name: the Intel and Apple silicon packages are separate builds
  if(CMAKE_OSX_ARCHITECTURES)
    list(GET CMAKE_OSX_ARCHITECTURES 0 _sst_mac_arch)
  else()
    string(TOLOWER "${CMAKE_HOST_SYSTEM_PROCESSOR}" _sst_mac_arch)
  endif()

  add_custom_target(sst_package_macos
    COMMAND ${CMAKE_COMMAND} -DEXE_DIR=$<TARGET_FILE_DIR:sst_rematch> -DSRC_DIR=${CMAKE_CURRENT_SOURCE_DIR}/packaging/macos
            -DOUT_DIR=${CMAKE_BINARY_DIR}/package -DNAME=sst_rematch_macos_${_sst_mac_arch} -DMIN_MACOS=${_sst_min_macos} -DVERSION=${sst_rematch_VERSION} -P ${CMAKE_CURRENT_SOURCE_DIR}/packaging/macos/package.cmake
    DEPENDS sst_rematch
    COMMENT "Packaging the macOS build"
    VERBATIM
  )
endif()

# iOS package: 'cmake --build <build> --target sst_package_ios' stages <build>/package/Payload/SST Rematch.app (the exe, the SDK's libraries as frameworks, the shader packs) and zips it as sst_rematch_ios.ipa. It is unsigned if installed with xtool / AltStore / SideStore / Sideloadly but one can
# sign it with the player's Apple ID when installing
if(SST_NATIVE_IOS)
  if(NOT CMAKE_OSX_DEPLOYMENT_TARGET)
    set(_sst_min_ios "18.0") # (the Metal renderer needs residency sets)
  else()
    set(_sst_min_ios "${CMAKE_OSX_DEPLOYMENT_TARGET}")
  endif()

  set(_sst_ios_sdk_version "")
  if(CMAKE_OSX_SYSROOT MATCHES "iPhoneOS([0-9.]+)\\.sdk")
    set(_sst_ios_sdk_version "${CMAKE_MATCH_1}")
  endif()

  option(SST_IOS_INCREASED_MEMORY "iOS package: ask for the increased-memory-limit entitlement (needs ldid on Linux; the sideloading tool and Apple ID must allow it)" OFF)
  option(SST_IOS_EXTENDED_VA "iOS package: ask for the extended-virtual-addressing entitlement - more address space for allocations (needs ldid on Linux; the sideloading tool and Apple ID must allow it)" OFF)

  # The shader packs copied again on every packaging; the copy after sst_rematch's link runs only when the exe changes, so new packs in SST_SPIRV_PACK_DIR alone never reached the app
  set(_sst_pack_copy "")

  if(_sst_ios_packs)
    set(_sst_pack_copy COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:sst_rematch>/shaders"
                       COMMAND ${CMAKE_COMMAND} -E copy_if_different ${_sst_ios_packs} "$<TARGET_FILE_DIR:sst_rematch>/shaders")
  endif()

  if(_sst_msl_pack_file)
    list(APPEND _sst_pack_copy COMMAND ${CMAKE_COMMAND} -E copy_if_different "${_sst_msl_pack_file}" "$<TARGET_FILE_DIR:sst_rematch>/shaders")
  else()
    list(APPEND _sst_pack_copy COMMAND ${CMAKE_COMMAND} -E rm -f "$<TARGET_FILE_DIR:sst_rematch>/shaders/msl.pack")
  endif()

  add_custom_target(sst_package_ios
    ${_sst_pack_copy}
    COMMAND ${CMAKE_COMMAND} -DEXE_DIR=$<TARGET_FILE_DIR:sst_rematch> -DSRC_DIR=${CMAKE_CURRENT_SOURCE_DIR}/packaging/ios -DENTITLE=${SST_IOS_INCREASED_MEMORY} -DENTITLE_VA=${SST_IOS_EXTENDED_VA}
"-DSDK_VERSION=${_sst_ios_sdk_version}" "-DLLVM_SUFFIX=${SST_LLVM_SUFFIX}"
            -DOUT_DIR=${CMAKE_BINARY_DIR}/package -DNAME=sst_rematch_ios -DMIN_IOS=${_sst_min_ios} -DVERSION=${sst_rematch_VERSION} -P ${CMAKE_CURRENT_SOURCE_DIR}/packaging/ios/package.cmake
    DEPENDS sst_rematch
    COMMENT "Packaging the iOS build"
    VERBATIM
  )

  if(TARGET sst_msl_pack)
    add_dependencies(sst_package_ios sst_msl_pack)
  endif()
endif()

# Android: libandroid / liblog, and libadrenotools, which loads a Mesa Turnip driver in place of the phone's own Qualcomm one when that one lacks what the renderer needs (the Pixel 3's stops at Vulkan 1.1).
# Its hook libraries (libhook_impl.so, libmain_hook.so, ...) must sit in the APK's native library folder, so they are built next to libmain.so
if(SST_NATIVE_ANDROID)
  target_link_libraries(sst_rematch PRIVATE android log mediandk z)
  set(SST_ADRENOTOOLS_DIR "" CACHE PATH "Android: a libadrenotools checkout with its linkernsbypass submodule (default: fetched from GitHub at the pinned commit)")

  if(SST_ADRENOTOOLS_DIR)
    set(_sst_at_src "${SST_ADRENOTOOLS_DIR}")
  else()
    include(FetchContent)
    FetchContent_Declare(sst_adrenotools
      GIT_REPOSITORY https://github.com/bylaws/libadrenotools.git
      GIT_TAG 8fae8ce254dfc1344527e05301e43f37dea2df80
      GIT_SUBMODULES_RECURSE ON
    )
    FetchContent_GetProperties(sst_adrenotools)

    if(NOT sst_adrenotools_POPULATED)
      FetchContent_Populate(sst_adrenotools)
    endif()

    set(_sst_at_src "${sst_adrenotools_SOURCE_DIR}")
  endif()

  if(NOT EXISTS "${_sst_at_src}/lib/linkernsbypass/CMakeLists.txt")
    message(FATAL_ERROR "sst_rematch: no libadrenotools (with lib/linkernsbypass) at ${_sst_at_src}. Clone https://github.com/bylaws/libadrenotools with --recurse-submodules and set SST_ADRENOTOOLS_DIR")
  endif()

  add_subdirectory("${_sst_at_src}" adrenotools EXCLUDE_FROM_ALL)
  target_link_libraries(sst_rematch PRIVATE adrenotools)

  foreach(_hook IN ITEMS hook_impl main_hook file_redirect_hook gsl_alloc_hook)
    set_target_properties(${_hook} PROPERTIES LIBRARY_OUTPUT_DIRECTORY "$<TARGET_FILE_DIR:sst_rematch>")
    target_compile_options(${_hook} PRIVATE -w)
    add_dependencies(sst_rematch ${_hook})
  endforeach()

  target_compile_options(adrenotools PRIVATE -w)
  target_compile_options(linkernsbypass PRIVATE -w)

  # Android package: 'cmake --build <build> --target sst_package_android' builds <build>/package/sst_rematch_android.apk with the Android SDK build tools (packaging/android: SDL's Java activity and ours, the libraries, the shader packs as assets).
  # SST_ANDROID_GPU_DRIVER bundles a Turnip driver (an adrenotools .zip or libvulkan_freedreno.so) in it; without one the phone's own driver is used unless a driver is put in the app's folder
  set(SST_ANDROID_GPU_DRIVER "" CACHE FILEPATH "Android package: a Mesa Turnip driver to bundle (an adrenotools driver .zip with meta.json, or the .so itself)")
  set(SST_ANDROID_KEYSTORE "" CACHE FILEPATH "Android package: a keystore to sign the APK with (default: a debug key made once in the build folder)")
  set(_sst_android_sdl_java "${REXSDK_DIR}/thirdparty/sdl3/android-project/app/src/main/java")
  string(REGEX REPLACE "^android-" "" _sst_android_min "${ANDROID_PLATFORM}")

  if(NOT _sst_android_min)
    set(_sst_android_min "${CMAKE_SYSTEM_VERSION}")
  endif()

  # The NDK (the C++ runtime, llvm-strip): the NDK toolchain file's ANDROID_NDK, or CMake's own Android support's CMAKE_ANDROID_NDK
  set(_sst_ndk "${ANDROID_NDK}")

  if(NOT _sst_ndk)
    set(_sst_ndk "${CMAKE_ANDROID_NDK}")
  endif()

  add_custom_target(sst_package_android
    COMMAND ${CMAKE_COMMAND} -DLIB_DIR=$<TARGET_FILE_DIR:sst_rematch> "-DLIB_DIRS=$<TARGET_FILE_DIR:rexbase>;$<TARGET_FILE_DIR:SDL3::SDL3-shared>" "-DPACKS=${_sst_ios_packs}" -DSRC_DIR=${CMAKE_CURRENT_SOURCE_DIR}/packaging/android
            -DSDL_JAVA=${_sst_android_sdl_java} -DICON=${CMAKE_CURRENT_SOURCE_DIR}/packaging/linux/sst_rematch.png "-DDRIVER=${SST_ANDROID_GPU_DRIVER}" "-DKEYSTORE=${SST_ANDROID_KEYSTORE}"
            "-DNDK=${_sst_ndk}" "-DSYSROOT=${CMAKE_SYSROOT}"
            -DOUT_DIR=${CMAKE_BINARY_DIR}/package -DNAME=sst_rematch_android -DMIN_SDK=${_sst_android_min} -DVERSION=${sst_rematch_VERSION} -P ${CMAKE_CURRENT_SOURCE_DIR}/packaging/android/package.cmake
    DEPENDS sst_rematch
    COMMENT "Packaging the Android build (no Gradle)"
    VERBATIM
  )
endif()

# imgui's headers for achievements overlay
if(TARGET imgui)
  target_include_directories(sst_rematch PRIVATE $<TARGET_PROPERTY:imgui,INTERFACE_INCLUDE_DIRECTORIES>)
endif()
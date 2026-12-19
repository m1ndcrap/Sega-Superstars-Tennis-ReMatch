# ReXGlue SDK
cmake_minimum_required(VERSION 3.25)

if (APPLE)
  set(REXGLUE_LANGUAGES C CXX OBJC OBJCXX)
  # Minimum iOS version
  if (CMAKE_SYSTEM_NAME STREQUAL "iOS")
    set(CMAKE_OSX_DEPLOYMENT_TARGET
        "16.4"
        CACHE STRING "Minimum iOS version to build for"
    )
  else ()
    set(CMAKE_OSX_DEPLOYMENT_TARGET
        "13.3"
        CACHE STRING "Minimum macOS version to build for"
    )
  endif ()
else ()
  set(REXGLUE_LANGUAGES C CXX)
endif ()

# Pin Clang to a GCC/libstdc++ installation before project() for all builds and checks.
set(REXGLUE_GCC_INSTALL_DIR
    ""
    CACHE PATH "Linux: GCC install directory for clang, such as /usr/lib/gcc/x86_64-linux-gnu/13"
)
if (REXGLUE_GCC_INSTALL_DIR)
  if (NOT IS_DIRECTORY "${REXGLUE_GCC_INSTALL_DIR}")
    message(FATAL_ERROR "REXGLUE_GCC_INSTALL_DIR is not a directory: ${REXGLUE_GCC_INSTALL_DIR}")
  endif ()
  string(APPEND CMAKE_C_FLAGS " --gcc-install-dir=${REXGLUE_GCC_INSTALL_DIR}")
  string(APPEND CMAKE_CXX_FLAGS " --gcc-install-dir=${REXGLUE_GCC_INSTALL_DIR}")
endif ()

project(
  ReXGlue
  VERSION 0.12.0
  LANGUAGES ${REXGLUE_LANGUAGES}
  DESCRIPTION "Xbox 360 Recompilation SDK"
)

# Build options and IDE folders (preserve parent project settings)
if (PROJECT_IS_TOP_LEVEL)
  set_property(GLOBAL PROPERTY USE_FOLDERS ON)
endif ()
set(CMAKE_FOLDER "sdk")

option(REXGLUE_BUILD_TESTS "Build unit tests" ${PROJECT_IS_TOP_LEVEL})
option(REXGLUE_BUILD_PPC_TESTS "Build PPC instruction tests" OFF)
option(REXGLUE_ENABLE_SANITIZERS "Enable UndefinedBehaviorSanitizer" OFF)
option(REXGLUE_ENABLE_TSAN "Enable ThreadSanitizer" OFF)
option(REXGLUE_ENABLE_TRACY "Enable Tracy profiler integration" ON)
option(REXGLUE_ENABLE_PERF_COUNTERS "Enable lightweight perf counter registry and overlay" ON)
option(REXGLUE_VERIFY_HEADERS "Create the CMake targets that compile each public header alone" OFF)

if (WIN32)
  set(REXGLUE_GPU_D3D12 ON)
else ()
  set(REXGLUE_GPU_D3D12 OFF)
endif ()

# SDK source root
set(REXGLUE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}")

# SDK installation
include(GNUInstallDirs)

# Resolve relative install paths against the same base.
cmake_path(
  ABSOLUTE_PATH CMAKE_INSTALL_FULL_BINDIR BASE_DIRECTORY "${CMAKE_BINARY_DIR}" OUTPUT_VARIABLE
  REXGLUE_BINDIR_ABSOLUTE
)
cmake_path(
  ABSOLUTE_PATH CMAKE_INSTALL_FULL_LIBDIR BASE_DIRECTORY "${CMAKE_BINARY_DIR}" OUTPUT_VARIABLE
  REXGLUE_LIBDIR_ABSOLUTE
)
file(RELATIVE_PATH REXGLUE_LIBDIR_FROM_BINDIR "${REXGLUE_BINDIR_ABSOLUTE}" "${REXGLUE_LIBDIR_ABSOLUTE}")
include(CMakePackageConfigHelpers)
include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/rexglue_target.cmake)
include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/rexglue_module.cmake)
include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/rexglue_metadata.cmake)
include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/rexglue_init_audit.cmake)
include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/rexglue_stdlib.cmake)

# Detect and record the SDK C++ standard library.
set(REXGLUE_STDLIB "")
set(REXGLUE_LIBSTDCXX_RELEASE "")
if (CMAKE_SYSTEM_NAME STREQUAL "Linux")
  rexglue_detect_stdlib(REXGLUE_STDLIB REXGLUE_LIBSTDCXX_RELEASE)
  message(STATUS "C++ standard library: ${REXGLUE_STDLIB} ${REXGLUE_LIBSTDCXX_RELEASE}")
endif ()
include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/rexglue_physical_offset.cmake)

if (UNIX AND NOT APPLE)
  # Resolve shared libraries relative to the executable.
  set(CMAKE_BUILD_RPATH_USE_ORIGIN ON)
  list(APPEND CMAKE_INSTALL_RPATH "$ORIGIN" "$ORIGIN/${REXGLUE_LIBDIR_FROM_BINDIR}")
  set(CMAKE_INSTALL_RPATH_USE_LINK_PATH ON)
elseif (APPLE)
  # Use loader-relative paths for Apple binaries.
  list(APPEND CMAKE_INSTALL_RPATH "@loader_path" "@loader_path/${REXGLUE_LIBDIR_FROM_BINDIR}")
  set(CMAKE_INSTALL_RPATH_USE_LINK_PATH ON)
endif ()

# Require LLVM Clang or AppleClang
if (NOT CMAKE_CXX_COMPILER_ID MATCHES "^(Apple)?Clang$")
  message(FATAL_ERROR "ReXGlue requires the Clang compiler (LLVM Clang or AppleClang). Please set CMAKE_CXX_COMPILER to clang++"
  )
endif ()

if (CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
  if (CMAKE_CXX_COMPILER_VERSION VERSION_LESS "20.0")
    message(FATAL_ERROR "ReXGlue requires Clang 20 or newer (found ${CMAKE_CXX_COMPILER_VERSION})")
  endif ()
elseif (CMAKE_CXX_COMPILER_ID STREQUAL "AppleClang")
  if (CMAKE_CXX_COMPILER_VERSION VERSION_LESS "17.0")
    message(FATAL_ERROR "ReXGlue requires AppleClang 17 or newer / Xcode 26+ for C++23 support (found ${CMAKE_CXX_COMPILER_VERSION})"
    )
  endif ()
endif ()

# Require 64-bit architecture
if (NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
  message(FATAL_ERROR "ReXGlue only supports 64-bit architectures (x86_64 or ARM64)")
endif ()

# Require C++23
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_DEBUG_POSTFIX d)
set(CMAKE_RELWITHDEBINFO_POSTFIX rd)

# Add executable postfixes to prevent configuration-specific installs from overwriting each other.
function (rex_config_postfix target)
  set_target_properties(
    ${target} PROPERTIES DEBUG_POSTFIX "${CMAKE_DEBUG_POSTFIX}" RELWITHDEBINFO_POSTFIX
                                                                "${CMAKE_RELWITHDEBINFO_POSTFIX}"
  )
endfunction ()

if (NOT WIN32)
  # Enable position-independent code
  set(CMAKE_POSITION_INDEPENDENT_CODE ON)
endif ()

# Global compiler flags
add_compile_options(
  -fno-strict-aliasing
  -ffp-model=strict
  $<$<CONFIG:DEBUG>:-g>
  $<$<CONFIG:DEBUG>:-O0>
  $<$<CONFIG:RELEASE>:-O3>
  $<$<CONFIG:RELEASE>:-DNDEBUG>
  -fno-char8_t
)

rexglue_cpu_flags(REXGLUE_CPU_FLAGS)
add_compile_options(${REXGLUE_CPU_FLAGS})
rexglue_link_flags(REXGLUE_LINK_FLAGS)
add_link_options(${REXGLUE_LINK_FLAGS})

# Detect target platform and architecture
set(REX_TARGET_PROCESSOR "${CMAKE_SYSTEM_PROCESSOR}")
if (APPLE AND CMAKE_OSX_ARCHITECTURES)
  list(LENGTH CMAKE_OSX_ARCHITECTURES REX_OSX_ARCH_COUNT)
  if (REX_OSX_ARCH_COUNT GREATER 1)
    message(FATAL_ERROR "ReXGlue macOS presets expect a single CMAKE_OSX_ARCHITECTURES value")
  endif ()
  list(GET CMAKE_OSX_ARCHITECTURES 0 REX_TARGET_PROCESSOR)
endif ()

if (WIN32)
  if (REX_TARGET_PROCESSOR MATCHES "AMD64|x86_64")
    set(REX_PLATFORM "win-amd64")
  elseif (REX_TARGET_PROCESSOR MATCHES "aarch64|ARM64|arm64")
    set(REX_PLATFORM "win-arm64")
  else ()
    message(FATAL_ERROR "Unsupported Windows architecture: ${REX_TARGET_PROCESSOR}")
  endif ()
elseif (ANDROID)
  # Android reuses the Linux paths (REX_PLATFORM_ANDROID with REX_PLATFORM_LINUX), arm64-v8a only. Codegen runs on the build machine, as for iOS
  if (NOT REX_TARGET_PROCESSOR MATCHES "aarch64|ARM64|arm64")
    message(FATAL_ERROR "ReXGlue on Android supports arm64-v8a only (ANDROID_ABI=arm64-v8a)")
  endif ()
  set(REX_PLATFORM "android-arm64")
  set(REXGLUE_ANDROID ON)
elseif (UNIX AND NOT APPLE)
  if (REX_TARGET_PROCESSOR MATCHES "AMD64|x86_64")
    set(REX_PLATFORM "linux-amd64")
  elseif (REX_TARGET_PROCESSOR MATCHES "aarch64|ARM64|arm64")
    set(REX_PLATFORM "linux-arm64")
  else ()
    set(REX_PLATFORM "linux-${REX_TARGET_PROCESSOR}")
  endif ()
elseif (APPLE AND CMAKE_SYSTEM_NAME STREQUAL "iOS")
  # iOS reuses Darwin paths, with REX_PLATFORM_IOS for platform differences (Metal, arm64 only).
  if (NOT REX_TARGET_PROCESSOR MATCHES "aarch64|ARM64|arm64")
    message(FATAL_ERROR "ReXGlue on iOS supports arm64 devices only (set CMAKE_OSX_ARCHITECTURES=arm64)")
  endif ()
  set(REX_PLATFORM "ios-arm64")
  set(REXGLUE_IOS ON)
elseif (APPLE)
  if (REX_TARGET_PROCESSOR MATCHES "AMD64|x86_64")
    set(REX_PLATFORM "mac-amd64")
  elseif (REX_TARGET_PROCESSOR MATCHES "aarch64|ARM64|arm64")
    set(REX_PLATFORM "mac-arm64")
  else ()
    set(REX_PLATFORM "mac-${REX_TARGET_PROCESSOR}")
  endif ()
  # Built for another CPU than the build machine's (the Apple silicon app from an Intel Mac): its rexglue couldn't run, so codegen uses the build machine's,
  # as on iOS
  string(TOLOWER "${CMAKE_HOST_SYSTEM_PROCESSOR}" _rex_host_cpu)
  if (_rex_host_cpu STREQUAL "amd64")
    set(_rex_host_cpu "x86_64")
  elseif (_rex_host_cpu STREQUAL "aarch64")
    set(_rex_host_cpu "arm64")
  endif ()
  if (CMAKE_OSX_ARCHITECTURES AND NOT _rex_host_cpu STREQUAL REX_TARGET_PROCESSOR)
    set(REXGLUE_MAC_CROSS ON)
  endif ()
else ()
  message(FATAL_ERROR "Unsupported platform. ReXGlue supports Windows, Linux, macOS, iOS and Android only.")
endif ()

# Define build configuration at build time.
add_compile_definitions(REXGLUE_BUILD_CONFIG="$<CONFIG>")

include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/rex_pch.cmake)
include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/rex_header_set.cmake)
include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/rexglue_folders.cmake)

include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/rex_version.cmake)
rex_resolve_version(
  REXGLUE_FULL_VERSION
  FLOOR_MAJOR
  ${PROJECT_VERSION_MAJOR}
  FLOOR_MINOR
  ${PROJECT_VERSION_MINOR}
  SOURCE_DIR
  "${CMAKE_CURRENT_SOURCE_DIR}"
)

# Remove version suffix.
string(REGEX REPLACE "-.*$" "" REXGLUE_NUMERIC_VERSION "${REXGLUE_FULL_VERSION}")

# Parse up to four numeric version components.
string(REGEX MATCH "^([0-9]+)\\.([0-9]+)(\\.([0-9]+))?(\\.([0-9]+))?" _
             "${REXGLUE_NUMERIC_VERSION}"
)
set(REXGLUE_DERIVED_MAJOR "${CMAKE_MATCH_1}")
set(REXGLUE_DERIVED_MINOR "${CMAKE_MATCH_2}")
if (CMAKE_MATCH_4)
  set(REXGLUE_DERIVED_PATCH "${CMAKE_MATCH_4}")
else ()
  set(REXGLUE_DERIVED_PATCH "0")
endif ()
if (CMAKE_MATCH_6)
  set(REXGLUE_DERIVED_TWEAK "${CMAKE_MATCH_6}")
else ()
  set(REXGLUE_DERIVED_TWEAK "0")
endif ()

set(REXGLUE_FLOOR_VERSION
    "${REXGLUE_DERIVED_MAJOR}.${REXGLUE_DERIVED_MINOR}.${REXGLUE_DERIVED_PATCH}"
)

rex_version_channel(REXGLUE_VERSION_CHANNEL VERSION "${REXGLUE_FULL_VERSION}")

# Generate the version header and build identity after platform detection.
set(REXGLUE_BUILD_IDENTITY "${REXGLUE_FULL_VERSION}")
configure_file(
  ${CMAKE_CURRENT_SOURCE_DIR}/include/rex/version.h.in
  ${CMAKE_CURRENT_BINARY_DIR}/include/rex/version.h @ONLY
)

# Isolate the build timestamp to avoid unnecessary recompilation.
string(TIMESTAMP REXGLUE_BUILD_TIMESTAMP "%Y%m%d_%H%M")
configure_file(
  ${CMAKE_CURRENT_SOURCE_DIR}/src/base/build_stamp.cpp.in
  ${CMAKE_CURRENT_BINARY_DIR}/generated/base/build_stamp.cpp @ONLY
)

# Platform-specific output directories
set(REX_OUTPUT_DIR "${REXGLUE_ROOT}/out/${REX_PLATFORM}")
if (REXGLUE_ENABLE_TSAN)
  string(APPEND REX_OUTPUT_DIR "-tsan")
endif ()
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${REX_OUTPUT_DIR}")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${REX_OUTPUT_DIR}")
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${REX_OUTPUT_DIR}")

# Sanitizer support
if (REXGLUE_ENABLE_SANITIZERS)
  message(
    STATUS
      "Enabling UndefinedBehaviorSanitizer (UBSan only - ASan conflicts with custom memory mapping)"
  )
  # ASan conflicts with custom memory mapping; use UBSan only.
  add_compile_options(-fsanitize=undefined -fno-sanitize=vptr -fno-omit-frame-pointer -g)
  add_link_options(-fsanitize=undefined -fno-sanitize=vptr)
endif ()

if (REXGLUE_BUILD_TESTS)
  list(APPEND CMAKE_MODULE_PATH "${REXGLUE_ROOT}/cmake")
  list(APPEND CMAKE_MODULE_PATH "${REXGLUE_ROOT}/thirdparty/catch2/extras")
endif ()

# Vendored dependencies
add_subdirectory(thirdparty)

# Enable ThreadSanitizer for SDK targets only.
if (REXGLUE_ENABLE_TSAN)
  add_compile_options(-fsanitize=thread -fno-omit-frame-pointer -g)
  add_link_options(-fsanitize=thread)
endif ()

# Enable warnings for SDK code only.
add_compile_options(
  -Wall -Wextra -Wshadow -Wshadow-field -Wshadow-field-in-constructor-modified -Werror
)

add_subdirectory(src/base)
add_subdirectory(src/xenos)
add_subdirectory(src/ppc)
add_subdirectory(src/filesystem)
add_subdirectory(src/gpu)
add_subdirectory(src/gpu/xenos)
add_subdirectory(src/apu)
add_subdirectory(src/hid)
add_subdirectory(src/ui)
add_subdirectory(src/kernel)
add_subdirectory(src/xam)
add_subdirectory(src/xbdm)
add_subdirectory(src/app)
if (NOT REXGLUE_IOS AND NOT REXGLUE_MAC_CROSS AND NOT REXGLUE_ANDROID)
  add_subdirectory(src/codegen)
  add_subdirectory(src/rexglue)
else ()
  # Use a host rexglue tool from REXGLUE_HOST_REXGLUE or out/ for iOS and Android codegen (and a macOS build for another CPU).
  # If unavailable, reuse the existing generated/ code.
  set(REXGLUE_HOST_REXGLUE
      ""
      CACHE FILEPATH "iOS, Android / macOS for another CPU: a macOS / Linux build of the rexglue tool for the build machine, run for codegen during the build"
  )
  set(_rexglue_host "${REXGLUE_HOST_REXGLUE}")
  if (NOT _rexglue_host)
    file(GLOB _rexglue_tries "${REXGLUE_ROOT}/out/mac-*/rexglue" "${REXGLUE_ROOT}/out/mac-*/*/rexglue"
         "${REXGLUE_ROOT}/out/linux-*/rexglue" "${REXGLUE_ROOT}/out/linux-*/*/rexglue"
    )
    if (_rexglue_tries)
      list(GET _rexglue_tries 0 _rexglue_host)
    endif ()
  endif ()
  if (NOT _rexglue_host)
    set(_rexglue_host "/usr/bin/true")
    message(STATUS "ReXGlue ${REX_PLATFORM}: no host rexglue tool (REXGLUE_HOST_REXGLUE): codegen is skipped, generated/ is used as it is")
  else ()
    message(STATUS "ReXGlue ${REX_PLATFORM}: codegen runs ${_rexglue_host}")
  endif ()
  add_executable(rex::rexglue IMPORTED GLOBAL)
  set_target_properties(rex::rexglue PROPERTIES IMPORTED_LOCATION "${_rexglue_host}")
endif ()
rexglue_group_object_libraries()
include(cmake/rexglue_sdk.cmake)

# Enable optional tests without adding them to default builds or installs.
if (REXGLUE_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests EXCLUDE_FROM_ALL)
endif ()

include(cmake/rexglue_link_audit.cmake)
include(cmake/rexglue_third_party.cmake)

# Configuration summary
message(STATUS "===========================================")
message(STATUS "ReXGlue Configuration Summary:")
message(STATUS "  Version: ${REXGLUE_FULL_VERSION} (${REXGLUE_VERSION_CHANNEL})")
message(STATUS "  Platform: ${REX_PLATFORM}")
message(STATUS "  Compiler: ${CMAKE_CXX_COMPILER_ID} ${CMAKE_CXX_COMPILER_VERSION}")
message(STATUS "  Configurations: ${CMAKE_CONFIGURATION_TYPES}")
message(STATUS "  Output Dir: ${CMAKE_RUNTIME_OUTPUT_DIRECTORY}")
message(STATUS "  C++ Standard: C++${CMAKE_CXX_STANDARD}")
message(STATUS "  GPU: D3D12=${REXGLUE_GPU_D3D12} Vulkan=ON")
message(STATUS "  Tracy: ${REXGLUE_ENABLE_TRACY}")
message(STATUS "  Perf Counters: ${REXGLUE_ENABLE_PERF_COUNTERS}")
message(STATUS "===========================================")

include(cmake/rexglue_export_targets.cmake)

# Install/export rules for standalone SDK builds
if (PROJECT_IS_TOP_LEVEL)
  include(cmake/rexglue_devenv.cmake)
  include(cmake/rexglue_install.cmake)
else ()
  # Expose the find_package() interface to subdirectory consumers.
  include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/rexglue_target.cmake)
  include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/rexglue_module.cmake)
  include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/rexglue_metadata.cmake)
  include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/rexglue_project.cmake)
  foreach (target IN LISTS REXGLUE_INSTALL_TARGETS)
    get_target_property(_export_name ${target} EXPORT_NAME)
    if (NOT _export_name)
      set(_export_name ${target})
    endif ()
    if (NOT TARGET rex::${_export_name})
      add_library(rex::${_export_name} ALIAS ${target})
    endif ()
  endforeach ()
endif ()
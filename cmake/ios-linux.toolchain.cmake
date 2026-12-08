# Cross-compiles iOS (arm64) from Linux/WSL using LLVM 18+ and the iOS SDK extracted via 'xtool setup'. SST_IOS_SDK, SST_XTOOL_SDK_BUNDLE, and SST_LLVM_SUFFIX optionally override SDK and LLVM auto-detection. Environment variables are also supported for try_compile compatibility.

set(CMAKE_SYSTEM_NAME iOS)
set(CMAKE_SYSTEM_PROCESSOR arm64)
set(CMAKE_OSX_ARCHITECTURES arm64 CACHE STRING "")

if(NOT CMAKE_OSX_DEPLOYMENT_TARGET)
  set(CMAKE_OSX_DEPLOYMENT_TARGET "16.4" CACHE STRING "")
endif()

list(APPEND CMAKE_TRY_COMPILE_PLATFORM_VARIABLES SST_IOS_SDK SST_XTOOL_SDK_BUNDLE SST_LLVM_SUFFIX SST_IOS_LINKER)


# SDK
if(NOT SST_XTOOL_SDK_BUNDLE)
  if(DEFINED ENV{SST_XTOOL_SDK_BUNDLE})
    set(SST_XTOOL_SDK_BUNDLE "$ENV{SST_XTOOL_SDK_BUNDLE}")
  elseif(DEFINED ENV{XDG_CONFIG_HOME})
    set(SST_XTOOL_SDK_BUNDLE "$ENV{XDG_CONFIG_HOME}/swiftpm/swift-sdks/darwin.artifactbundle")
  else()
    set(SST_XTOOL_SDK_BUNDLE "$ENV{HOME}/.swiftpm/swift-sdks/darwin.artifactbundle")
  endif()
endif()

if(NOT SST_IOS_SDK AND DEFINED ENV{SST_IOS_SDK})
  set(SST_IOS_SDK "$ENV{SST_IOS_SDK}")
endif()

if(NOT SST_IOS_SDK)
  file(GLOB _sst_sdks LIST_DIRECTORIES true "${SST_XTOOL_SDK_BUNDLE}/Developer/Platforms/iPhoneOS.platform/Developer/SDKs/iPhoneOS*.sdk")
  list(FILTER _sst_sdks EXCLUDE REGEX "/iPhoneOS\\.sdk$")   # (a symlink to the versioned one, when present)

  if(NOT _sst_sdks)
    file(GLOB _sst_sdks LIST_DIRECTORIES true "${SST_XTOOL_SDK_BUNDLE}/Developer/Platforms/iPhoneOS.platform/Developer/SDKs/iPhoneOS*.sdk")
  endif()

  if(_sst_sdks)
    list(SORT _sst_sdks COMPARE NATURAL ORDER DESCENDING)
    list(GET _sst_sdks 0 SST_IOS_SDK)
  endif()
endif()

if(NOT SST_IOS_SDK OR NOT EXISTS "${SST_IOS_SDK}/SDKSettings.json")
  message(FATAL_ERROR "ios-linux toolchain: no iOS SDK. Run `xtool setup` (it extracts one from Xcode.xip into ${SST_XTOOL_SDK_BUNDLE}), or set SST_IOS_SDK to an iPhoneOS<version>.sdk folder")
endif()

set(SST_IOS_SDK "${SST_IOS_SDK}" CACHE PATH "iPhoneOS<version>.sdk used for the iOS build" FORCE)
set(ENV{SST_IOS_SDK} "${SST_IOS_SDK}")
set(CMAKE_OSX_SYSROOT "${SST_IOS_SDK}" CACHE PATH "" FORCE)


# The Developer folder above it (Developer/Platforms/iPhoneOS.platform/Developer/SDKs/<sdk>; xcode's clang runtime is in its toolchain
get_filename_component(_sst_dev "${SST_IOS_SDK}/../../../../.." ABSOLUTE)


# LLVM
if(NOT DEFINED SST_LLVM_SUFFIX AND DEFINED ENV{SST_LLVM_SUFFIX})
  set(SST_LLVM_SUFFIX "$ENV{SST_LLVM_SUFFIX}")
endif()

if(NOT DEFINED SST_LLVM_SUFFIX)
  set(SST_LLVM_SUFFIX "")
  foreach(_v 26 25 24 23 22 21 20 19 18)
    find_program(_sst_clang_v NAMES clang-${_v} NO_CACHE)
    if(_sst_clang_v)
      set(SST_LLVM_SUFFIX "-${_v}")
      break()
    endif()
  endforeach()
endif()

set(ENV{SST_LLVM_SUFFIX} "${SST_LLVM_SUFFIX}")
string(REGEX REPLACE "^-" "" _sst_llvm_ver "${SST_LLVM_SUFFIX}")
set(_sst_llvm_hints /usr/lib/llvm-${_sst_llvm_ver}/bin /usr/lib/llvm/${_sst_llvm_ver}/bin)

function(_sst_llvm_tool out)
  find_program(_sst_tool NAMES ${ARGN} HINTS ${_sst_llvm_hints} NO_CACHE)
  if(NOT _sst_tool)
    message(FATAL_ERROR "ios-linux toolchain: none of ${ARGN} found (install clang${SST_LLVM_SUFFIX}, lld${SST_LLVM_SUFFIX} and llvm${SST_LLVM_SUFFIX})")
  endif()
  set(${out} "${_sst_tool}" PARENT_SCOPE)
endfunction()

_sst_llvm_tool(_sst_cc clang${SST_LLVM_SUFFIX} clang)
_sst_llvm_tool(_sst_cxx clang++${SST_LLVM_SUFFIX} clang++)


# The linker: xtool's own ld64.lld first (in its SDK bundle). Recent Xcode SDKs list architectures such as arm64e.x1 in their .tbd stubs, which upstream lld (22 at least) rejects as "malformed file"; xtool's build (Swift's LLVM) reads them. Then the system's ld64.lld
set(SST_IOS_LINKER "" CACHE FILEPATH "ld64.lld for the iOS link (default: xtool's, else ld64.lld${SST_LLVM_SUFFIX})")

if(NOT SST_IOS_LINKER AND DEFINED ENV{SST_IOS_LINKER})
  set(SST_IOS_LINKER "$ENV{SST_IOS_LINKER}")
endif()

if(SST_IOS_LINKER)
  set(_sst_ld "${SST_IOS_LINKER}")
elseif(EXISTS "${SST_XTOOL_SDK_BUNDLE}/toolset/bin/ld64.lld")
  set(_sst_ld "${SST_XTOOL_SDK_BUNDLE}/toolset/bin/ld64.lld")
else()
  _sst_llvm_tool(_sst_ld ld64.lld${SST_LLVM_SUFFIX} ld64.lld)
endif()

set(ENV{SST_IOS_LINKER} "${_sst_ld}")

_sst_llvm_tool(_sst_ar llvm-ar${SST_LLVM_SUFFIX} llvm-ar)
_sst_llvm_tool(_sst_ranlib llvm-ranlib${SST_LLVM_SUFFIX} llvm-ranlib)
_sst_llvm_tool(_sst_int llvm-install-name-tool${SST_LLVM_SUFFIX} llvm-install-name-tool)
_sst_llvm_tool(_sst_strip llvm-strip${SST_LLVM_SUFFIX} llvm-strip)

foreach(_lang C CXX OBJC OBJCXX)
  if(_lang MATCHES "CXX")
    set(CMAKE_${_lang}_COMPILER "${_sst_cxx}")
  else()
    set(CMAKE_${_lang}_COMPILER "${_sst_cc}")
  endif()
  # The deployment target comes from CMAKE_OSX_DEPLOYMENT_TARGET (-miphoneos-version-min)
  set(CMAKE_${_lang}_COMPILER_TARGET "arm64-apple-ios")
endforeach()

set(CMAKE_ASM_COMPILER "${_sst_cc}")
set(CMAKE_ASM_COMPILER_TARGET "arm64-apple-ios")
set(CMAKE_AR "${_sst_ar}" CACHE FILEPATH "" FORCE)
set(CMAKE_RANLIB "${_sst_ranlib}" CACHE FILEPATH "" FORCE)
set(CMAKE_INSTALL_NAME_TOOL "${_sst_int}" CACHE FILEPATH "" FORCE)
set(CMAKE_STRIP "${_sst_strip}" CACHE FILEPATH "" FORCE)


# Linking
set(_sst_link "-fuse-ld=lld --ld-path=${_sst_ld}")
file(GLOB _sst_rt "${_sst_dev}/Toolchains/XcodeDefault.xctoolchain/usr/lib/clang/*/lib/darwin/libclang_rt.ios.a")

if(_sst_rt)
  list(GET _sst_rt 0 _sst_rt)
  string(APPEND _sst_link " ${_sst_rt}")
else()
  message(WARNING "ios-linux toolchain: no libclang_rt.ios.a under ${_sst_dev}/Toolchains (xtool's bundle has it): links may miss ___isPlatformVersionAtLeast")
endif()

set(CMAKE_EXE_LINKER_FLAGS_INIT "${_sst_link}")
set(CMAKE_SHARED_LINKER_FLAGS_INIT "${_sst_link}")
set(CMAKE_MODULE_LINKER_FLAGS_INIT "${_sst_link}")


# Platform-rule fixes that only a rules override can make (see that file)
set(CMAKE_USER_MAKE_RULES_OVERRIDE "${CMAKE_CURRENT_LIST_DIR}/ios-linux.rules.cmake")


# Search the SDK for libraries and headers, the host for programs
set(CMAKE_FIND_ROOT_PATH "${SST_IOS_SDK}")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
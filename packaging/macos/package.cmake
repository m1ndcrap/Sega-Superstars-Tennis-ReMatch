# Usage: cmake -DEXE_DIR=<build folder> -DSRC_DIR=<source folder> -DOUT_DIR=<output folder> -DNAME=<package name> [-DVERSION=x.y] [-DMIN_MACOS=13.3] -P package.cmake
# Packages SST Rematch as a macOS .app bundle and ZIP archive using codesign and ditto. Includes executable, libraries, shaders (SPIR-V packs and the Metal msl.pack), icons, and the Vulkan/MoltenVK runtime (Intel Macs, macOS 13-14). Game data must be provided separately in ~/Library/Application Support/SST Rematch/assets or beside the .app.

if(NOT VERSION)
  set(VERSION "1.0")
endif()
if(NOT MIN_MACOS)
  set(MIN_MACOS "13.3")
endif()

set(_root "${OUT_DIR}/${NAME}")
set(_app "${_root}/SST Rematch.app")
set(_contents "${_app}/Contents")
file(REMOVE_RECURSE "${_root}")
file(MAKE_DIRECTORY "${_contents}/MacOS" "${_contents}/Resources/shaders")

# Copy executable and libraries
set(_exec_perms OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE WORLD_READ WORLD_EXECUTE)
file(GLOB _libs "${EXE_DIR}/*.dylib")
list(FILTER _libs EXCLUDE REGEX "librexgpu-xenos")   # the native renderer replaces the emulated GPU
file(COPY "${EXE_DIR}/sst_rematch" ${_libs} DESTINATION "${_contents}/MacOS" FILE_PERMISSIONS ${_exec_perms})

# Bundle Vulkan and MoltenVK
if(EXISTS "${EXE_DIR}/vulkan/lib/libMoltenVK.dylib")
  file(COPY "${EXE_DIR}/vulkan" DESTINATION "${_contents}/Resources")
else()
  message(FATAL_ERROR "No ${EXE_DIR}/vulkan/lib/libMoltenVK.dylib: build with REXGLUE_USE_VULKAN=ON")
endif()

# Bundle resources and app metadata
file(GLOB _packs "${EXE_DIR}/shaders/*.pack")
if(_packs)
  file(COPY ${_packs} DESTINATION "${_contents}/Resources/shaders")
else()
  message(WARNING "No shader packs in ${EXE_DIR}/shaders: the package will compile every shader on first launch")
endif()
file(COPY "${SRC_DIR}/sst_rematch.icns" DESTINATION "${_contents}/Resources")
set(SST_VERSION "${VERSION}")
set(SST_MIN_MACOS "${MIN_MACOS}")
configure_file("${SRC_DIR}/Info.plist.in" "${_contents}/Info.plist" @ONLY)
file(WRITE "${_contents}/PkgInfo" "APPL????")
file(COPY "${SRC_DIR}/README.txt" DESTINATION "${_root}")

# Strip debug info and ad-hoc sign binaries, preserving symbols for crash logs. Sign nested libraries first, then the app bundle (no notarization).
file(GLOB _macho "${_contents}/MacOS/*" "${_contents}/Resources/vulkan/lib/*.dylib")
find_program(_strip strip)
find_program(_codesign codesign)
if(NOT _codesign)
  message(FATAL_ERROR "codesign not found (Xcode command-line tools)")
endif()

foreach(_bin ${_macho})
  if(IS_SYMLINK "${_bin}" OR IS_DIRECTORY "${_bin}")
    continue()
  endif()
  if(_strip)
    execute_process(COMMAND "${_strip}" -S "${_bin}")
  endif()
  get_filename_component(_bin_name "${_bin}" NAME)
  if(NOT _bin_name STREQUAL "sst_rematch")
    execute_process(COMMAND "${_codesign}" --force --sign - "${_bin}" RESULT_VARIABLE _r)
    if(_r)
      message(FATAL_ERROR "codesign failed on ${_bin}")
    endif()
  endif()
endforeach()

execute_process(COMMAND "${_codesign}" --force --sign - "${_app}" RESULT_VARIABLE _r)
if(_r)
  message(FATAL_ERROR "codesign failed on ${_app}")
endif()
execute_process(COMMAND "${_codesign}" --verify --deep --strict "${_app}" RESULT_VARIABLE _r)
if(_r)
  message(WARNING "codesign --verify reports a problem with ${_app}")
endif()

# Create ZIP while preserving symlinks and signatures
file(REMOVE "${OUT_DIR}/${NAME}.zip")
execute_process(COMMAND ditto -c -k --keepParent "${_root}" "${OUT_DIR}/${NAME}.zip" RESULT_VARIABLE _r)
if(_r)
  message(FATAL_ERROR "ditto failed: ${_r}")
endif()
message(STATUS "macOS package: ${OUT_DIR}/${NAME}.zip")
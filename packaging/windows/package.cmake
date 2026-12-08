# Usage: cmake -DEXE_DIR=<build folder> -DSRC_DIR=<source folder> -DOUT_DIR=<output folder>
#        -DNAME=<package name> [-DCRT_DIR=<Microsoft.VC14x.CRT folder>] -P package.cmake
# Packages the Windows executable, DLLs, shader packs, runtime, and README into a ZIP. The linker map is stored separately for crash analysis.

set(_stage "${OUT_DIR}/${NAME}")
file(REMOVE_RECURSE "${_stage}")
file(MAKE_DIRECTORY "${_stage}/shaders")

file(GLOB _dlls "${EXE_DIR}/*.dll")
list(FILTER _dlls EXCLUDE REGEX "rexgpu-xenos-")   # Replaced by native renderer
file(GLOB _packs "${EXE_DIR}/shaders/*.pack")
file(COPY "${EXE_DIR}/sst_rematch.exe" ${_dlls} "${SRC_DIR}/README.txt" DESTINATION "${_stage}")
if(_packs)
  file(COPY ${_packs} DESTINATION "${_stage}/shaders")
endif()

# Bundle Visual C++ runtime to avoid requiring a separate installation
if(CRT_DIR AND EXISTS "${CRT_DIR}")
  file(GLOB _crt "${CRT_DIR}/*.dll")
  file(COPY ${_crt} DESTINATION "${_stage}")
else()
  message(WARNING "No Visual C++ runtime folder (CRT_DIR): players need the VC++ 2015-2022 redistributable installed")
endif()

foreach(_need sst_rematch.exe dxcompiler.dll dxil.dll SDL3.dll rexbase.dll)
  if(NOT EXISTS "${_stage}/${_need}")
    message(WARNING "${_need} missing from the package")
  endif()
endforeach()

if(EXISTS "${EXE_DIR}/sst_rematch.map")
  file(COPY "${EXE_DIR}/sst_rematch.map" DESTINATION "${OUT_DIR}")   # keep with the release: turns crash report addresses into function names
endif()

file(REMOVE "${OUT_DIR}/${NAME}.zip")
execute_process(COMMAND "${CMAKE_COMMAND}" -E tar cf "${NAME}.zip" --format=zip "${NAME}" WORKING_DIRECTORY "${OUT_DIR}" RESULT_VARIABLE _r)
if(_r)
  message(FATAL_ERROR "zip failed: ${_r}")
endif()
message(STATUS "Windows package: ${OUT_DIR}/${NAME}.zip")
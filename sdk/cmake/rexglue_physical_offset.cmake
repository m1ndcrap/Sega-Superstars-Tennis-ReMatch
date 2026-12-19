# Configure the 0x1000 physical offset for the 0xE0000000 view.
# Hosts with 4 KiB pages can map the offset directly; larger pages require it in recompiled code.
# Enable on ARM64 macOS and Android, configure on ARM64 Linux, and disable elsewhere.
# Sets REX_PHYSICAL_OFFSET_IN_CODE_VALUE (0 or 1) for rexbase.
set(_rex_offset_arm64 FALSE)
if (APPLE AND CMAKE_OSX_ARCHITECTURES)
  if ("arm64" IN_LIST CMAKE_OSX_ARCHITECTURES)
    set(_rex_offset_arm64 TRUE)
  endif ()
elseif (CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|ARM64|arm64)$")
  set(_rex_offset_arm64 TRUE)
endif ()

if (APPLE AND _rex_offset_arm64)
  set(REX_PHYSICAL_OFFSET_IN_CODE ON)
elseif (ANDROID AND _rex_offset_arm64)
  # Add the offset in code to support both 4 KiB and 16 KiB pages.
  set(REX_PHYSICAL_OFFSET_IN_CODE ON)
elseif (CMAKE_SYSTEM_NAME STREQUAL "Linux" AND _rex_offset_arm64)
  set(_rex_offset_default OFF)
  if (NOT CMAKE_CROSSCOMPILING)
    execute_process(
      COMMAND getconf PAGESIZE
      OUTPUT_VARIABLE _rex_host_page_size
      OUTPUT_STRIP_TRAILING_WHITESPACE
      RESULT_VARIABLE _rex_page_size_result
    )
    if (_rex_page_size_result EQUAL 0 AND _rex_host_page_size GREATER 4096)
      set(_rex_offset_default ON)
    endif ()
  endif ()
  option(REX_PHYSICAL_OFFSET_IN_CODE
         "Add the 0x1000 offset of the 0xE0000000 view in code, for hosts with pages above 4 KiB"
         ${_rex_offset_default}
  )
else ()
  set(REX_PHYSICAL_OFFSET_IN_CODE OFF)
endif ()

if (REX_PHYSICAL_OFFSET_IN_CODE)
  set(REX_PHYSICAL_OFFSET_IN_CODE_VALUE 1)
else ()
  set(REX_PHYSICAL_OFFSET_IN_CODE_VALUE 0)
endif ()
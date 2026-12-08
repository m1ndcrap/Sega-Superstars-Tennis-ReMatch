# ReXGlue target configuration, compile/link flags, and runtime staging.
include_guard(GLOBAL)

include(${CMAKE_CURRENT_LIST_DIR}/rexglue_codegen.cmake)
include(${CMAKE_CURRENT_LIST_DIR}/rexglue_recomp_options.cmake)
include(${CMAKE_CURRENT_LIST_DIR}/rexglue_stdlib.cmake)
include(GNUInstallDirs)

# Set RPATH to the executable directory and installed library directory. Use $ORIGIN on Linux or @executable_path on Apple platforms.
function (rexglue_set_rpath target_name origin)
  include(GNUInstallDirs)
  file(RELATIVE_PATH libdir_from_bindir "${CMAKE_INSTALL_FULL_BINDIR}"
       "${CMAKE_INSTALL_FULL_LIBDIR}"
  )
  set(rpath "${origin}")
  if (NOT libdir_from_bindir STREQUAL "")
    list(APPEND rpath "${origin}/${libdir_from_bindir}")
  endif ()
  set_target_properties(
    ${target_name} PROPERTIES INSTALL_RPATH "${rpath}" BUILD_WITH_INSTALL_RPATH ON
  )
endfunction ()

# Add commands to stage the macOS Vulkan loader, MoltenVK, and ICD file.
function (_rexglue_stage_macos_vulkan_runtime out_var target_name)
  if (TARGET Vulkan::Vulkan AND TARGET Vulkan::MoltenVK)
    set(vulkan_loader Vulkan::Vulkan)
    set(moltenvk Vulkan::MoltenVK)
    set(moltenvk_icd "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/MoltenVK_icd.json")
  elseif (TARGET rex::vulkan-loader AND TARGET rex::moltenvk)
    set(vulkan_loader rex::vulkan-loader)
    set(moltenvk rex::moltenvk)
    set(moltenvk_icd "${REXGLUE_MOLTENVK_ICD}")
  else ()
    message(FATAL_ERROR "rexglue: macOS Vulkan runtime targets are unavailable")
  endif ()

  set(commands ${${out_var}})
  list(
    APPEND
    commands
    COMMAND
    ${CMAKE_COMMAND}
    -E
    make_directory
    "$<TARGET_FILE_DIR:${target_name}>/vulkan/lib"
    "$<TARGET_FILE_DIR:${target_name}>/vulkan/share/vulkan/icd.d"
    COMMAND
    ${CMAKE_COMMAND}
    -E
    copy_if_different
    "$<TARGET_FILE:${vulkan_loader}>"
    "$<TARGET_FILE_DIR:${target_name}>/vulkan/lib/libvulkan.1.dylib"
    COMMAND
    ${CMAKE_COMMAND}
    -E
    copy_if_different
    "$<TARGET_FILE:${moltenvk}>"
    "$<TARGET_FILE_DIR:${target_name}>/vulkan/lib/libMoltenVK.dylib"
    COMMAND
    ${CMAKE_COMMAND}
    -E
    copy_if_different
    "${moltenvk_icd}"
    "$<TARGET_FILE_DIR:${target_name}>/vulkan/share/vulkan/icd.d/MoltenVK_icd.json"
  )
  set(${out_var}
      "${commands}"
      PARENT_SCOPE
  )
endfunction ()

# Use the large code model on Linux x86_64. lld avoids GNU ld's dynamic symbol table limit of 65,280 sections.
function (rexglue_uses_large_code_model out_var)
  if (UNIX
      AND NOT APPLE
      AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64"
  )
    set(${out_var}
        ON
        PARENT_SCOPE
    )
  else ()
    set(${out_var}
        OFF
        PARENT_SCOPE
    )
  endif ()
endfunction ()

# Define shared CPU flags for SDK and application targets. Linux x86_64 uses the large code model; macOS uses the small model for ld64 compatibility.
function (rexglue_cpu_flags out_var)
  set(flags "")
  rexglue_uses_large_code_model(large_model)
  if (large_model)
    list(APPEND flags -mcmodel=large)
  elseif (
    UNIX
    AND NOT APPLE
    AND CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|ARM64"
  )
    list(APPEND flags -march=armv8-a)
  endif ()
  if (CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
    list(APPEND flags -msse4.1)
  endif ()
  set(${out_var}
      "${flags}"
      PARENT_SCOPE
  )
endfunction ()

# Define shared linker flags. The large code model requires lld. Clang accepts the full linker path, including versioned installations.
function (rexglue_link_flags out_var)
  set(flags "")
  rexglue_uses_large_code_model(large_model)
  if (large_model)
    find_program(REXGLUE_LLD NAMES ld.lld-20 ld.lld)
    if (NOT REXGLUE_LLD)
      message(FATAL_ERROR "ReXGlue links with lld on Linux x86_64 because of the large code model. Install lld-20 (sudo apt install lld-20) and configure again."
      )
    endif ()
    if (CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
      list(APPEND flags "--ld-path=${REXGLUE_LLD}")
    else ()
      list(APPEND flags -fuse-ld=lld)
    endif ()
  endif ()
  set(${out_var}
      "${flags}"
      PARENT_SCOPE
  )
endfunction ()

# Apply common compile/link flags to host apps and title modules. Runtime staging is handled by rexglue_configure_target.
function (rexglue_apply_target_settings target_name)
  rexglue_cpu_flags(flags)
  target_compile_options(${target_name} PRIVATE ${flags})
  rexglue_link_flags(link_flags)
  target_link_options(${target_name} PRIVATE ${link_flags})
  if (UNIX
      AND NOT APPLE
      AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64"
  )
    target_link_options(${target_name} PRIVATE -Wl,--no-relax)
  endif ()
endfunction ()

# Forward new/delete across executables and shared libraries for safe cross-binary allocation. Static libraries do not need their own forwarders.
function (rexglue_link_host_allocator target_name)
  get_target_property(target_type ${target_name} TYPE)
  if (target_type STREQUAL "EXECUTABLE"
      OR target_type STREQUAL "SHARED_LIBRARY"
      OR target_type STREQUAL "MODULE_LIBRARY"
  )
    target_sources(
      ${target_name} PRIVATE "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/rexglue_host_alloc_stub.cpp"
    )
  endif ()
endfunction ()

# Record a staged file in the host's REXGLUE_RUNTIME_FILES property.
function (_rexglue_add_runtime_file target_name file_name)
  set_property(
    TARGET ${target_name}
    APPEND
    PROPERTY REXGLUE_RUNTIME_FILES "$<TARGET_FILE_DIR:${target_name}>/${file_name}"
  )
endfunction ()

# Stage a library beside the host and relink when it changes.
function (_rexglue_stage_library out_var target_name library)
  _rexglue_add_runtime_file(${target_name} "$<TARGET_FILE_NAME:${library}>")
  set(commands ${${out_var}})
  list(
    APPEND
    commands
    COMMAND
    ${CMAKE_COMMAND}
    -E
    copy_if_different
    $<TARGET_FILE:${library}>
    $<TARGET_FILE_DIR:${target_name}>
  )
  if (WIN32)
    list(
      APPEND
      commands
      COMMAND
      ${CMAKE_COMMAND}
      -DDEST=$<TARGET_FILE_DIR:${target_name}>
      -P
      ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/rexglue_stage_pdbs.cmake
      $<TARGET_FILE:${library}>
    )
  endif ()
  set(${out_var}
      "${commands}"
      PARENT_SCOPE
  )
  set_property(
    TARGET ${target_name}
    APPEND
    PROPERTY LINK_DEPENDS "$<TARGET_FILE:${library}>"
  )
endfunction ()

# List valid EXCLUDE names, including platform-specific modules.
function (_rexglue_get_copy_names out_var)
  _rexglue_get_staged_modules(modules aliases)
  set(${out_var}
      "${modules};rexbase;rexppc;rexkernel;rexapp;TracyClient;SDL3"
      PARENT_SCOPE
  )
endfunction ()

# Find in-tree or imported SDK libraries, skipping excluded names.
function (_rexglue_get_runtime_libs out_var)
  set(excluded ${ARGN})
  set(libs "")
  foreach (pair "rex::base|rexbase" "rex::ppc|rexppc" "rex::kernel|rexkernel" "rex::app|rexapp"
                "rex::TracyClient|TracyClient"
  )
    string(REPLACE "|" ";" candidates "${pair}")
    list(GET candidates -1 pair_name)
    if (pair_name IN_LIST excluded)
      continue()
    endif ()
    foreach (candidate IN LISTS candidates)
      if (TARGET ${candidate})
        list(APPEND libs ${candidate})
        break()
      endif ()
    endforeach ()
  endforeach ()
  set(${out_var}
      "${libs}"
      PARENT_SCOPE
  )
endfunction ()

# Stage imported SDK libraries beside the host on macOS and Linux. TARGET_RUNTIME_DLLS misses these; SDL3 is staged separately.
function (_rexglue_stage_unix_runtime out_var target_name)
  set(commands ${${out_var}})
  _rexglue_get_runtime_libs(runtime_libs ${ARGN})
  foreach (runtime_lib IN LISTS runtime_libs)
    _rexglue_add_runtime_file(${target_name} "$<TARGET_FILE_NAME:${runtime_lib}>")
    list(
      APPEND
      commands
      COMMAND
      ${CMAKE_COMMAND}
      -E
      copy_if_different
      $<TARGET_FILE:${runtime_lib}>
      $<TARGET_FILE_DIR:${target_name}>
    )
  endforeach ()
  set(${out_var}
      "${commands}"
      PARENT_SCOPE
  )
endfunction ()

# Stage all runtime files in one POST_BUILD step. On Windows, copy non-excluded DLLs and PDBs and relink when DLLs change.
function (_rexglue_add_stage_step target_name dll_excludes)
  if (WIN32)
    set(dlls "$<TARGET_RUNTIME_DLLS:${target_name}>")
    foreach (excluded_target IN LISTS dll_excludes)
      set(dlls "$<FILTER:${dlls},EXCLUDE,[/\\\\]$<TARGET_FILE_NAME:${excluded_target}>$>")
    endforeach ()
    set(dll_dir "$<TARGET_FILE_DIR:${target_name}>")
    set(stage_pdbs "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/rexglue_stage_pdbs.cmake")
    set_property(
      TARGET ${target_name}
      APPEND
      PROPERTY LINK_DEPENDS "${dlls}"
    )
    add_custom_command(
      TARGET ${target_name}
      POST_BUILD
      COMMAND "$<$<BOOL:${dlls}>:${CMAKE_COMMAND};-E;copy_if_different;${dlls};${dll_dir}>"
      COMMAND "$<$<BOOL:${dlls}>:${CMAKE_COMMAND};-DDEST=${dll_dir};-P;${stage_pdbs};${dlls}>"
              ${ARGN}
      COMMENT "Copying runtime files for ${target_name}"
      COMMAND_EXPAND_LISTS VERBATIM
    )
  elseif (ARGN)
    set(commands ${ARGN})
    list(POP_FRONT commands)
    add_custom_command(
      TARGET ${target_name}
      POST_BUILD
      COMMAND ${commands}
      COMMENT "Copying runtime files for ${target_name}"
      VERBATIM
    )
  endif ()
endfunction ()

# List provider module targets and their matching installed aliases.
function (_rexglue_get_staged_modules out_targets out_aliases)
  set(${out_targets}
      rexfilesystem
      rexapu
      rexhid
      rexui
      rexgpu
      rexxam
      rexxbdm
      rexgpu-xenos-null
      rexgpu-xenos-vulkan
      rexgpu-xenos-d3d12
      rexapu-sdl3
      rexhid-sdl3
      rexui-sdl3
      rexhid-xinput
      PARENT_SCOPE
  )
  set(${out_aliases}
      rex::filesystem
      rex::apu
      rex::hid
      rex::ui
      rex::gpu
      rex::xam
      rex::xbdm
      rex::gpu-xenos-null
      rex::gpu-xenos-vulkan
      rex::gpu-xenos-d3d12
      rex::apu-sdl3
      rex::hid-sdl3
      rex::ui-sdl3
      rex::hid-xinput
      PARENT_SCOPE
  )
endfunction ()

# Stage dynamically loaded provider modules from in-tree or imported targets. TARGET_RUNTIME_DLLS does not detect these modules.
function (_rexglue_stage_modules out_var target_name)
  set(excluded ${ARGN})
  set(commands ${${out_var}})
  _rexglue_get_staged_modules(staged_targets staged_aliases)
  foreach (module imported IN ZIP_LISTS staged_targets staged_aliases)
    if (module IN_LIST excluded OR (NOT WIN32 AND module STREQUAL "rexhid-xinput"))
      continue()
    endif ()
    if (TARGET ${module})
      set(module_target ${module})
      add_dependencies(${target_name} ${module})
    elseif (TARGET ${imported})
      set(module_target ${imported})
    else ()
      continue()
    endif ()
    _rexglue_stage_library(commands ${target_name} ${module_target})
  endforeach ()
  set(${out_var}
      "${commands}"
      PARENT_SCOPE
  )
endfunction ()

# Stage shared SDL3 for runtime-loaded modules. Use its soname on Linux and macOS.
function (_rexglue_stage_sdl out_var target_name)
  if (NOT TARGET SDL3::SDL3-shared)
    return()
  endif ()
  set(commands ${${out_var}})
  if (WIN32)
    _rexglue_stage_library(commands ${target_name} SDL3::SDL3-shared)
  else ()
    list(
      APPEND
      commands
      COMMAND
      ${CMAKE_COMMAND}
      -E
      copy_if_different
      $<TARGET_FILE:SDL3::SDL3-shared>
      $<TARGET_FILE_DIR:${target_name}>/$<TARGET_SONAME_FILE_NAME:SDL3::SDL3-shared>
    )
    set_property(
      TARGET ${target_name}
      APPEND
      PROPERTY LINK_DEPENDS "$<TARGET_FILE:SDL3::SDL3-shared>"
    )
    _rexglue_add_runtime_file(${target_name} "$<TARGET_SONAME_FILE_NAME:SDL3::SDL3-shared>")
  endif ()
  set(${out_var}
      "${commands}"
      PARENT_SCOPE
  )
endfunction ()

# Return absolute staged runtime file paths, including generator expressions. Call after rexglue_configure_target; use with install(FILES) or file(GENERATE).
function (rexglue_get_runtime_files target_name out_var)
  get_target_property(files ${target_name} REXGLUE_RUNTIME_FILES)
  if (NOT files)
    set(files "")
  endif ()
  set(${out_var}
      "${files}"
      PARENT_SCOPE
  )
endfunction ()

# Validate NO_COPY, EXCLUDE, and other configuration arguments.
function (_rexglue_check_copy_args unparsed missing no_copy excluded)
  if (unparsed)
    list(GET unparsed 0 rejected)
    message(FATAL_ERROR "rexglue_configure_target: '${rejected}' is not accepted. The keywords are NO_COPY and EXCLUDE <name>..."
    )
  endif ()
  if ("EXCLUDE" IN_LIST missing)
    message(FATAL_ERROR "rexglue_configure_target: EXCLUDE needs at least one name")
  endif ()
  if (no_copy AND excluded)
    message(FATAL_ERROR "rexglue_configure_target: NO_COPY copies nothing, so it cannot be combined with EXCLUDE"
    )
  endif ()
  _rexglue_get_copy_names(copy_names)
  foreach (excluded_name IN LISTS excluded)
    if (NOT excluded_name IN_LIST copy_names)
      string(REPLACE ";" ", " valid_names "${copy_names}")
      message(FATAL_ERROR "rexglue_configure_target: EXCLUDE name '${excluded_name}' is not copied. Valid names: ${valid_names}"
      )
    endif ()
  endforeach ()
endfunction ()

# Stage host runtime files after building, skipping excluded items.
function (_rexglue_stage_runtime_files target_name)
  set(excluded ${ARGN})
  set(stage_commands "")
  if (NOT WIN32)
    _rexglue_stage_unix_runtime(stage_commands ${target_name} ${excluded})
  else ()
    _rexglue_get_runtime_libs(runtime_libs ${excluded})
    foreach (runtime_lib IN LISTS runtime_libs)
      _rexglue_stage_library(stage_commands ${target_name} ${runtime_lib})
    endforeach ()
  endif ()

  _rexglue_stage_modules(stage_commands ${target_name} ${excluded})
  if (NOT "SDL3" IN_LIST excluded)
    _rexglue_stage_sdl(stage_commands ${target_name})
  endif ()

  if (APPLE AND NOT CMAKE_SYSTEM_NAME STREQUAL "iOS") # iOS uses Metal only
    _rexglue_stage_macos_vulkan_runtime(stage_commands ${target_name})
  endif ()

  _rexglue_get_runtime_libs(dll_excludes)
  _rexglue_get_runtime_libs(kept_libs ${excluded})
  if (kept_libs)
    list(REMOVE_ITEM dll_excludes ${kept_libs})
  endif ()
  _rexglue_add_stage_step(${target_name} "${dll_excludes}" ${stage_commands})
endfunction ()

# rexglue_configure_target(<target> [NO_COPY] [EXCLUDE <name>...])
# Configure the host build flags, RPATH, allocator, and runtime staging.
# NO_COPY: Skip all runtime copies; other settings still apply.
# EXCLUDE: Skip named SDK libraries, provider modules, or SDL3.
# Platform-specific names are accepted; NO_COPY and EXCLUDE cannot be combined.
function (rexglue_configure_target target_name)
  cmake_parse_arguments(PARSE_ARGV 1 ARG "NO_COPY" "" "EXCLUDE")
  rexglue_check_stdlib()
  _rexglue_check_copy_args(
    "${ARG_UNPARSED_ARGUMENTS}" "${ARG_KEYWORDS_MISSING_VALUES}" "${ARG_NO_COPY}" "${ARG_EXCLUDE}"
  )

  target_compile_definitions(${target_name} PRIVATE REXGLUE_BUILD_CONFIG="$<CONFIG>")

  if (UNIX AND NOT APPLE)
    rexglue_set_rpath(${target_name} "$ORIGIN")
  elseif (APPLE)
    # Resolve staged dylibs beside the executable.
    rexglue_set_rpath(${target_name} "@executable_path")
  endif ()

  rexglue_apply_target_settings(${target_name})
  rexglue_link_host_allocator(${target_name})

  if (WIN32)
    set(optimus_source "${CMAKE_CURRENT_BINARY_DIR}/${target_name}_optimus.cpp")
    configure_file(
      "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/rexglue_optimus.cpp.in" "${optimus_source}" COPYONLY
    )
    target_sources(${target_name} PRIVATE "${optimus_source}")
  endif ()

  if (NOT ARG_NO_COPY)
    _rexglue_stage_runtime_files(${target_name} ${ARG_EXCLUDE})
  endif ()
endfunction ()
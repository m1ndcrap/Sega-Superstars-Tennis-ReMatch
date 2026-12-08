# Builds ReXGlue SDK v0.12.0 with project-specific edits from sdk/ using a linked copy in the build directory. Redirects REXSDK_DIR to the modified copy, leaving the original checkout untouched. SST_SDK_COPY=OFF builds directly from REXSDK_DIR, which must already include the edits.

set(SST_SDK_VERSION "0.12.0")
set(SST_SDK_EDITS "${CMAKE_CURRENT_SOURCE_DIR}/sdk")
option(SST_SDK_COPY "Build the ReXGlue SDK from the build folder's copy with the edited files of sdk/ (REXSDK_DIR itself is left as it is)" ON)

# A link to 'src' at 'dst' or a copy where links can't be made
function(_sst_link_or_copy src dst)
  file(CREATE_LINK "${src}" "${dst}" RESULT _r SYMBOLIC)

  if(_r EQUAL 0)
    return()
  endif()

  get_filename_component(_name "${dst}" NAME)
  get_filename_component(_parent "${dst}" DIRECTORY)

  if(_parent STREQUAL _sst_copy_root AND (_name STREQUAL "out" OR _name STREQUAL ".git"))
    return()
  endif()

  if(IS_DIRECTORY "${src}")
    file(COPY "${src}" DESTINATION "${_parent}")
  else()
    file(COPY_FILE "${src}" "${dst}")
  endif()
endfunction()

if(REXSDK_DIR AND SST_SDK_COPY)
  get_filename_component(_sst_sdk "${REXSDK_DIR}" ABSOLUTE)
  set(_sst_copy "${CMAKE_BINARY_DIR}/rexglue-sdk-sst")
  set(_sst_copy_root "${_sst_copy}")

  # The checkout must be the version the edited files were made from
  file(STRINGS "${_sst_sdk}/CMakeLists.txt" _sst_ver_line REGEX "VERSION [0-9]+\\.[0-9]+\\.[0-9]+" LIMIT_COUNT 1)
  string(REGEX MATCH "[0-9]+\\.[0-9]+\\.[0-9]+" _sst_ver "${_sst_ver_line}")

  if(NOT _sst_ver STREQUAL SST_SDK_VERSION)
    message(FATAL_ERROR "sst_rematch: the ReXGlue SDK at ${_sst_sdk} is ${_sst_ver}; this project needs ${SST_SDK_VERSION} (git checkout v${SST_SDK_VERSION} && git submodule update --init --recursive)")
  endif()

  # The edited files relative to sdk/
  file(GLOB_RECURSE _sst_files LIST_DIRECTORIES false RELATIVE "${SST_SDK_EDITS}" "${SST_SDK_EDITS}/*")
  list(REMOVE_ITEM _sst_files "SST_EDITS.md") # (the notes on the edits, not an SDK file)
  list(SORT _sst_files)
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${SST_SDK_EDITS})
  set(_sst_dirs ".")

  foreach(_f IN LISTS _sst_files)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${SST_SDK_EDITS}/${_f}")
    get_filename_component(_d "${_f}" DIRECTORY)

    while(_d)
      list(APPEND _sst_dirs "${_d}")
      get_filename_component(_d "${_d}" DIRECTORY)
    endwhile()
  endforeach()

  list(REMOVE_DUPLICATES _sst_dirs)
  list(SORT _sst_dirs)

  # A copy made for another file list starts over
  string(SHA1 _sst_list_hash "${_sst_files}")

  if(EXISTS "${_sst_copy}/.sst-edits")
    file(READ "${_sst_copy}/.sst-edits" _sst_old_hash)

    if(NOT _sst_old_hash STREQUAL _sst_list_hash)
      file(REMOVE_RECURSE "${_sst_copy}")
    endif()
  endif()

  foreach(_d IN LISTS _sst_dirs)
    if(IS_SYMLINK "${_sst_copy}/${_d}")
      file(REMOVE "${_sst_copy}/${_d}")
    endif()

    file(MAKE_DIRECTORY "${_sst_copy}/${_d}")
  endforeach()

  # Edited files
  foreach(_f IN LISTS _sst_files)
    if(IS_SYMLINK "${_sst_copy}/${_f}")
      file(REMOVE "${_sst_copy}/${_f}")
    endif()

    file(COPY_FILE "${SST_SDK_EDITS}/${_f}" "${_sst_copy}/${_f}" ONLY_IF_DIFFERENT)
  endforeach()

  # Other files link to the checkout
  foreach(_d IN LISTS _sst_dirs)
    file(GLOB _entries LIST_DIRECTORIES true RELATIVE "${_sst_sdk}/${_d}" "${_sst_sdk}/${_d}/*" "${_sst_sdk}/${_d}/.*")

    foreach(_e IN LISTS _entries)
      if(_e STREQUAL "." OR _e STREQUAL "..")
        continue()
      endif()

      if(_d STREQUAL ".")
        set(_rel "${_e}")
      else()
        set(_rel "${_d}/${_e}")
      endif()

      if(_rel IN_LIST _sst_dirs OR _rel IN_LIST _sst_files)
        continue()
      endif()

      if(NOT EXISTS "${_sst_copy}/${_rel}" AND NOT IS_SYMLINK "${_sst_copy}/${_rel}")
        _sst_link_or_copy("${_sst_sdk}/${_rel}" "${_sst_copy}/${_rel}")
      endif()
    endforeach()
  endforeach()

  file(WRITE "${_sst_copy}/.sst-edits" "${_sst_list_hash}")
  list(LENGTH _sst_files _n)
  message(STATUS "sst_rematch: building ReXGlue ${_sst_ver} from ${_sst_copy} (${_sst_sdk} with the ${_n} edited files of sdk/)")
  set(REXSDK_DIR "${_sst_copy}")
endif()
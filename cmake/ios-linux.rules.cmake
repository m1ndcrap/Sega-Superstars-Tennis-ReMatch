# Included by CMake after its Darwin platform rules (CMAKE_USER_MAKE_RULES_OVERRIDE, from ios-linux.toolchain.cmake).
# On a Linux host Darwin-Initialize can't run sw_vers, so CMake takes the host for an OS X older than 10.5 and turns off -rpath and @rpath install names. The iOS build needs both (the exe finds its frameworks through @rpath).
foreach(_sst_lang C CXX OBJC OBJCXX)
  set(CMAKE_SHARED_LIBRARY_RUNTIME_${_sst_lang}_FLAG "-Wl,-rpath,")
endforeach()

set(CMAKE_LINK_DEPENDENT_LIBRARY_FILES 0)
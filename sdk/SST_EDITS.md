# ReXGlue SDK Edits

This directory contains modified SDK v0.12.0 files in their original SDK paths. During configuration, `cmake/sdk_copy.cmake` copies the SDK from `REXSDK_DIR` into the build directory and replaces the corresponding files. The original checkout remains unchanged.

Edit these files directly; no patches are used.

**Upgrading the SDK:** Compare these files against the original v0.12.0 files and apply the changes to the newer version.

## Changes

| File(s)                                                                                                                                           | Changes                                                                                                                             |
| ------------------------------------------------------------------------------------------------------------------------------------------------- | ----------------------------------------------------------------------------------------------------------------------------------- |
| `include/rex/kernel/title_runtime.h`, `src/kernel/title_runtime.cpp`                                                                              | Expose guest memory through `GetAddressSpace()`.                                                                                    |
| `include/rex/kernel/heap.h`, `src/kernel/memory.cpp`                                                                                              | Track page access changes with `PageTableGeneration()`; support iOS Mach memory mappings.                                           |
| `src/gpu/xenos/command_processor.{h,cpp}`, `src/gpu/xenos/xenos_graphics_driver_base.cpp`                                                         | GPU progress callback, kick-based `WAIT_REG_MEM` sleeps and stats, and bulk register writes.                                        |
| `src/gpu/xenos/host/vulkan/vulkan_device.{h,cpp}`, `vulkan_mem_alloc.cpp`                                                                         | Native renderer Vulkan features and VMA buffer device addresses.                                                                    |
| `src/kernel/xma/context.{h,cpp}`, `decoder.cpp`                                                                                                   | Fix XMA stream endings, packet handling, invalid frames, and decoder recovery; raise decoder thread priority on Apple platforms.    |
| `include/rex/chrono.h`, `src/base/clock.cpp`                                                                                                      | Pause the guest clock while iOS is in the background.                                                                               |
| `src/base/threading_posix.cpp`                                                                                                                    | Disable `SCHED_FIFO` on Darwin; use Mach semaphores for iOS thread suspension.                                                      |
| `src/kernel/kernel_thread.cpp`                                                                                                                    | Reduce iOS guest threads' host stacks to 4 MB.                                                                                      |
| `include/rex/platform.h`                                                                                                                          | Add `REX_PLATFORM_IOS`.                                                                                                             |
| `src/base/memory_posix.cpp`                                                                                                                       | Use a Mach memory entry for the iOS guest arena.                                                                                    |
| `src/base/process_resources_posix.cpp`                                                                                                            | Use `vm_region_64` on iOS.                                                                                                          |
| `src/base/library_name.cpp`                                                                                                                       | Load iOS modules from `Frameworks/<name>.framework/<name>`.                                                                         |
| `src/ui/sdl3/sdl3_ui_driver.cpp`                                                                                                                  | Support UIKit and CAMetalLayer on iOS.                                                                                              |
| `src/ui/ui_system.cpp`                                                                                                                            | Enable Vulkan surfaces for the `sst` driver on Linux.                                                                               |
| `CMakeLists.txt`, `thirdparty/CMakeLists.txt`, `src/gpu/xenos/CMakeLists.txt`, `cmake/rexglue_export_targets.cmake`, `cmake/rexglue_target.cmake` | iOS deployment target, disable Vulkan/MoltenVK, use host ReXGlue for code generation, and exclude the codegen library from exports. |

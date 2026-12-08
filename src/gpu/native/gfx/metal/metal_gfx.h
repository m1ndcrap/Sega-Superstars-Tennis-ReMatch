// Native Metal backend using metal-cpp (iOS and Apple Silicon Macs).
// Shares the SST driver's device and queue to order rendering before presentation.
// Shaders are converted from SPIR-V to MSL.

#pragma once

#include "gpu/native/gfx/gfx.h"

#include <cstdint>
#include <memory>
#include <string>

namespace sst::gfx::metal
{
  // Takes MTLDevice and MTLCommandQueue as void pointers. Requires Metal 3 and iOS 18 / macOS 15; returns null with a reason on failure.
  std::unique_ptr<Device> CreateDevice(void *device, void *queue, std::string *why);

  // Get the MTLTexture for presentation; null for non-Metal textures.
  void *NativeTexture(Texture &texture);

  // Device name and recommended memory (MB) for the initial video preset.
  uint64_t DeviceMemoryMB(void *device, std::string *name);
}
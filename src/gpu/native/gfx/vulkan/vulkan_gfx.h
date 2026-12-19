// The Vulkan backend of gfx (gfx.h), on the SDK's Vulkan device and graphics queue 0 (where the SDK's presenter expects guest output work)

#pragma once

#include "gpu/native/gfx/gfx.h"

#include <cstdint>
#include <memory>

namespace rex::gpu::vulkan
{
  class VulkanProvider;
}

namespace sst::gfx::vulkan
{
  // Null (reason logged) without Vulkan 1.3, buffer device addresses, 64-bit integers, bindless descriptor arrays or timeline semaphores
  std::unique_ptr<Device> CreateDevice(const rex::gpu::vulkan::VulkanProvider &provider);

  // The VkImage behind a texture as an integer, for the driver's frame hand-off. 0 when the texture isn't a Vulkan one
  uint64_t NativeImage(Texture &texture);

  // vk_submit_thread: hands every submit the renderer has queued to the driver, so work put on graphics queue 0 after this (the presenter's copy of the frame) follows it
  void FlushSubmits();
}
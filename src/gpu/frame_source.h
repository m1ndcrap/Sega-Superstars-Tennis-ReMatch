// The frame hand-off between the native renderer (src/gpu/native) and the sst graphics driver (src/gpu/driver), which presents it

#pragma once

#include <cstdint>

namespace rex::gpu
{
  class GraphicsProvider;
}

namespace sst::gpu
{
  struct FrameSource
  {
    void *user = nullptr;

    // Newest finished frame, or nullptr: an ID3D12Resource* (D3D12), a VkImage in TRANSFER_SRC_OPTIMAL (Vulkan) or an MTL::Texture* (Metal), in the presenter's output format. Written on the provider's queue before it's handed over
    void *(*acquire)(void *user, uint32_t *slot, uint32_t *width, uint32_t *height) = nullptr;
    void (*release)(void *user, uint32_t slot) = nullptr;

    // Display aspect ratio for the frames (VIDEO > ASPECT RATIO), e.g. 21:9
    void (*display_aspect)(void *user, uint32_t *x, uint32_t *y) = nullptr;

    // The DXGI format of the frame acquired in 'slot'
    uint32_t (*format)(void *user, uint32_t slot) = nullptr;
  };

  // nullptr detaches the source (the driver presents black). The struct is copied; waits for a copy in progress
  void SetFrameSource(const FrameSource *source);

  // The graphics API of the driver's provider, so the renderer picks the matching backend
  inline constexpr uint32_t kApiD3D12 = 0;
  inline constexpr uint32_t kApiVulkan = 1;
  inline constexpr uint32_t kApiMetal = 2; // (iOS, Apple silicon Macs: src/gpu/driver/metal_presenter.h)
  uint32_t Api();

  // The driver's provider (rex::gpu::d3d12::D3D12Provider, rex::gpu::vulkan::VulkanProvider or metal::MetalProvider by Api()); nullptr until the window has one
  rex::gpu::GraphicsProvider *Provider();

  // Metal: the provider's MTL::Device and MTL::CommandQueue, which the renderer renders on (ordering each frame before the presenter's copy). False without Metal
  bool MetalObjects(void **device, void **queue);

  // The function the command processor calls after each write a guest GPU wait may wait for (src/perf/cpu_waits.cpp)
  void SetProgressCallback(void (*callback)());
}
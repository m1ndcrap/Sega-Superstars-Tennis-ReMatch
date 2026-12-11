// D3D12 backend of gfx (SDK's D3D12 device and direct queue)

#pragma once

#include "gpu/native/gfx/gfx.h"

#include <memory>

namespace rex::gpu::d3d12
{
  class D3D12Provider;
}

namespace sst::gfx::d3d12
{
  std::unique_ptr<Device> CreateDevice(const rex::gpu::d3d12::D3D12Provider &provider);

  // The D3D12 objects behind gfx objects, for D3D12-only code (DRED, F9 capture, the driver hand-off); null for non-D3D12 objects
  ID3D12Device *NativeDevice(Device &device);
  ID3D12CommandQueue *NativeQueue(Device &device);
  ID3D12GraphicsCommandList *NativeList(CommandList &list);
  ID3D12Resource *NativeResource(Texture &texture);
  ID3D12Resource *NativeResource(Buffer &buffer);
  ID3D12RootSignature *NativeRootSignature(Device &device, Layout layout);
}
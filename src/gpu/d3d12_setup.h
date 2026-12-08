// Direct3D 12 setup: GPU choice on dual-GPU PCs

#pragma once

#include <cstdint>
#include <string>

struct ID3D12Device;

namespace sst::gpu
{
  // Before the runtime creates its device: device-removed diagnostics (DRED)
  void ConfigureDevice();

  // The adapter for the driver's device: on dual-GPU PCs the high-performance one unless gpu.d3d12.adapter is set (the SDK takes the first, usually the integrated one). -1: the SDK's choice
  int32_t ChooseAdapter(int32_t configured);

  // Device-removed diagnostics (DRED): the renderer registers its device and a draw-naming function; DumpDeviceRemoved logs the reason, where the GPU stopped and what it drew. Once per process
  using DrawLabelFn = std::string (*)(uint64_t frame, uint32_t draw);
  void SetDiagnosticsDevice(ID3D12Device *device, DrawLabelFn label);
  bool DumpDeviceRemoved(); // false if the device is fine
}
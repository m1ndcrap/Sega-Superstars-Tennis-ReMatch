// Android Vulkan driver selection: use the system driver if it meets renderer requirements, otherwise use Mesa Turnip through adrenotools on Adreno GPUs

#pragma once

namespace sst::gpu::android
{
  // Select the Vulkan driver (auto, system, turnip) before provider creation. Register Turnip via SetAndroidVulkanLibrary and report unsupported devices.
  void ChooseVulkanDriver();
}
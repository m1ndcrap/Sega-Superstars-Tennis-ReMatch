// Copyright 2025 Ben Vanik. All rights reserved
// Released under the BSD license - see LICENSE in the root for more details
// Derived from Xenia: Xbox 360 Emulator Research Project
// Modified by Tom Clay, 2026 - Adapted for ReXGlue runtime

#pragma once

#include <bit>
#include <memory>
#include <mutex>
#include <vector>

#include "gpu/xenos/host/vulkan/vulkan_instance.h"
#include "gpu/xenos/host/vulkan/vulkan_settings.h"
#include <rex/types.h>
#include <rex/utility.h>

namespace rex
{
  namespace gpu
  {
    namespace vulkan
    {
      class VulkanDevice : public rex::NonCopyable
      {
        struct Key
        {
        };

      public:
        explicit VulkanDevice(Key, const VulkanInstance *vulkan_instance, VkPhysicalDevice physical_device);

        // Creates a device with the requested features, or returns nullptr if unsupported or creation fails.
        static std::unique_ptr<VulkanDevice> CreateIfSupported(const VulkanInstance *vulkan_instance, VkPhysicalDevice physical_device, bool with_gpu_emulation, bool with_swapchain, const VulkanSettings &settings);

        ~VulkanDevice();

        const VulkanInstance *GetVulkanInstance() const { return vulkan_instance_; }

        VkPhysicalDevice GetPhysicalDevice() const { return physical_device_; }

        // Highest Vulkan API version used (ignores patch).
        static constexpr u32 kHighestUsedAPIVersion = VK_MAKE_API_VERSION(0, 1, 3, 0);

        struct Properties
        {
          u32 apiVersion = VK_MAKE_API_VERSION(0, 1, 0, 0);
          u32 driverVersion = 0;
          u32 vendorID = 0;
          u32 deviceID = 0;
          char deviceName[VK_MAX_PHYSICAL_DEVICE_NAME_SIZE] = {};

          u32 maxImageDimension2D = 4096;
          u32 maxImageDimension3D = 256;
          u32 maxImageDimensionCube = 4096;
          u32 maxImageArrayLayers = 256;
          u32 maxStorageBufferRange = static_cast<u32>(1) << 27;
          u32 maxSamplerAllocationCount = 4000;
          u32 maxPerStageDescriptorSamplers = 16;
          u32 maxPerStageDescriptorStorageBuffers = 4;
          u32 maxPerStageDescriptorSampledImages = 16;
          u32 maxPerStageResources = 128;
          u32 maxVertexOutputComponents = 64;
          u32 maxTessellationEvaluationOutputComponents = 64;
          u32 maxGeometryInputComponents = 64;
          u32 maxGeometryOutputComponents = 64;
          u32 maxFragmentInputComponents = 64;
          u32 maxFragmentCombinedOutputResources = 4;
          f32 maxSamplerAnisotropy = 1.0f;
          u32 maxViewportDimensions[2] = {4096, 4096};
          VkDeviceSize minUniformBufferOffsetAlignment = 256;
          VkDeviceSize minStorageBufferOffsetAlignment = 256;
          u32 maxFramebufferWidth = 4096;
          u32 maxFramebufferHeight = 4096;
          VkSampleCountFlags framebufferColorSampleCounts = VK_SAMPLE_COUNT_1_BIT | VK_SAMPLE_COUNT_4_BIT;
          VkSampleCountFlags framebufferDepthSampleCounts = VK_SAMPLE_COUNT_1_BIT | VK_SAMPLE_COUNT_4_BIT;
          VkSampleCountFlags framebufferStencilSampleCounts = VK_SAMPLE_COUNT_1_BIT | VK_SAMPLE_COUNT_4_BIT;
          VkSampleCountFlags framebufferNoAttachmentsSampleCounts = VK_SAMPLE_COUNT_1_BIT | VK_SAMPLE_COUNT_4_BIT;
          VkSampleCountFlags sampledImageColorSampleCounts = VK_SAMPLE_COUNT_1_BIT | VK_SAMPLE_COUNT_4_BIT;
          VkSampleCountFlags sampledImageIntegerSampleCounts = VK_SAMPLE_COUNT_1_BIT;
          VkSampleCountFlags sampledImageDepthSampleCounts = VK_SAMPLE_COUNT_1_BIT | VK_SAMPLE_COUNT_4_BIT;
          VkSampleCountFlags sampledImageStencilSampleCounts = VK_SAMPLE_COUNT_1_BIT | VK_SAMPLE_COUNT_4_BIT;
          bool standardSampleLocations = false;
          VkDeviceSize optimalBufferCopyOffsetAlignment = 1;
          VkDeviceSize optimalBufferCopyRowPitchAlignment = 1;
          VkDeviceSize nonCoherentAtomSize = 256;

          bool robustBufferAccess = false;
          bool fullDrawIndexUint32 = false;
          bool independentBlend = false;
          bool geometryShader = false;
          bool tessellationShader = false;
          bool sampleRateShading = false;
          bool depthClamp = false;
          bool fillModeNonSolid = false;
          bool samplerAnisotropy = false;
          bool occlusionQueryPrecise = false;
          bool vertexPipelineStoresAndAtomics = false;
          bool fragmentStoresAndAtomics = false;
          bool shaderClipDistance = false;
          bool shaderCullDistance = false;
          bool sparseBinding = false;
          bool sparseResidencyBuffer = false;

          // VK_KHR_sampler_mirror_clamp_to_edge (core in Vulkan 1.2)
          bool samplerMirrorClampToEdge = false;

          // VK_KHR_uniform_buffer_standard_layout (core in Vulkan 1.2)
          bool uniformBufferStandardLayout = false;

          // VK_EXT_scalar_block_layout (core in Vulkan 1.2)
          bool scalarBlockLayout = false;

          // VK_KHR_portability_subset
          bool constantAlphaColorBlendFactors = false;
          bool imageViewFormatReinterpretation = false;
          bool imageViewFormatSwizzle = false;
          bool pointPolygons = false;
          bool separateStencilMaskRef = false;
          bool shaderSampleRateInterpolationFunctions = false;

          // VK_KHR_driver_properties (core in Vulkan 1.2)
          VkDriverId driverID = static_cast<VkDriverId>(0);

          // VK_KHR_shader_float_controls (core in Vulkan 1.2)
          bool shaderSignedZeroInfNanPreserveFloat32 = false;
          bool shaderDenormFlushToZeroFloat32 = false;
          bool shaderRoundingModeRTEFloat32 = false;

          // VK_EXT_fragment_shader_interlock
          bool fragmentShaderSampleInterlock = false;
          bool fragmentShaderPixelInterlock = false;

          // VK_EXT_shader_demote_to_helper_invocation (core in Vulkan 1.3)
          bool shaderDemoteToHelperInvocation = false;

          // VK_KHR_dynamic_rendering (core in Vulkan 1.3)
          bool dynamicRendering = false;

          // Native renderer features, enabled when supported even without GPU emulation.
          // Supports SPIR-V device addresses and bindless descriptors.
          bool shaderInt64 = false;
          bool bufferDeviceAddress = false;
          bool descriptorIndexing = false;
          bool runtimeDescriptorArray = false;
          bool descriptorBindingPartiallyBound = false;
          bool descriptorBindingVariableDescriptorCount = false;
          bool descriptorBindingSampledImageUpdateAfterBind = false;
          bool descriptorBindingUpdateUnusedWhilePending = false;
          bool shaderSampledImageArrayNonUniformIndexing = false;
          bool timelineSemaphore = false;
          bool synchronization2 = false;

          // VK_EXT_non_seamless_cube_map
          bool nonSeamlessCubeMap = false;

          // VK_EXT_custom_border_color
          bool customBorderColors = false;
          bool customBorderColorWithoutFormat = false;
          u32 maxCustomBorderColorSamplers = 0;

          // VK_EXT_robustness2
          bool nullDescriptor = false;

          // VK_EXT_graphics_pipeline_library: shader stages compiled on their own, linked into pipelines later
          bool graphicsPipelineLibrary = false;
          bool graphicsPipelineLibraryFastLinking = false;
        };

        // Core properties and enabled extensions and features.
        const Properties &GetProperties() const { return properties_; }

        // Additional enabled API extensions. Versioned flags also cover core promotion.
        struct Extensions
        {
          bool ext_KHR_swapchain = false;
          bool ext_1_1_KHR_dedicated_allocation = false;
          bool ext_EXT_shader_stencil_export = false;
          bool ext_1_1_KHR_get_memory_requirements2 = false;
          bool ext_1_2_KHR_image_format_list = false;

          // Optional features need their own flags
          bool ext_1_1_KHR_sampler_ycbcr_conversion = false;
          bool ext_1_1_KHR_bind_memory2 = false;
          bool ext_1_2_KHR_spirv_1_4 = false;
          bool ext_EXT_memory_budget = false;
          bool ext_EXT_custom_border_color = false;
          bool ext_EXT_robustness2 = false;
          bool ext_KHR_pipeline_library = false;
          bool ext_EXT_graphics_pipeline_library = false;
          bool ext_1_3_KHR_maintenance4 = false;
          bool ext_1_3_KHR_dynamic_rendering = false;
        };

        const Extensions &GetExtensions() const { return extensions_; }

        VkDevice GetDevice() const { return device_; }

        struct Functions
        {
#define REX_VK_FUNCTION(name) PFN_##name name = nullptr;

// Declares a function pointer using the promoted core function name.
#define REX_VK_FUNCTION_PROMOTED(extension_name, core_name) PFN_##core_name core_name = nullptr;
#include "gpu/xenos/host/vulkan/functions/device_1_0.inc"
#include "gpu/xenos/host/vulkan/functions/device_khr_swapchain.inc"
#include "gpu/xenos/host/vulkan/functions/device_1_1_khr_get_memory_requirements2.inc"
#include "gpu/xenos/host/vulkan/functions/device_1_1_khr_bind_memory2.inc"
#include "gpu/xenos/host/vulkan/functions/device_1_3_khr_maintenance4.inc"
#include "gpu/xenos/host/vulkan/functions/device_1_3_khr_dynamic_rendering.inc"
#undef REX_VK_FUNCTION_PROMOTED
#undef REX_VK_FUNCTION
        };

        const Functions &GetFunctions() const { return functions_; }

        template <typename Object>
        void SetObjectName(const VkObjectType object_type, const Object object_handle, const char *const object_name) const
        {
          if (!GetVulkanInstance()->GetExtensions().ext_EXT_debug_utils)
          {
            return;
          }

          VkDebugUtilsObjectNameInfoEXT object_name_info;
          object_name_info.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_OBJECT_NAME_INFO_EXT;
          object_name_info.pNext = nullptr;
          object_name_info.objectType = object_type;
          object_name_info.objectHandle = std::bit_cast<u64>(object_handle);
          object_name_info.pObjectName = object_name;
          GetVulkanInstance()->GetFunctions().vkSetDebugUtilsObjectNameEXT(GetDevice(), &object_name_info);
        }

        struct Queue
        {
          // Vulkan queues require external synchronization.
          std::recursive_mutex mutex;
          VkQueue queue = nullptr;

          explicit Queue(const VkQueue queue) : queue(queue) {}

          class Acquisition
          {
          public:
            explicit Acquisition(Queue &queue) : lock_(queue.mutex), queue_(queue.queue) {}

            VkQueue GetQueue() const { return queue_; }

          private:
            std::unique_lock<std::recursive_mutex> lock_;
            VkQueue queue_;
          };

          Acquisition Acquire() { return Acquisition(*this); }
        };

        struct QueueFamily
        {
          VkQueueFlags queue_flags = 0;
          bool may_support_presentation = false;
          std::vector<std::unique_ptr<Queue>> queues;
        };

        const std::vector<QueueFamily> &GetQueueFamilies() const { return queue_families_; }
        u32 GetQueueFamilyGraphicsCompute() const { return queue_family_graphics_compute_; }

        // Sparse binding queue family, or UINT32_MAX if unavailable or disabled. May share the graphics/compute queue family.
        u32 GetQueueFamilySparseBinding() const { return queue_family_sparse_binding_; }

        Queue::Acquisition AcquireQueue(const u32 queue_family_index, const u32 queue_index) const
        {
          return GetQueueFamilies()[queue_family_index].queues[queue_index]->Acquire();
        }

        struct MemoryTypes
        {
          u32 device_local = 0b0;
          u32 host_visible = 0b0;
          u32 host_coherent = 0b0;
          u32 host_cached = 0b0;
        };

        const MemoryTypes &GetMemoryTypes() const { return memory_types_; }

        // Whether vulkan.require_geometry_shader was set at creation.
        bool IsGeometryShaderRequired() const { return requires_geometry_shader_; }

        // Whether vulkan.require_fill_mode_non_solid was set at creation.
        bool IsFillModeNonSolidRequired() const { return requires_fill_mode_non_solid_; }

      private:
        bool requires_geometry_shader_ = false;
        bool requires_fill_mode_non_solid_ = false;

        const VulkanInstance *vulkan_instance_ = nullptr;
        VkPhysicalDevice physical_device_ = nullptr;

        Properties properties_;
        Extensions extensions_;

        VkDevice device_ = nullptr;

        Functions functions_;

        std::vector<QueueFamily> queue_families_;
        u32 queue_family_graphics_compute_ = UINT32_MAX;
        u32 queue_family_sparse_binding_ = UINT32_MAX;

        MemoryTypes memory_types_;
      };
    }
  }
}
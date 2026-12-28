// The Vulkan backend of gfx

#if defined(__ANDROID__)
#include "platform/android_app.h"
#endif
#include "gpu/native/gfx/vulkan/vulkan_gfx.h"
#include "gpu/native/gfx/hlsl_kernels.h"
#include "gpu/native/app_memory.h"
#include "gpu/app_background.h"

#include <rex/logging/log_category.h>
#include "gpu/xenos/host/vulkan/vulkan_mem_alloc.h"
#include "gpu/xenos/host/vulkan/vulkan_provider.h"
#include "gpu/native/gfx/vulkan/pipeline_halves.h"

#include <algorithm>
#include <initializer_list>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <deque>
#include <thread>
#include <new>
#include <cmath>
#include <cstring>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <mutex>
#include <shared_mutex>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#if defined(__APPLE__)
#include <TargetConditionals.h>
#if TARGET_OS_IPHONE
#include <os/proc.h> // os_proc_available_memory
#include <mach/mach.h>
#include <malloc/malloc.h>
#include <objc/message.h>
#include <objc/runtime.h>

extern "C" void *MTLCreateSystemDefaultDevice(void); // (Metal.framework; declared here to keep this file plain C++)
#endif
#endif

#if defined(__APPLE__) && TARGET_OS_IPHONE
namespace
{
  // iOS: can Metal make a texture of this size right now? MoltenVK crashes on a nil texture at first use, so a same-size Private texture is made and freed here first
  bool MetalCanMakeTexture(uint32_t type, uint32_t vk_format, uint32_t width, uint32_t height, uint32_t depth, uint32_t layers, uint32_t mips, uint32_t texel_bytes, bool render_target)
  {
    using Id = void *;
    using Sel = SEL;
    static Id device = MTLCreateSystemDefaultDevice();
    static Id desc_class = reinterpret_cast<Id>(objc_getClass("MTLTextureDescriptor"));

    if (!device || !desc_class)
      return true; // (can't tell)

    // The Metal format MoltenVK uses for this VkFormat (common ones; mvkMTLPixelFormatFromVkFormat hangs at start-up), else a colour format of the same texel size
    unsigned long format = 0;

    switch (vk_format)
    {
    case VK_FORMAT_R8_UNORM:
      format = 10;
      break;
    case VK_FORMAT_R8_SNORM:
      format = 12;
      break;
    case VK_FORMAT_R16_UNORM:
      format = 20;
      break;
    case VK_FORMAT_R16_SFLOAT:
      format = 25;
      break;
    case VK_FORMAT_R8G8_UNORM:
      format = 30;
      break;
    case VK_FORMAT_R8G8_SNORM:
      format = 32;
      break;
    case VK_FORMAT_R32_SFLOAT:
      format = 55;
      break;
    case VK_FORMAT_R16G16_UNORM:
      format = 60;
      break;
    case VK_FORMAT_R16G16_SNORM:
      format = 62;
      break;
    case VK_FORMAT_R16G16_SFLOAT:
      format = 65;
      break;
    case VK_FORMAT_R8G8B8A8_UNORM:
      format = 70;
      break;
    case VK_FORMAT_R8G8B8A8_SRGB:
      format = 71;
      break;
    case VK_FORMAT_R8G8B8A8_SNORM:
      format = 72;
      break;
    case VK_FORMAT_B8G8R8A8_UNORM:
      format = 80;
      break;
    case VK_FORMAT_B8G8R8A8_SRGB:
      format = 81;
      break;
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
      format = 90;
      break;
    case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
      format = 92;
      break;
    case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
      format = 94;
      break;
    case VK_FORMAT_R32G32_SFLOAT:
      format = 105;
      break;
    case VK_FORMAT_R16G16B16A16_UNORM:
      format = 110;
      break;
    case VK_FORMAT_R16G16B16A16_SNORM:
      format = 112;
      break;
    case VK_FORMAT_R16G16B16A16_SFLOAT:
      format = 115;
      break;
    case VK_FORMAT_R32G32B32A32_SFLOAT:
      format = 125;
      break;
    case VK_FORMAT_D32_SFLOAT:
      format = 252;
      break;
    case VK_FORMAT_D32_SFLOAT_S8_UINT:
      format = 260;
      break;
    default:
      format = texel_bytes <= 1 ? 10 : texel_bytes == 2 ? 30
                                   : texel_bytes <= 4   ? 70
                                   : texel_bytes <= 8   ? 115
                                                        : 125;
      break;
    }

    auto send_id = reinterpret_cast<Id (*)(Id, Sel)>(objc_msgSend);
    auto send_set = reinterpret_cast<void (*)(Id, Sel, unsigned long)>(objc_msgSend);
    auto send_new = reinterpret_cast<Id (*)(Id, Sel, Id)>(objc_msgSend);
    auto send_void = reinterpret_cast<void (*)(Id, Sel)>(objc_msgSend);
    static Sel s_new = sel_registerName("new"), s_release = sel_registerName("release"), s_type = sel_registerName("setTextureType:"), s_format = sel_registerName("setPixelFormat:"),
               s_width = sel_registerName("setWidth:"), s_height = sel_registerName("setHeight:"), s_depth = sel_registerName("setDepth:"), s_array = sel_registerName("setArrayLength:"),
               s_mips = sel_registerName("setMipmapLevelCount:"), s_storage = sel_registerName("setStorageMode:"), s_usage = sel_registerName("setUsage:"),
               s_make = sel_registerName("newTextureWithDescriptor:");

    Id d = send_id(desc_class, s_new);

    if (!d)
      return true;

    send_set(d, s_type, type);
    send_set(d, s_format, format);
    send_set(d, s_width, width);
    send_set(d, s_height, height);
    send_set(d, s_depth, depth);
    send_set(d, s_array, layers);
    send_set(d, s_mips, mips);
    send_set(d, s_storage, 2);                       // MTLStorageModePrivate
    send_set(d, s_usage, render_target ? 1 | 4 : 1); // ShaderRead (| RenderTarget)
    Id t = send_new(device, s_make, d);
    send_void(d, s_release);

    if (!t)
      return false;

    send_void(t, s_release);
    return true;
  }
}
#endif

#include "platform/cvars.h"

SST_CVAR(bool, pipeline_cache_file, true, "Vulkan: read the saved pipeline cache (cache/pipelines.vulkan.bin) at start; false deletes it and starts a new one");
#if defined(__ANDROID__)
SST_CVAR(bool, vk_fence_thread, true, "Vulkan: a thread of its own follows the GPU's progress (waits on the timeline semaphore), so the render thread never asks the driver (Turnip on KGSL: asking right after a submit waited for the GPU to finish that frame)");
#else
SST_CVAR(bool, vk_fence_thread, false, "Vulkan: a thread of its own follows the GPU's progress (waits on the timeline semaphore), so the render thread never asks the driver (Turnip on KGSL: asking right after a submit waited for the GPU to finish that frame)");
#endif
#if defined(__ANDROID__)
SST_CVAR(int32_t, vk_fence_poll_us, 500, "Vulkan fence thread: 0 waits in the driver for each submit; above 0 asks without waiting and sleeps this long between asks");
#else
SST_CVAR(int32_t, vk_fence_poll_us, 0, "Vulkan fence thread: 0 waits in the driver for each submit; above 0 asks without waiting and sleeps this long between asks");
#endif
#if defined(__ANDROID__)
SST_CVAR(bool, vk_submit_thread, false, "Vulkan: vkQueueSubmit runs on a thread of its own, so the render thread goes on to the next frame");
#else
SST_CVAR(bool, vk_submit_thread, false, "Vulkan: vkQueueSubmit runs on a thread of its own, so the render thread goes on to the next frame");
#endif
#if defined(__ANDROID__)
SST_CVAR(bool, vk_submit_fences, true, "Vulkan (with vk_fence_thread): each submit signals a fence of its own instead of the timeline semaphore. Turnip on KGSL emulates timeline semaphores, and its clean-up of finished points inside vkQueueSubmit waited for the GPU to finish the submit before (runs 014-017: 7-8 ms of each vkQueueSubmit)");
#else
SST_CVAR(bool, vk_submit_fences, false, "Vulkan (with vk_fence_thread): each submit signals a fence of its own instead of the timeline semaphore");
#endif
SST_CVAR(bool, vk_skip_redundant, true, "Vulkan: skip binding the pipeline / index buffer already bound (less MoltenVK encoding)");
SST_CVAR(bool, vk_clears_per_image, true, "Vulkan: a barrier or copy only runs the deferred clears of its own image (others stay deferred until their target's next render pass)");
SST_CVAR(bool, vk_discard_loads, true, "Vulkan: a render pass that starts by overwriting its whole target (a full-size copy) doesn't load the old contents (tile-based GPUs: no read of the target into tile memory)");
SST_CVAR(bool, vk_deferred_clears, true, "Vulkan: a whole-target clear outside a render pass is kept until the target is next drawn to and done by that render pass's load (tile-based GPUs - Apple's: no pass of its own that reads the target in, clears it and writes it out)");
SST_CVAR(bool, mvk_pipeline_cache, true, "MoltenVK (macOS / iOS): use a VkPipelineCache, saved to cache/pipelines.vulkan.bin - later runs skip converting each shader to Metal source again");

namespace sst::gfx::vulkan
{
  namespace
  {
    using rex::gpu::vulkan::VulkanDevice;
    using rex::gpu::vulkan::VulkanProvider;

    // Device functions, loaded here (the SDK's table only has what its own backends use)
#define SST_VK_FUNCTIONS(X)         \
  X(vkCreateImageView)              \
  X(vkDestroyImageView)             \
  X(vkCreateSampler)                \
  X(vkDestroySampler)               \
  X(vkCreateDescriptorSetLayout)    \
  X(vkDestroyDescriptorSetLayout)   \
  X(vkCreateDescriptorPool)         \
  X(vkDestroyDescriptorPool)        \
  X(vkAllocateDescriptorSets)       \
  X(vkUpdateDescriptorSets)         \
  X(vkCreatePipelineLayout)         \
  X(vkDestroyPipelineLayout)        \
  X(vkCreateShaderModule)           \
  X(vkDestroyShaderModule)          \
  X(vkCreateGraphicsPipelines)      \
  X(vkCreateComputePipelines)       \
  X(vkDestroyPipeline)              \
  X(vkCreatePipelineCache)          \
  X(vkDestroyPipelineCache)         \
  X(vkGetPipelineCacheData)         \
  X(vkCreateQueryPool)              \
  X(vkDestroyQueryPool)             \
  X(vkCreateCommandPool)            \
  X(vkDestroyCommandPool)           \
  X(vkResetCommandPool)             \
  X(vkAllocateCommandBuffers)       \
  X(vkBeginCommandBuffer)           \
  X(vkEndCommandBuffer)             \
  X(vkQueueSubmit)                  \
  X(vkCreateSemaphore)              \
  X(vkDestroySemaphore)             \
  X(vkGetSemaphoreCounterValue)     \
  X(vkWaitSemaphores)               \
  X(vkCreateFence)                  \
  X(vkDestroyFence)                 \
  X(vkWaitForFences)                \
  X(vkResetFences)                  \
  X(vkGetBufferDeviceAddress)       \
  X(vkDeviceWaitIdle)               \
  X(vkCmdPipelineBarrier)           \
  X(vkCmdBeginRendering)            \
  X(vkCmdEndRendering)              \
  X(vkCmdClearAttachments)          \
  X(vkCmdSetViewport)               \
  X(vkCmdSetScissor)                \
  X(vkCmdSetBlendConstants)         \
  X(vkCmdBindPipeline)              \
  X(vkCmdBindDescriptorSets)        \
  X(vkCmdPushConstants)             \
  X(vkCmdBindVertexBuffers2)        \
  X(vkCmdBindIndexBuffer)           \
  X(vkCmdSetPrimitiveTopology)      \
  X(vkCmdSetPrimitiveRestartEnable) \
  X(vkCmdDraw)                      \
  X(vkCmdDrawIndexed)               \
  X(vkCmdDispatch)                  \
  X(vkCmdCopyBufferToImage)         \
  X(vkCmdCopyBuffer)                \
  X(vkCmdWriteTimestamp)            \
  X(vkCmdBeginQuery)                \
  X(vkCmdEndQuery)                  \
  X(vkCmdCopyQueryPoolResults)      \
  X(vkCmdResetQueryPool)

    struct Fn
    {
#define SST_VK_DECLARE(name) PFN_##name name = nullptr;
      SST_VK_FUNCTIONS(SST_VK_DECLARE)
#undef SST_VK_DECLARE
      PFN_vkCmdInsertDebugUtilsLabelEXT vkCmdInsertDebugUtilsLabelEXT = nullptr;
    };

    constexpr VkShaderStageFlags kStages = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    constexpr uint32_t kPushBytes = 40;
    constexpr uint32_t kPushBlitSource = 32;
    constexpr uint32_t kPushBlitSampler = 36;
    constexpr uint32_t kSets = 4;

    uint32_t Binding(uint32_t slot)
    {
      return slot < 15 ? slot : 15;
    }

    bool IsDepth(VkFormat f)
    {
      return f == VK_FORMAT_D32_SFLOAT_S8_UINT || f == VK_FORMAT_D24_UNORM_S8_UINT || f == VK_FORMAT_D32_SFLOAT || f == VK_FORMAT_D16_UNORM || f == VK_FORMAT_D16_UNORM_S8_UINT;
    }

    bool HasStencil(VkFormat f)
    {
      return f == VK_FORMAT_D32_SFLOAT_S8_UINT || f == VK_FORMAT_D24_UNORM_S8_UINT || f == VK_FORMAT_D16_UNORM_S8_UINT;
    }

    VkImageAspectFlags FullAspect(VkFormat f)
    {
      if (!IsDepth(f))
        return VK_IMAGE_ASPECT_COLOR_BIT;

      return VK_IMAGE_ASPECT_DEPTH_BIT | (HasStencil(f) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
    }

    // A D3D12 resource state as Vulkan sees it
    struct Sync
    {
      VkPipelineStageFlags stage = 0;
      VkAccessFlags access = 0;
      VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    };

    Sync MapState(D3D12_RESOURCE_STATES s)
    {
      Sync r;

      if (s == D3D12_RESOURCE_STATE_COMMON)
        return {VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, VK_IMAGE_LAYOUT_GENERAL};

      uint32_t layouts = 0; // distinct layouts asked for

      auto want = [&](VkImageLayout l)
      {
        if (r.layout != l)
          ++layouts;

        r.layout = l;
      };

      const auto has = [&](D3D12_RESOURCE_STATES bit)
      { return (uint32_t(s) & uint32_t(bit)) != 0; };

      if (has(D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER))
      {
        r.stage |= VK_PIPELINE_STAGE_VERTEX_INPUT_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
        r.access |= VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_UNIFORM_READ_BIT | VK_ACCESS_SHADER_READ_BIT;
      }

      if (has(D3D12_RESOURCE_STATE_INDEX_BUFFER))
      {
        r.stage |= VK_PIPELINE_STAGE_VERTEX_INPUT_BIT;
        r.access |= VK_ACCESS_INDEX_READ_BIT;
      }

      if (has(D3D12_RESOURCE_STATE_RENDER_TARGET))
      {
        r.stage |= VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        r.access |= VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        want(VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
      }

      if (has(D3D12_RESOURCE_STATE_UNORDERED_ACCESS))
      {
        r.stage |= VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
        r.access |= VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        want(VK_IMAGE_LAYOUT_GENERAL);
      }

      if (has(D3D12_RESOURCE_STATE_DEPTH_WRITE))
      {
        r.stage |= VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
        r.access |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        want(VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
      }

      const bool shader_read = has(D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) || has(D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);

      if (has(D3D12_RESOURCE_STATE_DEPTH_READ))
      {
        r.stage |= VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
        r.access |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
        want(VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
      }

      if (has(D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE))
      {
        r.stage |= VK_PIPELINE_STAGE_VERTEX_SHADER_BIT;
        r.access |= VK_ACCESS_SHADER_READ_BIT;
      }

      if (has(D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE))
      {
        r.stage |= VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
        r.access |= VK_ACCESS_SHADER_READ_BIT;
      }

      // Depth read + sampling: the depth read-only layout allows both
      if (shader_read && !has(D3D12_RESOURCE_STATE_DEPTH_READ))
        want(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);

      if (has(D3D12_RESOURCE_STATE_STREAM_OUT))
      {
        r.stage |= VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        r.access |= VK_ACCESS_MEMORY_WRITE_BIT;
      }

      if (has(D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT))
      {
        r.stage |= VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT;
        r.access |= VK_ACCESS_INDIRECT_COMMAND_READ_BIT;
      }

      if (has(D3D12_RESOURCE_STATE_COPY_DEST) || has(D3D12_RESOURCE_STATE_RESOLVE_DEST))
      {
        r.stage |= VK_PIPELINE_STAGE_TRANSFER_BIT;
        r.access |= VK_ACCESS_TRANSFER_WRITE_BIT;
        want(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
      }

      if (has(D3D12_RESOURCE_STATE_COPY_SOURCE) || has(D3D12_RESOURCE_STATE_RESOLVE_SOURCE))
      {
        r.stage |= VK_PIPELINE_STAGE_TRANSFER_BIT;
        r.access |= VK_ACCESS_TRANSFER_READ_BIT;
        want(VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
      }

      if (layouts > 1)
        r.layout = VK_IMAGE_LAYOUT_GENERAL;

      if (!r.stage)
        r.stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;

      return r;
    }

    VkComponentSwizzle Component(uint32_t c, VkComponentSwizzle identity)
    {
      switch (c)
      {
      case 0:
        return VK_COMPONENT_SWIZZLE_R;

      case 1:
        return VK_COMPONENT_SWIZZLE_G;

      case 2:
        return VK_COMPONENT_SWIZZLE_B;

      case 3:
        return VK_COMPONENT_SWIZZLE_A;

      case 4:
        return VK_COMPONENT_SWIZZLE_ZERO;

      case 5:
        return VK_COMPONENT_SWIZZLE_ONE;

      default:
        return identity;
      }
    }

    VkComponentMapping Components(UINT mapping)
    {
      return {Component(mapping & 7, VK_COMPONENT_SWIZZLE_R), Component((mapping >> 3) & 7, VK_COMPONENT_SWIZZLE_G), Component((mapping >> 6) & 7, VK_COMPONENT_SWIZZLE_B), Component((mapping >> 9) & 7, VK_COMPONENT_SWIZZLE_A)};
    }

    VkBlendFactor BlendFactor(D3D12_BLEND b)
    {
      switch (b)
      {
      case D3D12_BLEND_ZERO:
        return VK_BLEND_FACTOR_ZERO;

      case D3D12_BLEND_ONE:
        return VK_BLEND_FACTOR_ONE;

      case D3D12_BLEND_SRC_COLOR:
        return VK_BLEND_FACTOR_SRC_COLOR;

      case D3D12_BLEND_INV_SRC_COLOR:
        return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;

      case D3D12_BLEND_SRC_ALPHA:
        return VK_BLEND_FACTOR_SRC_ALPHA;

      case D3D12_BLEND_INV_SRC_ALPHA:
        return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;

      case D3D12_BLEND_DEST_ALPHA:
        return VK_BLEND_FACTOR_DST_ALPHA;

      case D3D12_BLEND_INV_DEST_ALPHA:
        return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;

      case D3D12_BLEND_DEST_COLOR:
        return VK_BLEND_FACTOR_DST_COLOR;

      case D3D12_BLEND_INV_DEST_COLOR:
        return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;

      case D3D12_BLEND_SRC_ALPHA_SAT:
        return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;

      case D3D12_BLEND_BLEND_FACTOR:
        return VK_BLEND_FACTOR_CONSTANT_COLOR;

      case D3D12_BLEND_INV_BLEND_FACTOR:
        return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;

      case D3D12_BLEND_SRC1_COLOR:
        return VK_BLEND_FACTOR_SRC1_COLOR;

      case D3D12_BLEND_INV_SRC1_COLOR:
        return VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR;

      case D3D12_BLEND_SRC1_ALPHA:
        return VK_BLEND_FACTOR_SRC1_ALPHA;

      case D3D12_BLEND_INV_SRC1_ALPHA:
        return VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA;

      case D3D12_BLEND(20): // D3D12_BLEND_ALPHA_FACTOR (newer headers)
        return VK_BLEND_FACTOR_CONSTANT_ALPHA;

      case D3D12_BLEND(21): // D3D12_BLEND_INV_ALPHA_FACTOR
        return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;

      default:
        return VK_BLEND_FACTOR_ONE;
      }
    }

    VkBlendOp BlendOp(D3D12_BLEND_OP op)
    {
      switch (op)
      {
      case D3D12_BLEND_OP_SUBTRACT:
        return VK_BLEND_OP_SUBTRACT;

      case D3D12_BLEND_OP_REV_SUBTRACT:
        return VK_BLEND_OP_REVERSE_SUBTRACT;

      case D3D12_BLEND_OP_MIN:
        return VK_BLEND_OP_MIN;

      case D3D12_BLEND_OP_MAX:
        return VK_BLEND_OP_MAX;

      default:
        return VK_BLEND_OP_ADD;
      }
    }

    // D3D12 numbers its comparison functions and stencil ops from 1 in Vulkan's order
    VkCompareOp CompareOp(D3D12_COMPARISON_FUNC f)
    {
      return f >= D3D12_COMPARISON_FUNC_NEVER && f <= D3D12_COMPARISON_FUNC_ALWAYS ? VkCompareOp(f - 1) : VK_COMPARE_OP_ALWAYS;
    }

    VkStencilOp StencilOp(D3D12_STENCIL_OP op)
    {
      return op >= D3D12_STENCIL_OP_KEEP && op <= D3D12_STENCIL_OP_DECR ? VkStencilOp(op - 1) : VK_STENCIL_OP_KEEP;
    }

    VkSamplerAddressMode AddressMode(D3D12_TEXTURE_ADDRESS_MODE m, bool mirror_clamp)
    {
      switch (m)
      {
      case D3D12_TEXTURE_ADDRESS_MODE_MIRROR:
        return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;

      case D3D12_TEXTURE_ADDRESS_MODE_CLAMP:
        return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;

      case D3D12_TEXTURE_ADDRESS_MODE_BORDER:
        return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;

      case D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE:
        return mirror_clamp ? VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE : VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;

      default:
        return VK_SAMPLER_ADDRESS_MODE_REPEAT;
      }
    }

    VkPrimitiveTopology Topology(D3D_PRIMITIVE_TOPOLOGY t)
    {
      switch (t)
      {
      case D3D_PRIMITIVE_TOPOLOGY_POINTLIST:
        return VK_PRIMITIVE_TOPOLOGY_POINT_LIST;

      case D3D_PRIMITIVE_TOPOLOGY_LINELIST:
        return VK_PRIMITIVE_TOPOLOGY_LINE_LIST;

      case D3D_PRIMITIVE_TOPOLOGY_LINESTRIP:
        return VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;

      case D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP:
        return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;

      default:
        return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
      }
    }

    bool IsStrip(D3D_PRIMITIVE_TOPOLOGY t)
    {
      return t == D3D_PRIMITIVE_TOPOLOGY_LINESTRIP || t == D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP;
    }

    // Texel size: bytes per texel, or per 4x4 block for block-compressed formats (block = 4)
    struct FormatInfo
    {
      VkFormat vk = VK_FORMAT_UNDEFINED;
      uint32_t bytes = 0;
      uint32_t block = 1;
    };

    class Dev;
    std::atomic<Dev *> g_submit_flusher{nullptr}; // (the device whose queued submits FlushSubmits hands over)

    class VulkanTexture final : public Texture
    {
    public:
      explicit VulkanTexture(Dev &dev);
      ~VulkanTexture() override;
      void SetName(std::string_view name) override;

      VkImageView AddView(const VkImageViewCreateInfo &info);

      Dev &dev_;
      std::shared_ptr<std::atomic<bool>> alive_; // false once the device is gone (objects released after it are leaked)
      VkImage image = VK_NULL_HANDLE;
      VmaAllocation allocation = nullptr;
      VkFormat format = VK_FORMAT_UNDEFINED;
      VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT;
      VkExtent3D extent = {1, 1, 1};
      uint32_t mips = 1, layers = 1;
      VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
      bool volume = false, cube_compatible = false;

    private:
      std::mutex views_mutex_;
      std::vector<VkImageView> views_; // every view made on the image, destroyed with it
    };

    class VulkanBuffer final : public Buffer
    {
    public:
      explicit VulkanBuffer(Dev &dev);
      ~VulkanBuffer() override;
      void SetName(std::string_view name) override;
      const uint8_t *Map(size_t begin, size_t end) override;
      void Unmap() override {}

      Dev &dev_;
      std::shared_ptr<std::atomic<bool>> alive_; // false once the device is gone (objects released after it are leaked)
      VkBuffer buffer = VK_NULL_HANDLE;
      VmaAllocation allocation = nullptr;
      uint8_t *mapped = nullptr;
      HeapType heap = HeapType::kDefault;
    };

    class VulkanPipeline final : public Pipeline
    {
    public:
      explicit VulkanPipeline(Dev &dev);
      ~VulkanPipeline() override;

      Dev &dev_;
      std::shared_ptr<std::atomic<bool>> alive_; // false once the device is gone (objects released after it are leaked)
      VkPipeline pipeline = VK_NULL_HANDLE;
      bool strip_cut = false;
      bool vertex_input = false; // has vertex bindings (and so the dynamic stride state)

      // MoltenVK: depth / cull state is dynamic, so pipelines differing only in it share one VkPipeline (owned by `shared`); these are set at bind time
      struct Shared
      {
        Shared(Dev &d, VkPipeline p) : dev(d), pipeline(p) {}
        Shared(const Shared &) = delete;
        Shared &operator=(const Shared &) = delete;
        ~Shared();

        Dev &dev;
        VkPipeline pipeline = VK_NULL_HANDLE;
      };

      std::shared_ptr<Shared> shared;
      bool dynamic_depth = false;
      VkCullModeFlags cull = VK_CULL_MODE_NONE;
      VkFrontFace front = VK_FRONT_FACE_CLOCKWISE;
      VkBool32 depth_test = VK_FALSE, depth_write = VK_FALSE;
      VkCompareOp depth_op = VK_COMPARE_OP_ALWAYS;
      float bias_constant = 0, bias_clamp = 0, bias_slope = 0;
    };

    class VulkanTimestampPool final : public TimestampPool
    {
    public:
      explicit VulkanTimestampPool(Dev &dev);
      ~VulkanTimestampPool() override;

      Dev &dev_;
      std::shared_ptr<std::atomic<bool>> alive_; // false once the device is gone (objects released after it are leaked)
      VkQueryPool pool = VK_NULL_HANDLE;
      uint32_t count = 0;
    };

    // An RTV / DSV table entry
    struct TargetView
    {
      VkImageView view = VK_NULL_HANDLE;
      VkExtent2D extent = {0, 0};
      VkFormat format = VK_FORMAT_UNDEFINED;
      VkImageAspectFlags aspect = 0;
      VkImage image = VK_NULL_HANDLE; // (the view's image: deferred clears are only run for barriers / copies on it)
    };

    class VulkanCommandList;

    class Dev final : public Device
    {
    public:
      explicit Dev(const VulkanProvider &provider) : vk_(*provider.GetVulkanDevice()) {}
      ~Dev() override;

      bool Initialize();

      Backend backend() const override
      {
        return Backend::kVulkan;
      }

      ShaderFormat shader_format() const override
      {
        return ShaderFormat::kSpirv;
      }

      KernelLanguage kernel_language() const override
      {
        return compute_layout_ ? KernelLanguage::kHlslSpirv : KernelLanguage::kNone;
      }

      void *ComputeKernel(const std::string *source, std::string_view entry) override
      {
        return source && kernels_ ? kernels_->Get(*source, entry) : nullptr;
      }

      VkPipelineLayout compute_layout() const
      {
        return compute_layout_;
      }

      TextureRef CreateTexture(const D3D12_RESOURCE_DESC &desc, D3D12_RESOURCE_STATES initial, const D3D12_CLEAR_VALUE *clear) override;
      BufferRef CreateBuffer(uint64_t size, HeapType heap, D3D12_RESOURCE_STATES initial) override;
      uint64_t TextureBytes(const D3D12_RESOURCE_DESC &desc) override;
      void Footprints(const D3D12_RESOURCE_DESC &desc, uint32_t first, uint32_t count, D3D12_PLACED_SUBRESOURCE_FOOTPRINT *footprints, uint32_t *rows, uint64_t *row_bytes, uint64_t *total) override;
      bool SupportsSamples(DXGI_FORMAT format, uint32_t samples) override;

      bool SupportsSampling(DXGI_FORMAT format) override
      {
        const VkFormat f = Format(format).vk;
        return f != VK_FORMAT_UNDEFINED && (Features(f) & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) != 0;
      }

      bool CreateTables(TableSizes &sizes) override;
      void WriteSrv(uint32_t slot, Texture &texture, const D3D12_SHADER_RESOURCE_VIEW_DESC &desc) override;
      void WriteSampler(uint32_t slot, const D3D12_SAMPLER_DESC &desc) override;
      void WriteRtv(uint32_t slot, Texture &texture, const D3D12_RENDER_TARGET_VIEW_DESC *desc) override;
      void WriteDsv(uint32_t slot, Texture &texture, const D3D12_DEPTH_STENCIL_VIEW_DESC *desc) override;
      bool CreateLayouts() override;

      PipelineRef CreatePipeline(const PipelineDesc &desc, int32_t *error) override
      {
        return BuildPipeline(desc, VK_NULL_HANDLE, error);
      }

      std::unique_ptr<PipelineCache> OpenPipelineCache(const std::filesystem::path &path) override;
      bool OpenShaderHalves(const std::filesystem::path &path) override;
      bool PrepareShader(const ShaderCode &code, bool vertex, bool keep) override;

      PipelineRef LinkPipeline(const PipelineDesc &desc, bool build) override
      {
        return halves_.ok() ? BuildPipeline(desc, VK_NULL_HANDLE, nullptr, build ? Halves::kBuild : Halves::kLink) : nullptr;
      }

      PipelineCache *ShaderHalvesCache() override
      {
        return halves_cache_.get();
      }

      TimestampPoolRef CreateTimestampPool(uint32_t count) override;
      TimestampPoolRef CreateSampleCountPool(uint32_t count) override;
      TimestampPoolRef CreateQueries(VkQueryType type, uint32_t count);

      uint64_t TimestampFrequency() override
      {
        return timestamp_period_ > 0 ? uint64_t(1e9 / double(timestamp_period_)) : 0;
      }

      std::unique_ptr<CommandList> CreateCommandList(uint32_t slots) override;
      uint64_t Submit(CommandList &list, CommandList *first) override;

      struct SubmitStats
      {
        double lock_ms = 0, call_ms = 0, call_max_ms = 0, gate_ms = 0, setup_lock_ms = 0, setup_ms = 0, collect_ms = 0, collect_max_ms = 0;
        uint64_t behind = 0, behind_before = 0, freed = 0;
        double queued_ms = 0, room_ms = 0; // (vk_submit_thread: a submit's time in the queue; the render thread's waits for room)
        uint32_t count = 0;
      } submit_stats_; // (Submit: the render thread only)
      uint64_t CompletedFence() override;
      void WaitFence(uint64_t value) override;

      uint64_t LastSubmitted() const override
      {
        return submitted_.load(std::memory_order_acquire);
      }

      void FreeReleased() override;
      std::string MemoryStats() override;
      std::string CompileStats() override;
      std::string SubmitStats() override;

      uint64_t GpuMemoryUsed() override
      {
        VmaBudget budgets[VK_MAX_MEMORY_HEAPS] = {};
        vmaGetHeapBudgets(allocator_, budgets);
        const VkPhysicalDeviceMemoryProperties *mp = nullptr;
        vmaGetMemoryProperties(allocator_, &mp);
        uint64_t used = 0;

        for (uint32_t i = 0; mp && i < mp->memoryHeapCount; ++i)
          used += budgets[i].usage;

        return used;
      }

      // MoltenVK: Metal always restarts strips at the cut index, so primitive restart stays on and isn't dynamic state
      bool moltenvk() const { return moltenvk_; }

      // (MoltenVK: the dynamic depth / cull state of shared pipelines, see VulkanPipeline::Shared; null elsewhere)
      struct DepthFns
      {
        PFN_vkCmdSetCullMode cull = nullptr;
        PFN_vkCmdSetFrontFace front = nullptr;
        PFN_vkCmdSetDepthTestEnable test = nullptr;
        PFN_vkCmdSetDepthWriteEnable write = nullptr;
        PFN_vkCmdSetDepthCompareOp op = nullptr;
        PFN_vkCmdSetDepthBias bias = nullptr;
        bool ok() const { return cull && front && test && write && op && bias; }
      };
      const DepthFns &depth_fns() const { return depth_fns_; }

      // For the objects and the command list
      const Fn &fn() const
      {
        return fn_;
      }

      VkDevice device() const
      {
        return device_;
      }

      VmaAllocator allocator() const
      {
        return allocator_;
      }

      const VulkanDevice &vk() const
      {
        return vk_;
      }

      VkPipelineLayout layout() const
      {
        return layout_;
      }

      const VkDescriptorSet *sets() const
      {
        return sets_;
      }

      bool has_sets() const
      {
        return sets_[0] != VK_NULL_HANDLE;
      }

      uint32_t blit_sampler() const
      {
        return blit_sampler_slot_;
      }

      const TargetView &Rtv(uint32_t slot) const
      {
        return slot < rtvs_.size() ? rtvs_[slot] : kNoTarget;
      }

      const TargetView &Dsv(uint32_t slot) const
      {
        return slot < dsvs_.size() ? dsvs_[slot] : kNoTarget;
      }

      // Destroys an object once the GPU is past everything submitted so far (and the list being recorded)
      void Retire(std::function<void()> destroy);

      // Command buffer for work that must run before the next submitted list (initial layouts, query resets). Call under SetupLock
      VkCommandBuffer SetupCommands();

      std::unique_lock<std::mutex> SetupLock()
      {
        return std::unique_lock<std::mutex>(setup_mutex_);
      }

      // GPU address -> buffer (vertex / index buffers are bound by address)
      void TrackBuffer(VulkanBuffer *buffer);
      void ForgetBuffer(VulkanBuffer *buffer);
      VulkanBuffer *FindBuffer(GpuAddress address, VkDeviceSize *offset);

      FormatInfo Format(DXGI_FORMAT f) const;
      VkFormatFeatureFlags Features(VkFormat f);

      // kNo: the whole pipeline compiled here. kLink / kBuild: from the two shaders compiled on their own (PipelineHalves); kLink only if both are ready
      enum class Halves : uint8_t
      {
        kNo,
        kLink,
        kBuild
      };
      PipelineRef BuildPipeline(const PipelineDesc &desc, VkPipelineCache cache, int32_t *error, Halves halves = Halves::kNo);
      PipelineHalves halves_;
      std::unique_ptr<PipelineCache> halves_cache_;

      template <class T>
      void Name(VkObjectType type, T handle, std::string_view name) const
      {
        const std::string s(name);
        vk_.SetObjectName(type, handle, s.c_str());
      }

      const VkPhysicalDeviceProperties &physical_properties() const
      {
        return physical_properties_;
      }

    private:
      static inline const TargetView kNoTarget = {};

      bool Load();
      size_t Collect(); // (returns how many it freed)
      VkShaderModule Module(const ShaderCode &code);

      const VulkanDevice &vk_;
      VkDevice device_ = VK_NULL_HANDLE;
      Fn fn_;
      bool loaded_ = false;

    public:
      const std::shared_ptr<std::atomic<bool>> alive = std::make_shared<std::atomic<bool>>(true);

    private:
      VmaAllocator allocator_ = nullptr;
      VmaPool big_pool_ = nullptr;           // iOS: textures (CreateTexture)
      std::atomic<int64_t> pool_full_ms_{0}; // when a new heap last couldn't be made
      uint32_t family_ = 0;
      VkPhysicalDeviceProperties physical_properties_ = {};
      float timestamp_period_ = 0;
      uint32_t timestamp_bits_ = 0;
      VkFormat d24s8_ = VK_FORMAT_D24_UNORM_S8_UINT;
      bool moltenvk_ = false;
      DepthFns depth_fns_;
      std::mutex shared_pipelines_mutex_;
      std::unordered_map<uint64_t, std::weak_ptr<VulkanPipeline::Shared>> shared_pipelines_;
      uint64_t shared_hits_ = 0, shared_builds_ = 0;
      PFN_vkGetPhysicalDeviceImageFormatProperties image_format_properties_ = nullptr;
      PFN_vkVoidFunction mvk_performance_ = nullptr; // (MoltenVK's vkGetPerformanceStatisticsMVK)
      double mvk_last_[11][2] = {};                  // (each compile activity's count and total ms at the last CompileStats)
      double mvk_queue_last_[9][2] = {};             // (the same for the queue activities, at the last SubmitStats)
      std::atomic<int64_t> low_memory_logged_{0};
      std::atomic<uint32_t> memory_refusals_{0};

      VkSemaphore timeline_ = VK_NULL_HANDLE;
      std::atomic<uint64_t> submitted_{0};

      // vk_fence_thread: the GPU's progress, followed by fence_thread_ (CompletedFence reads completed_)
      void FenceThread();
      void NoteCompleted(uint64_t value);
      std::atomic<uint64_t> completed_{0};
      std::thread fence_thread_;
      std::mutex fence_mutex_;
      std::condition_variable fence_cv_;
      bool fence_stop_ = false;
      std::atomic<bool> fence_thread_on_{false};

      // vk_submit_fences: a fence per submit (value, fence) in submit order, followed by the fence thread; spare fences reused
      bool use_fences_ = false;
      std::deque<std::pair<uint64_t, VkFence>> fences_inflight_; // (fence_mutex_)
      std::vector<VkFence> fences_spare_;                        // (fence_mutex_)
      std::condition_variable completed_cv_;                     // (fence_mutex_: WaitFence waits on it)

      // vk_submit_thread: submits queued by Submit, handed to the driver in order by submit_thread_ (at most 2 waiting)
      struct PendingSubmit
      {
        VkCommandBuffer cbs[3] = {};
        uint32_t n = 0;
        uint64_t value = 0;
        std::chrono::steady_clock::time_point queued;
      };
      void SubmitThread();
      void DriverSubmit(const PendingSubmit &p);
      std::thread submit_thread_;
      std::mutex submit_mutex_;
      std::condition_variable submit_cv_, submit_room_cv_;
      std::deque<PendingSubmit> pending_submits_;
      bool submit_busy_ = false, submit_stop_ = false;
      bool submit_thread_on_ = false;
      std::mutex submit_stats_mutex_;

    public:
      // Every queued submit handed to the driver (before other work goes on graphics queue 0 that must follow it: the presenter's copy of the frame)
      void FlushSubmits();

    private:
      std::mutex garbage_mutex_;
      std::vector<std::pair<uint64_t, std::function<void()>>> garbage_;

      struct SetupBuffer
      {
        VkCommandPool pool = VK_NULL_HANDLE;
        VkCommandBuffer cb = VK_NULL_HANDLE;
        uint64_t fence = 0;
      };

      std::mutex setup_mutex_;
      SetupBuffer setup_;                   // being recorded (cb null: none)
      std::vector<SetupBuffer> setup_done_; // submitted, reused once their fence completes

      std::shared_mutex buffers_mutex_;
      std::map<GpuAddress, VulkanBuffer *> buffers_;

      std::mutex formats_mutex_;
      std::unordered_map<uint32_t, VkFormatFeatureFlags> formats_;

      // View tables
      std::mutex tables_mutex_;
      VkDescriptorSetLayout set_layouts_[kSets] = {};
      VkDescriptorPool pool_ = VK_NULL_HANDLE;
      VkDescriptorSet sets_[kSets] = {};
      uint32_t srv_count_ = 0, sampler_count_ = 0, blit_sampler_slot_ = 0;
      std::vector<VkSampler> samplers_;
      std::vector<TargetView> rtvs_, dsvs_;
      VkPipelineLayout layout_ = VK_NULL_HANDLE;
      std::unordered_set<uint64_t> warned_;

      // Compute (GPU memexport): kernels by device address in push constants, compiled by DXC; none without subgroup arithmetic in compute shaders
      bool CreateCompute();
      VkPipelineLayout compute_layout_ = VK_NULL_HANDLE;
      std::unique_ptr<HlslKernels> kernels_;

      bool WarnOnce(uint64_t key)
      {
        return warned_.insert(key).second;
      }
    };

    // objects
    VulkanTexture::VulkanTexture(Dev &dev) : dev_(dev), alive_(dev.alive) {}
    VulkanBuffer::VulkanBuffer(Dev &dev) : dev_(dev), alive_(dev.alive) {}
    VulkanPipeline::VulkanPipeline(Dev &dev) : dev_(dev), alive_(dev.alive) {}
    VulkanTimestampPool::VulkanTimestampPool(Dev &dev) : dev_(dev), alive_(dev.alive) {}

    VulkanTexture::~VulkanTexture()
    {
      if (!*alive_)
        return;

      std::vector<VkImageView> views;

      {
        std::lock_guard lock(views_mutex_);
        views.swap(views_);
      }

      Dev &dev = dev_;
      VkImage image_ = image;
      VmaAllocation allocation_ = allocation;

      dev.Retire([&dev, views = std::move(views), image_, allocation_]
                 {
        for (VkImageView v : views)
          dev.fn().vkDestroyImageView(dev.device(), v, nullptr);

        if (image_)
          vmaDestroyImage(dev.allocator(), image_, allocation_); });
    }

    void VulkanTexture::SetName(std::string_view name)
    {
      dev_.Name(VK_OBJECT_TYPE_IMAGE, image, name);
    }

    VkImageView VulkanTexture::AddView(const VkImageViewCreateInfo &info)
    {
      VkImageView view = VK_NULL_HANDLE;

      if (dev_.fn().vkCreateImageView(dev_.device(), &info, nullptr, &view) != VK_SUCCESS)
        return VK_NULL_HANDLE;

      std::lock_guard lock(views_mutex_);
      views_.push_back(view);
      return view;
    }

    VulkanBuffer::~VulkanBuffer()
    {
      if (!*alive_)
        return;

      dev_.ForgetBuffer(this);
      Dev &dev = dev_;
      VkBuffer buffer_ = buffer;
      VmaAllocation allocation_ = allocation;

      dev.Retire([&dev, buffer_, allocation_]
                 {
        if (buffer_)
          vmaDestroyBuffer(dev.allocator(), buffer_, allocation_); });
    }

    void VulkanBuffer::SetName(std::string_view name)
    {
      dev_.Name(VK_OBJECT_TYPE_BUFFER, buffer, name);
    }

    const uint8_t *VulkanBuffer::Map(size_t begin, size_t end)
    {
      if (!mapped)
        return nullptr;

      if (end > begin)
        vmaInvalidateAllocation(dev_.allocator(), allocation, begin, end - begin);

      return mapped;
    }

    VulkanPipeline::~VulkanPipeline()
    {
      if (!*alive_)
        return;

      if (shared)
        return; // (Shared's destructor, when the last pipeline using the VkPipeline goes)

      Dev &dev = dev_;
      VkPipeline p = pipeline;

      dev.Retire([&dev, p]
                 {
        if (p)
          dev.fn().vkDestroyPipeline(dev.device(), p, nullptr); });
    }

    VulkanPipeline::Shared::~Shared()
    {
      Dev &d = dev;
      VkPipeline p = pipeline;

      if (!*d.alive || !p)
        return;

      d.Retire([&d, p]
               { d.fn().vkDestroyPipeline(d.device(), p, nullptr); });
    }

    VulkanTimestampPool::~VulkanTimestampPool()
    {
      if (!*alive_)
        return;

      Dev &dev = dev_;
      VkQueryPool p = pool;

      dev.Retire([&dev, p]
                 {
        if (p)
          dev.fn().vkDestroyQueryPool(dev.device(), p, nullptr); });
    }

    // command list
    class VulkanCommandList final : public CommandList
    {
    public:
      explicit VulkanCommandList(Dev &dev);
      ~VulkanCommandList() override;
      bool Create(uint32_t slots);

      void Begin(uint32_t slot, std::string_view name) override;
      void End() override;

      void Barrier(Texture &texture, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) override;
      void Barrier(Buffer &buffer, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) override;

      void ClearRtv(uint32_t rtv, const float color[4], const D3D12_RECT *rects, uint32_t rect_count) override;
      void ClearDsv(uint32_t dsv, D3D12_CLEAR_FLAGS flags, float depth, uint8_t stencil, const D3D12_RECT *rects, uint32_t rect_count) override;
      void SetTargets(uint32_t rtv, uint32_t dsv) override;

      void SetViewport(const D3D12_VIEWPORT &v) override;
      void SetScissor(const D3D12_RECT &rect) override;

      void SetBlendFactor(const float factor[4]) override
      {
        // (set for every draw; the same nearly always. Redundant state commands each cost MoltenVK encoding time)
        if (blend_known_ && std::memcmp(blend_, factor, sizeof(blend_)) == 0)
          return;

        std::memcpy(blend_, factor, sizeof(blend_));
        blend_known_ = true;
        fn_.vkCmdSetBlendConstants(cb_, factor);
      }

      void SetLayout(Layout layout) override;
      void SetPipeline(Pipeline &pipeline) override;
      void SetDrawConstants(GpuAddress vs, GpuAddress ps, GpuAddress shared) override;
      void SetBlitConstants(const int32_t *values, uint32_t count) override;
      void SetBlitSource(uint32_t srv) override;

      void SetVertexBuffer(uint32_t slot, GpuAddress address, uint32_t size, uint32_t stride) override;
      void SetIndexBuffer(GpuAddress address, uint32_t size, DXGI_FORMAT format) override;
      void SetTopology(D3D_PRIMITIVE_TOPOLOGY topology) override;
      void Draw(uint32_t vertices, uint32_t first_vertex) override;
      void DrawIndexed(uint32_t indices, uint32_t first_index, int32_t base_vertex) override;

      void CopyBufferToTexture(Texture &dst, uint32_t subresource, Buffer &src, const D3D12_PLACED_SUBRESOURCE_FOOTPRINT &footprint) override;
      void CopyBuffer(Buffer &dst, uint64_t dst_offset, Buffer &src, uint64_t src_offset, uint64_t size) override;
      void CopyBufferAll(Buffer &dst, Buffer &src) override;

      void WriteTimestamp(TimestampPool &pool, uint32_t index) override;

      void CountNextDraw(TimestampPool &pool, uint32_t index) override
      {
        auto &p = static_cast<VulkanTimestampPool &>(pool);
        count_pool_ = index < p.count ? p.pool : VK_NULL_HANDLE;
        count_index_ = index;
        took_count_ = false;
      }

      bool TookCount() const override { return took_count_; }

      // Around one draw, inside its render pass
      void BeginCount()
      {
        if (count_pool_)
          fn_.vkCmdBeginQuery(cb_, count_pool_, count_index_, dev_.vk().GetProperties().occlusionQueryPrecise ? VK_QUERY_CONTROL_PRECISE_BIT : 0);
      }

      void EndCount()
      {
        if (!count_pool_)
          return;

        fn_.vkCmdEndQuery(cb_, count_pool_, count_index_);
        count_pool_ = VK_NULL_HANDLE;
        took_count_ = true;
      }

      VkQueryPool count_pool_ = VK_NULL_HANDLE;
      uint32_t count_index_ = 0;
      bool took_count_ = false;
      void ResolveTimestamps(TimestampPool &pool, uint32_t first, uint32_t count, Buffer &dst, uint64_t dst_offset) override;

      void Marker(std::string_view text) override;
      void Dispatch(void *kernel, const GpuAddress *buffers, uint32_t count, uint32_t threads, bool barrier) override;

      void DiscardNext(uint32_t rtv, const D3D12_RECT &covered) override;

      uint64_t DiscardedLoads() const override
      {
        return discarded_loads_;
      }

      VkCommandBuffer cb() const
      {
        return cb_;
      }

    private:
      void BeginRendering(uint32_t rtv, uint32_t dsv);
      void EndRendering(int reason = 0);
      bool PrepareDraw();

      // Whole-target clears not done yet (sst_vk_deferred_clears): the next pass on the target loads with CLEAR; anything else touching images first runs them as passes
      struct PendingClear
      {
        uint32_t view;
        bool depth;
        TargetView target; // (as the view was at the clear)
        VkImageAspectFlags aspect;
        VkClearValue value;
      };

      PendingClear *FindClear(uint32_t view, bool depth);
      void RunClear(const PendingClear &c);
      void FlushClears(VkImage image = VK_NULL_HANDLE); // (an image: only its clears, with sst_vk_clears_per_image)
      std::vector<PendingClear> pending_clears_;

      // DiscardNext: the next render pass on this colour view starts by overwriting all of it (load DONT_CARE)
      uint32_t discard_rtv_ = kNoView;

      // Dynamic state as last set in this list (redundant sets skipped)
      float blend_[4] = {};
      bool blend_known_ = false;
      VkViewport viewport_ = {};
      bool viewport_known_ = false;
      VkRect2D scissor_ = {};
      bool scissor_known_ = false;
      bool constants_pushed_ = false; // (draw_constants_ is what the list holds)
      uint64_t discarded_loads_ = 0;
      bool big_pass_ = false; // the pass in progress covers at least 1024x512: the 3D scene's size class

      Dev &dev_;
      std::shared_ptr<std::atomic<bool>> alive_; // false once the device is gone (objects released after it are leaked)
      const Fn &fn_;

      struct Slot
      {
        VkCommandPool pool = VK_NULL_HANDLE;
        VkCommandBuffer cb = VK_NULL_HANDLE;
      };

      std::vector<Slot> slots_;
      VkCommandBuffer cb_ = VK_NULL_HANDLE;

      uint32_t want_rtv_ = kNoView, want_dsv_ = kNoView; // SetTargets
      bool rendering_ = false;
      uint32_t cur_rtv_ = kNoView, cur_dsv_ = kNoView; // the render pass instance's
      VkExtent2D area_ = {0, 0};

      bool blit_ = false;
      GpuAddress draw_constants_[3] = {};
      VulkanPipeline *pipeline_ = nullptr;

      struct DepthState
      {
        VkCullModeFlags cull;
        VkFrontFace front;
        VkBool32 test, write;
        VkCompareOp op;
        float bias_constant, bias_clamp, bias_slope;
      };
      DepthState depth_ = {};
      bool depth_known_ = false; // (shared pipelines' dynamic depth state, as last set in this command buffer)
      bool index_known_ = false; // (the index buffer as last bound in this command buffer)
      GpuAddress index_address_ = 0;
      DXGI_FORMAT index_format_ = DXGI_FORMAT_UNKNOWN;
      D3D_PRIMITIVE_TOPOLOGY topology_ = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
      int restart_ = -1; // primitive restart as last set (-1: unknown)
      bool viewport_empty_ = false;

      // Vertex buffers as bound: a pipeline without vertex input leaves the dynamic strides undefined, so they're bound again before the next draw with vertex input
      struct VertexBinding
      {
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceSize offset = 0, size = 0, stride = 0;
      };

      VertexBinding vertex_bindings_[16];
      bool strides_lost_ = false;
      bool dispatched_ = false; // (a compute dispatch in this list: End makes its writes visible to later work)
    };

    VulkanCommandList::VulkanCommandList(Dev &dev) : dev_(dev), alive_(dev.alive), fn_(dev.fn()) {}

    VulkanCommandList::~VulkanCommandList()
    {
      if (!*alive_)
        return;

      for (Slot &s : slots_)
      {
        Dev &dev = dev_;
        VkCommandPool pool = s.pool;
        dev.Retire([&dev, pool]
                   { dev.fn().vkDestroyCommandPool(dev.device(), pool, nullptr); });
      }
    }

    // Render passes of the 3D scene's size class (at least 1024x512) per submit: how often they start, what they load, and what ends them - on a tiler each restart stores and reloads the whole target
    enum PassEnd
    {
      kEndOther,
      kEndListEnd,
      kEndTextureBarrier,
      kEndBufferBarrier,
      kEndClear,
      kEndTargetChange,
      kEndCopy,
      kEndDispatch,
      kEndTimestamps,
      kEndCount
    };
    namespace
    {
      std::atomic<uint64_t> g_big_passes{0}, g_big_color_loads{0}, g_big_depth_loads{0}, g_big_draws{0}, g_passes{0}, g_clear_passes{0}, g_big_clear_passes{0};
      std::atomic<uint64_t> g_big_ends[kEndCount] = {};
    }

    std::string TakePassStats(double submits)
    {
      static const char *const names[kEndCount] = {"other", "end of list", "texture barrier", "buffer barrier", "a clear", "target change", "copy", "compute dispatch", "timestamps"};
      std::string ends;

      for (int i = 0; i < kEndCount; ++i)
      {
        const uint64_t n = g_big_ends[i].exchange(0);

        if (n)
          ends += std::format("{}{} {:.1f}", ends.empty() ? "" : ", ", names[i], double(n) / submits);
      }

      return std::format("render passes per submit: {:.1f} ({:.1f} clear-only, {:.1f} of them big); big passes (1024x512 or more) {:.1f}, color loaded {:.1f}, depth loaded {:.1f}, {:.1f} draws in them; big passes ended by: {}",
                         double(g_passes.exchange(0)) / submits, double(g_clear_passes.exchange(0)) / submits, double(g_big_clear_passes.exchange(0)) / submits,
                         double(g_big_passes.exchange(0)) / submits, double(g_big_color_loads.exchange(0)) / submits, double(g_big_depth_loads.exchange(0)) / submits, double(g_big_draws.exchange(0)) / submits, ends.empty() ? "-" : ends);
    }

    bool VulkanCommandList::Create(uint32_t slots)
    {
      slots_.resize(std::max(slots, 1u));

      for (Slot &s : slots_)
      {
        VkCommandPoolCreateInfo pi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pi.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
        pi.queueFamilyIndex = dev_.vk().GetQueueFamilyGraphicsCompute();

        if (fn_.vkCreateCommandPool(dev_.device(), &pi, nullptr, &s.pool) != VK_SUCCESS)
          return false;

        VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ai.commandPool = s.pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;

        if (fn_.vkAllocateCommandBuffers(dev_.device(), &ai, &s.cb) != VK_SUCCESS)
          return false;
      }

      return true;
    }

    void VulkanCommandList::Begin(uint32_t slot, std::string_view name)
    {
      Slot &s = slots_[slot % slots_.size()];
      fn_.vkResetCommandPool(dev_.device(), s.pool, 0);
      cb_ = s.cb;
      VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
      bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
      fn_.vkBeginCommandBuffer(cb_, &bi);

      if (!name.empty())
        dev_.Name(VK_OBJECT_TYPE_COMMAND_BUFFER, cb_, name);

      rendering_ = false;
      want_rtv_ = want_dsv_ = cur_rtv_ = cur_dsv_ = kNoView;
      pending_clears_.clear();
      discard_rtv_ = kNoView;
      blit_ = false;
      pipeline_ = nullptr;
      depth_known_ = false;
      index_known_ = false;
      std::memset(draw_constants_, 0, sizeof(draw_constants_));
      viewport_empty_ = false;

      for (VertexBinding &b : vertex_bindings_)
        b = {};

      strides_lost_ = false;
      dispatched_ = false;

      if (dev_.has_sets())
        fn_.vkCmdBindDescriptorSets(cb_, VK_PIPELINE_BIND_POINT_GRAPHICS, dev_.layout(), 0, kSets, dev_.sets(), 0, nullptr);

      // Dynamic state every pipeline has: start from D3D12's defaults
      const float zero[4] = {0, 0, 0, 0};
      fn_.vkCmdSetBlendConstants(cb_, zero);
      std::memset(blend_, 0, sizeof(blend_));
      blend_known_ = true;
      constants_pushed_ = false;
      topology_ = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
      fn_.vkCmdSetPrimitiveTopology(cb_, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
      if (!dev_.moltenvk())
        fn_.vkCmdSetPrimitiveRestartEnable(cb_, VK_FALSE);

      restart_ = 0;
      const VkViewport vp = {0, 0, 1, 1, 0, 1};
      fn_.vkCmdSetViewport(cb_, 0, 1, &vp);
      const VkRect2D sc = {{0, 0}, {1, 1}};
      fn_.vkCmdSetScissor(cb_, 0, 1, &sc);
      viewport_ = vp;
      viewport_known_ = true;
      scissor_ = sc;
      scissor_known_ = true;
    }

    void VulkanCommandList::End()
    {
      EndRendering(kEndListEnd);
      FlushClears();

      // Compute output (memexport, vertex decode): read by the frame's draws, copies and dispatches after this list
      if (dispatched_)
      {
        VkMemoryBarrier cb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        cb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        cb.dstAccessMask = VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT;
        fn_.vkCmdPipelineBarrier(cb_, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_VERTEX_INPUT_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &cb, 0, nullptr, 0, nullptr);
      }

      // Readback buffers (timestamps, captures) are read by the CPU once the fence passes
      VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER};
      mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
      mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
      fn_.vkCmdPipelineBarrier(cb_, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
      fn_.vkEndCommandBuffer(cb_);
    }

    void VulkanCommandList::Barrier(Texture &texture, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
    {
      auto &t = static_cast<VulkanTexture &>(texture);
      const Sync a = MapState(before), b = MapState(after);
      EndRendering(kEndTextureBarrier);
      FlushClears(t.image);
      VkImageMemoryBarrier ib = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
      ib.srcAccessMask = a.access;
      ib.dstAccessMask = b.access;
      ib.oldLayout = a.layout;
      ib.newLayout = b.layout;
      ib.srcQueueFamilyIndex = ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      ib.image = t.image;

      ib.subresourceRange = {t.aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
      fn_.vkCmdPipelineBarrier(cb_, a.stage, b.stage, 0, 0, nullptr, 0, nullptr, 1, &ib);
    }

    void VulkanCommandList::Barrier(Buffer &buffer, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
    {
      auto &bf = static_cast<VulkanBuffer &>(buffer);
      const Sync a = MapState(before), b = MapState(after);
      EndRendering(kEndBufferBarrier);
      VkBufferMemoryBarrier bb = {VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
      bb.srcAccessMask = a.access;
      bb.dstAccessMask = b.access;
      bb.srcQueueFamilyIndex = bb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
      bb.buffer = bf.buffer;
      bb.offset = 0;
      bb.size = VK_WHOLE_SIZE;
      fn_.vkCmdPipelineBarrier(cb_, a.stage, b.stage, 0, 0, nullptr, 1, &bb, 0, nullptr);
    }

    void VulkanCommandList::BeginRendering(uint32_t rtv, uint32_t dsv)
    {
      const TargetView &c = dev_.Rtv(rtv);
      const TargetView &d = dev_.Dsv(dsv);
      const bool has_c = rtv != kNoView && c.view, has_d = dsv != kNoView && d.view;

      if (!has_c && !has_d)
        return;

      VkExtent2D extent = {UINT32_MAX, UINT32_MAX};

      if (has_c)
        extent = {std::min(extent.width, c.extent.width), std::min(extent.height, c.extent.height)};

      if (has_d)
        extent = {std::min(extent.width, d.extent.width), std::min(extent.height, d.extent.height)};

      VkRenderingAttachmentInfo color = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
      color.imageView = c.view;
      color.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
      color.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
      color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
      VkRenderingAttachmentInfo depth = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
      depth.imageView = d.view;
      depth.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
      depth.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
      depth.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
      VkRenderingAttachmentInfo stencil = depth;

      // A clear kept for this pass: its load does it (only when the pass covers the whole target)
      const auto same = [](VkExtent2D a, VkExtent2D b)
      { return a.width == b.width && a.height == b.height; };

      // (a clear kept for another view of an image this pass uses - a slice, or the other kind of target: done first)
      {
        const auto other_view = [&](const PendingClear &p)
        { return (has_c && p.target.image == c.image && !(p.view == rtv && !p.depth)) || (has_d && p.target.image == d.image && !(p.view == dsv && p.depth)); };

        if (std::any_of(pending_clears_.begin(), pending_clears_.end(), other_view))
        {
          if (has_c)
            FlushClears(c.image);

          if (has_d)
            FlushClears(d.image);
        }
      }

      if (has_c)
      {
        if (PendingClear *p = FindClear(rtv, false))
        {
          if (same(extent, c.extent) && p->target.view == c.view)
          {
            color.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            color.clearValue = p->value;
            pending_clears_.erase(pending_clears_.begin() + (p - pending_clears_.data()));
          }
          else
          {
            FlushClears();
          }
        }
      }

      // A pass that starts with a copy over the whole target: nothing to load
      if (has_c && rtv == discard_rtv_ && color.loadOp == VK_ATTACHMENT_LOAD_OP_LOAD && same(extent, c.extent))
      {
        color.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        ++discarded_loads_;
      }

      discard_rtv_ = kNoView;

      if (has_d)
      {
        if (PendingClear *p = FindClear(dsv, true))
        {
          if (same(extent, d.extent) && p->target.view == d.view)
          {
            if (p->aspect & VK_IMAGE_ASPECT_DEPTH_BIT)
            {
              depth.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
              depth.clearValue = p->value;
            }

            if (p->aspect & VK_IMAGE_ASPECT_STENCIL_BIT)
            {
              stencil.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
              stencil.clearValue = p->value;
            }

            pending_clears_.erase(pending_clears_.begin() + (p - pending_clears_.data()));
          }
          else
          {
            FlushClears();
          }
        }
      }

      VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO};
      ri.renderArea = {{0, 0}, extent};
      ri.layerCount = 1;
      ri.colorAttachmentCount = has_c ? 1 : 0;
      ri.pColorAttachments = has_c ? &color : nullptr;
      ri.pDepthAttachment = has_d && (d.aspect & VK_IMAGE_ASPECT_DEPTH_BIT) ? &depth : nullptr;
      ri.pStencilAttachment = has_d && (d.aspect & VK_IMAGE_ASPECT_STENCIL_BIT) ? &stencil : nullptr;
      fn_.vkCmdBeginRendering(cb_, &ri);
      rendering_ = true;
      g_passes.fetch_add(1, std::memory_order_relaxed);
      big_pass_ = extent.width >= 1024 && extent.height >= 512;

      if (big_pass_)
      {
        g_big_passes.fetch_add(1, std::memory_order_relaxed);

        if (has_c && color.loadOp == VK_ATTACHMENT_LOAD_OP_LOAD)
          g_big_color_loads.fetch_add(1, std::memory_order_relaxed);

        if (has_d && (d.aspect & VK_IMAGE_ASPECT_DEPTH_BIT) && depth.loadOp == VK_ATTACHMENT_LOAD_OP_LOAD)
          g_big_depth_loads.fetch_add(1, std::memory_order_relaxed);
      }

      cur_rtv_ = has_c ? rtv : kNoView;
      cur_dsv_ = has_d ? dsv : kNoView;
      area_ = extent;
    }

    void VulkanCommandList::EndRendering(int reason)
    {
      if (!rendering_)
        return;

      if (big_pass_)
        g_big_ends[std::clamp(reason, 0, int(kEndCount) - 1)].fetch_add(1, std::memory_order_relaxed);

      big_pass_ = false;

      fn_.vkCmdEndRendering(cb_);
      rendering_ = false;
      cur_rtv_ = cur_dsv_ = kNoView;
    }

    VulkanCommandList::PendingClear *VulkanCommandList::FindClear(uint32_t view, bool depth)
    {
      for (PendingClear &c : pending_clears_)
      {
        if (c.view == view && c.depth == depth)
          return &c;
      }

      return nullptr;
    }

    void VulkanCommandList::RunClear(const PendingClear &c)
    {
      // A pass of its own whose load clears (no read of the old contents) - outside any other pass
      VkRenderingAttachmentInfo a = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
      a.imageView = c.target.view;
      a.imageLayout = c.depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
      a.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
      a.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
      a.clearValue = c.value;
      VkRenderingAttachmentInfo depth = a, stencil = a;

      if (c.depth)
      {
        if (!(c.aspect & VK_IMAGE_ASPECT_DEPTH_BIT))
          depth.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;

        if (!(c.aspect & VK_IMAGE_ASPECT_STENCIL_BIT))
          stencil.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
      }

      VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO};
      ri.renderArea = {{0, 0}, c.target.extent};
      ri.layerCount = 1;
      ri.colorAttachmentCount = c.depth ? 0 : 1;
      ri.pColorAttachments = c.depth ? nullptr : &a;
      ri.pDepthAttachment = c.depth && (c.target.aspect & VK_IMAGE_ASPECT_DEPTH_BIT) ? &depth : nullptr;
      ri.pStencilAttachment = c.depth && (c.target.aspect & VK_IMAGE_ASPECT_STENCIL_BIT) ? &stencil : nullptr;
      fn_.vkCmdBeginRendering(cb_, &ri);
      fn_.vkCmdEndRendering(cb_);
      g_passes.fetch_add(1, std::memory_order_relaxed);
      g_clear_passes.fetch_add(1, std::memory_order_relaxed);

      if (c.target.extent.width >= 1024 && c.target.extent.height >= 512)
        g_big_clear_passes.fetch_add(1, std::memory_order_relaxed);
    }

    void VulkanCommandList::FlushClears(VkImage image)
    {
      if (pending_clears_.empty())
        return;

      if (image && sst::cvars::vk_clears_per_image.Get())
      {
        // Only this image's: the others don't depend on what is recorded before their target is next used
        const auto mine = [image](const PendingClear &c)
        { return c.target.image == image; };

        if (std::none_of(pending_clears_.begin(), pending_clears_.end(), mine))
          return;

        EndRendering(kEndClear);

        for (const PendingClear &c : pending_clears_)
        {
          if (mine(c))
            RunClear(c);
        }

        std::erase_if(pending_clears_, mine);
        return;
      }

      EndRendering(kEndClear);

      for (const PendingClear &c : pending_clears_)
        RunClear(c);

      pending_clears_.clear();
    }

    void VulkanCommandList::SetTargets(uint32_t rtv, uint32_t dsv)
    {
      want_rtv_ = rtv;
      want_dsv_ = dsv;
    }

    bool VulkanCommandList::PrepareDraw()
    {
      if (!pipeline_ || viewport_empty_)
        return false;

      const uint32_t rtv = want_rtv_ != kNoView && dev_.Rtv(want_rtv_).view ? want_rtv_ : kNoView;
      const uint32_t dsv = want_dsv_ != kNoView && dev_.Dsv(want_dsv_).view ? want_dsv_ : kNoView;

      if (rendering_ && (cur_rtv_ != rtv || cur_dsv_ != dsv))
        EndRendering(kEndTargetChange);

      if (!rendering_)
        BeginRendering(rtv, dsv);

      if (!rendering_)
        return false;

      const int restart = pipeline_->strip_cut && IsStrip(topology_) ? 1 : 0;

      if (restart != restart_ && !dev_.moltenvk())
      {
        fn_.vkCmdSetPrimitiveRestartEnable(cb_, restart ? VK_TRUE : VK_FALSE);
        restart_ = restart;
      }

      return true;
    }

    namespace
    {
      // A clear of the whole target (no rectangles, or one covering it)
      bool WholeTarget(const D3D12_RECT *rects, uint32_t count, VkExtent2D extent)
      {
        if (!count)
          return true;

        for (uint32_t i = 0; i < count; ++i)
        {
          if (rects[i].left <= 0 && rects[i].top <= 0 && rects[i].right >= LONG(extent.width) && rects[i].bottom >= LONG(extent.height))
            return true;
        }

        return false;
      }

      // Clear rectangles in the render area (D3D12 clips them to the view)
      uint32_t ClearRects(const D3D12_RECT *rects, uint32_t count, VkExtent2D area, std::vector<VkClearRect> &out)
      {
        out.clear();

        if (!count)
        {
          out.push_back({{{0, 0}, area}, 0, 1});
          return 1;
        }

        for (uint32_t i = 0; i < count; ++i)
        {
          const int32_t l = std::clamp<int32_t>(rects[i].left, 0, int32_t(area.width)), t = std::clamp<int32_t>(rects[i].top, 0, int32_t(area.height));
          const int32_t r = std::clamp<int32_t>(rects[i].right, 0, int32_t(area.width)), b = std::clamp<int32_t>(rects[i].bottom, 0, int32_t(area.height));

          if (r > l && b > t)
            out.push_back({{{l, t}, {uint32_t(r - l), uint32_t(b - t)}}, 0, 1});
        }

        return uint32_t(out.size());
      }
    }

    void VulkanCommandList::DiscardNext(uint32_t rtv, const D3D12_RECT &covered)
    {
      const TargetView &tv = dev_.Rtv(rtv);

      // (not while its pass is open: what was drawn is in tile memory, and the flag would outlive the copy)
      discard_rtv_ = sst::cvars::vk_discard_loads.Get() && tv.view && !(rendering_ && cur_rtv_ == rtv) && WholeTarget(&covered, 1, tv.extent) ? rtv : kNoView;
    }

    void VulkanCommandList::ClearRtv(uint32_t rtv, const float color[4], const D3D12_RECT *rects, uint32_t rect_count)
    {
      if (!dev_.Rtv(rtv).view)
        return;

      const bool inside = rendering_ && cur_rtv_ == rtv;
      const TargetView &tv = dev_.Rtv(rtv);

      if (!inside && sst::cvars::vk_deferred_clears.Get() && WholeTarget(rects, rect_count, tv.extent))
      {
        PendingClear *p = FindClear(rtv, false);

        if (!p)
        {
          pending_clears_.push_back({rtv, false, tv, VK_IMAGE_ASPECT_COLOR_BIT, {}});
          p = &pending_clears_.back();
        }

        p->target = tv;
        std::memcpy(p->value.color.float32, color, sizeof(float) * 4);
        return;
      }

      if (!inside)
      {
        EndRendering(kEndClear);
        FlushClears(tv.image);
        BeginRendering(rtv, kNoView);
      }

      std::vector<VkClearRect> r;

      if (ClearRects(rects, rect_count, area_, r))
      {
        VkClearAttachment ca = {};
        ca.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        ca.colorAttachment = 0;
        std::memcpy(ca.clearValue.color.float32, color, sizeof(float) * 4);
        fn_.vkCmdClearAttachments(cb_, 1, &ca, uint32_t(r.size()), r.data());
      }

      if (!inside)
        EndRendering(kEndClear);
    }

    void VulkanCommandList::ClearDsv(uint32_t dsv, D3D12_CLEAR_FLAGS flags, float depth, uint8_t stencil, const D3D12_RECT *rects, uint32_t rect_count)
    {
      const TargetView &d = dev_.Dsv(dsv);

      if (!d.view)
        return;

      VkImageAspectFlags aspect = 0;

      if (uint32_t(flags) & D3D12_CLEAR_FLAG_DEPTH)
        aspect |= d.aspect & VK_IMAGE_ASPECT_DEPTH_BIT;

      if (uint32_t(flags) & D3D12_CLEAR_FLAG_STENCIL)
        aspect |= d.aspect & VK_IMAGE_ASPECT_STENCIL_BIT;

      if (!aspect)
        return;

      const bool inside = rendering_ && cur_dsv_ == dsv;

      if (!inside && sst::cvars::vk_deferred_clears.Get() && WholeTarget(rects, rect_count, d.extent))
      {
        PendingClear *p = FindClear(dsv, true);

        if (!p)
        {
          pending_clears_.push_back({dsv, true, d, 0, {}});
          p = &pending_clears_.back();
        }

        // (a later clear of one aspect keeps the other's earlier one)
        p->target = d;
        p->aspect |= aspect;

        if (aspect & VK_IMAGE_ASPECT_DEPTH_BIT)
          p->value.depthStencil.depth = depth;

        if (aspect & VK_IMAGE_ASPECT_STENCIL_BIT)
          p->value.depthStencil.stencil = stencil;

        return;
      }

      if (!inside)
      {
        EndRendering(kEndClear);
        FlushClears(d.image);
        BeginRendering(kNoView, dsv);
      }

      std::vector<VkClearRect> r;

      if (ClearRects(rects, rect_count, area_, r))
      {
        VkClearAttachment ca = {};
        ca.aspectMask = aspect;
        ca.clearValue.depthStencil = {depth, stencil};
        fn_.vkCmdClearAttachments(cb_, 1, &ca, uint32_t(r.size()), r.data());
      }

      if (!inside)
        EndRendering(kEndClear);
    }

    void VulkanCommandList::SetViewport(const D3D12_VIEWPORT &v)
    {
      // Vulkan rejects empty viewports; D3D12 draws nothing through one
      viewport_empty_ = !(v.Width > 0) || !(v.Height > 0);

      if (viewport_empty_)
        return;

      const VkViewport vp = {v.TopLeftX, v.TopLeftY, v.Width, v.Height, std::clamp(v.MinDepth, 0.0f, 1.0f), std::clamp(v.MaxDepth, 0.0f, 1.0f)};

      if (viewport_known_ && std::memcmp(&vp, &viewport_, sizeof(vp)) == 0)
        return;

      viewport_ = vp;
      viewport_known_ = true;
      fn_.vkCmdSetViewport(cb_, 0, 1, &vp);
    }

    void VulkanCommandList::SetScissor(const D3D12_RECT &rect)
    {
      const int32_t l = std::max<int32_t>(rect.left, 0), t = std::max<int32_t>(rect.top, 0);
      const VkRect2D sc = {{l, t}, {uint32_t(std::max<int32_t>(rect.right - l, 0)), uint32_t(std::max<int32_t>(rect.bottom - t, 0))}};

      if (scissor_known_ && std::memcmp(&sc, &scissor_, sizeof(sc)) == 0)
        return;

      scissor_ = sc;
      scissor_known_ = true;
      fn_.vkCmdSetScissor(cb_, 0, 1, &sc);
    }

    void VulkanCommandList::SetLayout(Layout layout)
    {
      // One pipeline layout serves both: only the push constants differ
      const bool blit = layout == Layout::kBlit;

      if (blit)
      {
        const uint32_t sampler = dev_.blit_sampler();
        fn_.vkCmdPushConstants(cb_, dev_.layout(), kStages, kPushBlitSampler, 4, &sampler);
      }
      else if (blit_)
      {
        // Back from a blit, which overwrote the draw constants
        fn_.vkCmdPushConstants(cb_, dev_.layout(), kStages, 0, sizeof(draw_constants_), draw_constants_);
        constants_pushed_ = true;
      }

      blit_ = blit;
    }

    void VulkanCommandList::SetPipeline(Pipeline &pipeline)
    {
      auto &p = static_cast<VulkanPipeline &>(pipeline);

      // The same pipeline again: nothing changes, and each bind costs MoltenVK encoding time
      if (pipeline_ == &p && sst::cvars::vk_skip_redundant.Get())
        return;

      fn_.vkCmdBindPipeline(cb_, VK_PIPELINE_BIND_POINT_GRAPHICS, p.pipeline);
      pipeline_ = &p;

      if (!p.dynamic_depth)
      {
        depth_known_ = false; // A pipeline with this state built in: what was set is lost
      }
      else
      {
        // The values persist across binds of pipelines that all have them dynamic: only changes are set
        const Dev::DepthFns &f = dev_.depth_fns();
        DepthState now = {p.cull, p.front, p.depth_test, p.depth_write, p.depth_op, p.bias_constant, p.bias_clamp, p.bias_slope};

        if (!depth_known_ || now.cull != depth_.cull)
          f.cull(cb_, now.cull);

        if (!depth_known_ || now.front != depth_.front)
          f.front(cb_, now.front);

        if (!depth_known_ || now.test != depth_.test)
          f.test(cb_, now.test);

        if (!depth_known_ || now.write != depth_.write)
          f.write(cb_, now.write);

        if (!depth_known_ || now.op != depth_.op)
          f.op(cb_, now.op);

        if (!depth_known_ || now.bias_constant != depth_.bias_constant || now.bias_clamp != depth_.bias_clamp || now.bias_slope != depth_.bias_slope)
          f.bias(cb_, now.bias_constant, now.bias_clamp, now.bias_slope);

        depth_ = now;
        depth_known_ = true;
      }

      if (!p.vertex_input)
      {
        strides_lost_ = true;
      }
      else if (strides_lost_)
      {
        for (uint32_t i = 0; i < 16; ++i)
        {
          const VertexBinding &b = vertex_bindings_[i];

          if (b.buffer)
            fn_.vkCmdBindVertexBuffers2(cb_, i, 1, &b.buffer, &b.offset, &b.size, &b.stride);
        }

        strides_lost_ = false;
      }
    }

    void VulkanCommandList::SetDrawConstants(GpuAddress vs, GpuAddress ps, GpuAddress shared)
    {
      // (unchanged and not overwritten by a blit since: nothing to push)
      if (constants_pushed_ && !blit_ && draw_constants_[0] == vs && draw_constants_[1] == ps && draw_constants_[2] == shared)
        return;

      draw_constants_[0] = vs;
      draw_constants_[1] = ps;
      draw_constants_[2] = shared;
      fn_.vkCmdPushConstants(cb_, dev_.layout(), kStages, 0, sizeof(draw_constants_), draw_constants_);
      constants_pushed_ = !blit_;
    }

    void VulkanCommandList::SetBlitConstants(const int32_t *values, uint32_t count)
    {
      count = std::min(count, 8u);

      if (count)
      {
        fn_.vkCmdPushConstants(cb_, dev_.layout(), kStages, 0, count * 4, values);
        constants_pushed_ = false; // (over the draw constants)
      }
    }

    void VulkanCommandList::SetBlitSource(uint32_t srv)
    {
      fn_.vkCmdPushConstants(cb_, dev_.layout(), kStages, kPushBlitSource, 4, &srv);
    }

    void VulkanCommandList::SetVertexBuffer(uint32_t slot, GpuAddress address, uint32_t size, uint32_t stride)
    {
      VkDeviceSize offset = 0;
      VulkanBuffer *b = dev_.FindBuffer(address, &offset);

      if (!b)
        return;

      const VkDeviceSize bytes = std::min<VkDeviceSize>(size ? size : VK_WHOLE_SIZE, b->size - offset);
      const VkDeviceSize vk_stride = stride;
      const uint32_t binding = Binding(slot);
      fn_.vkCmdBindVertexBuffers2(cb_, binding, 1, &b->buffer, &offset, &bytes, &vk_stride);
      vertex_bindings_[binding] = {b->buffer, offset, bytes, vk_stride};
    }

    void VulkanCommandList::SetIndexBuffer(GpuAddress address, uint32_t /*size*/, DXGI_FORMAT format)
    {
      // (the same index buffer again: nothing to bind)
      if (index_known_ && index_address_ == address && index_format_ == format && sst::cvars::vk_skip_redundant.Get())
        return;

      VkDeviceSize offset = 0;
      VulkanBuffer *b = dev_.FindBuffer(address, &offset);

      if (!b)
        return;

      fn_.vkCmdBindIndexBuffer(cb_, b->buffer, offset, format == DXGI_FORMAT_R32_UINT ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16);
      index_known_ = true;
      index_address_ = address;
      index_format_ = format;
    }

    void VulkanCommandList::SetTopology(D3D_PRIMITIVE_TOPOLOGY topology)
    {
      if (topology == topology_)
        return;

      topology_ = topology;
      fn_.vkCmdSetPrimitiveTopology(cb_, Topology(topology));
    }

    void VulkanCommandList::Draw(uint32_t vertices, uint32_t first_vertex)
    {
      if (vertices && PrepareDraw())
      {
        BeginCount();
        fn_.vkCmdDraw(cb_, vertices, 1, first_vertex, 0);
        EndCount();

        if (big_pass_)
          g_big_draws.fetch_add(1, std::memory_order_relaxed);
      }
    }

    void VulkanCommandList::DrawIndexed(uint32_t indices, uint32_t first_index, int32_t base_vertex)
    {
      if (indices && PrepareDraw())
      {
        BeginCount();
        fn_.vkCmdDrawIndexed(cb_, indices, 1, first_index, base_vertex, 0);
        EndCount();

        if (big_pass_)
          g_big_draws.fetch_add(1, std::memory_order_relaxed);
      }
    }

    void VulkanCommandList::CopyBufferToTexture(Texture &dst, uint32_t subresource, Buffer &src, const D3D12_PLACED_SUBRESOURCE_FOOTPRINT &footprint)
    {
      auto &t = static_cast<VulkanTexture &>(dst);
      auto &b = static_cast<VulkanBuffer &>(src);
      EndRendering(kEndCopy);
      FlushClears(t.image);

      // (subresources are numbered with the mip count asked for, which CreateTexture may have cut)
      const uint32_t asked_mips = std::max<uint32_t>(t.desc.MipLevels, t.mips);
      const uint32_t mip = subresource % asked_mips, layer = subresource / asked_mips;

      if (mip >= t.mips)
        return;

      const FormatInfo fi = dev_.Format(footprint.Footprint.Format);
      const uint32_t texel_bytes = std::max(fi.bytes, 1u);
      VkBufferImageCopy r = {};
      r.bufferOffset = footprint.Offset;
      r.bufferRowLength = footprint.Footprint.RowPitch / texel_bytes * fi.block;
      r.bufferImageHeight = footprint.Footprint.Height;
      r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, mip, t.volume ? 0 : layer, 1};

      // (Block-compressed footprints are rounded up to whole blocks; the copy must stop at the mip's edge)
      r.imageExtent = {std::min(footprint.Footprint.Width, std::max(t.extent.width >> mip, 1u)), std::min(footprint.Footprint.Height, std::max(t.extent.height >> mip, 1u)), t.volume ? std::min(footprint.Footprint.Depth, std::max(t.extent.depth >> mip, 1u)) : 1};
      fn_.vkCmdCopyBufferToImage(cb_, b.buffer, t.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
    }

    void VulkanCommandList::CopyBuffer(Buffer &dst, uint64_t dst_offset, Buffer &src, uint64_t src_offset, uint64_t size)
    {
      if (!size)
        return;

      EndRendering(kEndCopy);
      const VkBufferCopy r = {src_offset, dst_offset, size};
      fn_.vkCmdCopyBuffer(cb_, static_cast<VulkanBuffer &>(src).buffer, static_cast<VulkanBuffer &>(dst).buffer, 1, &r);
    }

    // Push constants: the buffers' device addresses in order (memexport_gpu_kernel.h's MxPush); 64 threads a group
    void VulkanCommandList::Dispatch(void *kernel, const GpuAddress *buffers, uint32_t count, uint32_t threads, bool barrier)
    {
      if (!kernel || !threads || !count || count > 4)
        return;

      EndRendering(kEndDispatch);

      // (the first waits for the list's copies; later ones for earlier dispatches only when they read their output)
      if (!dispatched_ || barrier)
      {
        VkMemoryBarrier mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = dispatched_ ? VK_ACCESS_SHADER_WRITE_BIT : VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        const VkPipelineStageFlags src = dispatched_ ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT : VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
        fn_.vkCmdPipelineBarrier(cb_, src, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
      }

      dispatched_ = true;
      uint64_t push[4] = {};

      for (uint32_t i = 0; i < count; ++i)
        push[i] = buffers[i];

      fn_.vkCmdBindPipeline(cb_, VK_PIPELINE_BIND_POINT_COMPUTE, static_cast<VkPipeline>(kernel));
      fn_.vkCmdPushConstants(cb_, dev_.compute_layout(), VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), push);
      fn_.vkCmdDispatch(cb_, (threads + 63) / 64, 1, 1);
      constants_pushed_ = false; // (another layout's push constants: the draws' are pushed again)
    }

    void VulkanCommandList::CopyBufferAll(Buffer &dst, Buffer &src)
    {
      CopyBuffer(dst, 0, src, 0, std::min(dst.size, src.size));
    }

    void VulkanCommandList::WriteTimestamp(TimestampPool &pool, uint32_t index)
    {
      auto &p = static_cast<VulkanTimestampPool &>(pool);

      if (index < p.count)
        fn_.vkCmdWriteTimestamp(cb_, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, p.pool, index);
    }

    void VulkanCommandList::ResolveTimestamps(TimestampPool &pool, uint32_t first, uint32_t count, Buffer &dst, uint64_t dst_offset)
    {
      auto &p = static_cast<VulkanTimestampPool &>(pool);

      if (!count || first + count > p.count)
        return;

      EndRendering(kEndTimestamps);
      fn_.vkCmdCopyQueryPoolResults(cb_, p.pool, first, count, static_cast<VulkanBuffer &>(dst).buffer, dst_offset, 8, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);

      // Reset for their next use (D3D12 query heaps need no reset); after the copy has read them
      fn_.vkCmdPipelineBarrier(cb_, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 0, nullptr);
      fn_.vkCmdResetQueryPool(cb_, p.pool, first, count);
    }

    void VulkanCommandList::Marker(std::string_view text)
    {
      if (!fn_.vkCmdInsertDebugUtilsLabelEXT)
        return;

      const std::string s(text);
      VkDebugUtilsLabelEXT label = {VK_STRUCTURE_TYPE_DEBUG_UTILS_LABEL_EXT};
      label.pLabelName = s.c_str();
      fn_.vkCmdInsertDebugUtilsLabelEXT(cb_, &label);
    }

    // pipeline cache (a VkPipelineCache in a file next to the D3D12 one)
    class VulkanPipelineCache final : public PipelineCache
    {
    public:
      VulkanPipelineCache(Dev &dev, std::filesystem::path path) : dev_(dev), path_(std::move(path)) {}

      ~VulkanPipelineCache() override
      {
        if (cache_)
          dev_.fn().vkDestroyPipelineCache(dev_.device(), cache_, nullptr);
      }

      // Opening the cache file can hang: a marker file is left while it opens (the next launch starts a new cache), files over kMaxFileBytes start over, and the open runs on its own thread with a kOpenTimeout
      static constexpr size_t kMaxFileBytes = 192ull << 20;
      // (an open that times out gets a new, empty cache for this session, so its pipelines are kept for the next launch)
      static constexpr auto kOpenTimeout = std::chrono::seconds(20);

      bool Open()
      {
        std::error_code ec;
        const auto marker = std::filesystem::path(path_).concat(".opening");

        if (std::filesystem::exists(marker, ec))
        {
          REXLOG_WARN("[sst-native] pipeline cache {}: the last launch never finished opening it; starting a new one", path_.string());
          std::filesystem::remove(path_, ec);
          std::filesystem::remove(marker, ec);
        }

        if (!sst::cvars::pipeline_cache_file.Get())
          std::filesystem::remove(path_, ec);

        std::vector<uint8_t> blob;
        const auto file_size = std::filesystem::file_size(path_, ec);

        if (!ec && file_size > kMaxFileBytes)
        {
          REXLOG_WARN("[sst-native] pipeline cache {} is {} MB (over {} MB); starting a new one", path_.string(), file_size >> 20, kMaxFileBytes >> 20);
          std::filesystem::remove(path_, ec);
        }
        else
        {
          std::ifstream in(path_, std::ios::binary);

          if (in)
            blob.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        }

        // The header names the driver it came from (a cache from another GPU or driver starts over)
        const VkPhysicalDeviceProperties &pp = dev_.physical_properties();

        if (blob.size() >= 16 + VK_UUID_SIZE)
        {
          uint32_t header[4];
          std::memcpy(header, blob.data(), sizeof(header));

          if (header[0] < 16 + VK_UUID_SIZE || header[1] != VK_PIPELINE_CACHE_HEADER_VERSION_ONE || header[2] != pp.vendorID || header[3] != pp.deviceID || std::memcmp(blob.data() + 16, pp.pipelineCacheUUID, VK_UUID_SIZE) != 0)
          {
            REXLOG_INFO("[sst-native] pipeline cache {} is from another GPU or driver; starting a new one", path_.string());
            blob.clear();
          }
        }
        else
        {
          blob.clear();
        }

        if (dev_.moltenvk() && !sst::cvars::mvk_pipeline_cache.Get())
          blob.clear(); // (not used there: see Create)

        REXLOG_INFO("[sst-native] pipeline cache: opening {} ({} KB)", path_.string(), blob.size() >> 10);

        if (!blob.empty())
        {
          std::ofstream(marker, std::ios::binary | std::ios::trunc) << "1";
        }

        // (shared with the opening thread, which may outlive this object if it hangs)
        struct OpenState
        {
          std::mutex m;
          std::condition_variable cv;
          bool done = false, abandoned = false;
          VkPipelineCache cache = VK_NULL_HANDLE;
        };

        auto st = std::make_shared<OpenState>();
        const auto fn = dev_.fn().vkCreatePipelineCache;
        const auto destroy = dev_.fn().vkDestroyPipelineCache;
        const VkDevice device = dev_.device();
        auto data = std::make_shared<std::vector<uint8_t>>(std::move(blob));
        const auto t0 = std::chrono::steady_clock::now();

        std::thread(
            [st, data, fn, destroy, device, t0]
            {
              VkPipelineCacheCreateInfo ci = {VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
              ci.initialDataSize = data->size();
              ci.pInitialData = data->empty() ? nullptr : data->data();
              VkPipelineCache c = VK_NULL_HANDLE;

              if (fn(device, &ci, nullptr, &c) != VK_SUCCESS)
              {
                c = VK_NULL_HANDLE;

                if (!data->empty())
                {
                  ci.initialDataSize = 0;
                  ci.pInitialData = nullptr;

                  if (fn(device, &ci, nullptr, &c) != VK_SUCCESS)
                    c = VK_NULL_HANDLE;
                }
              }

              std::lock_guard lock(st->m);

              if (st->abandoned)
              {
                REXLOG_INFO("[sst-native] pipeline cache: the abandoned open finished after {:.1f} s", std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());

                if (c)
                  destroy(device, c, nullptr);
                return;
              }

              st->cache = c;
              st->done = true;
              st->cv.notify_all();
            })
            .detach();

        {
          std::unique_lock lock(st->m);

          if (!st->cv.wait_for(lock, kOpenTimeout, [&]
                               { return st->done; }))
          {
            st->abandoned = true;
            lock.unlock();
            REXLOG_WARN("[sst-native] pipeline cache {}: still opening after {} s; starting a new one for this session (it replaces the file when saved)", path_.string(), std::chrono::duration_cast<std::chrono::seconds>(kOpenTimeout).count());

            // A new, empty cache (made on its own thread too: if this one hangs as well, the session goes on without one)
            auto fresh = std::make_shared<OpenState>();
            std::thread(
                [fresh, fn, destroy, device]
                {
                  VkPipelineCacheCreateInfo ci = {VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
                  VkPipelineCache c = VK_NULL_HANDLE;

                  if (fn(device, &ci, nullptr, &c) != VK_SUCCESS)
                    c = VK_NULL_HANDLE;

                  std::lock_guard l(fresh->m);

                  if (fresh->abandoned)
                  {
                    if (c)
                      destroy(device, c, nullptr);
                    return;
                  }

                  fresh->cache = c;
                  fresh->done = true;
                  fresh->cv.notify_all();
                })
                .detach();

            std::unique_lock fl(fresh->m);

            if (!fresh->cv.wait_for(fl, std::chrono::seconds(2), [&]
                                    { return fresh->done; }) ||
                !fresh->cache)
            {
              fresh->abandoned = true;
              REXLOG_WARN("[sst-native] pipeline cache: a new one couldn't be made either; going on without it (the file is started over next launch)");
              return false; // (the marker stays: the next launch removes the file)
            }

            cache_ = fresh->cache;
            fl.unlock();
            std::filesystem::remove(marker, ec); // (this session's cache replaces the file when saved, after its first pipeline)
            file_bytes_ = 0;
            return true;
          }

          cache_ = st->cache;
        }

        std::filesystem::remove(marker, ec);
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();

        if (!cache_)
        {
          REXLOG_WARN("[sst-native] pipeline cache unavailable");
          return false;
        }

        file_bytes_ = data->size();
        REXLOG_INFO("[sst-native] pipeline cache: {} ({} KB, opened in {:.0f} ms)", path_.string(), data->size() >> 10, ms);
        return true;
      }

      // A VkPipelineCache has no names: every pipeline is created, the cache makes it fast
      PipelineRef Load(const std::wstring &, const PipelineDesc &) override
      {
        return nullptr;
      }

      PipelineRef Create(const std::wstring &, const PipelineDesc &desc, int32_t *error) override
      {
        // MoltenVK keeps every shader's Metal source (LZFSE-compressed), so later runs skip SPIR-V -> MSL for shaders seen before (sst_mvk_pipeline_cache)
        const bool use = !dev_.moltenvk() || sst::cvars::mvk_pipeline_cache.Get();
        PipelineRef p = dev_.BuildPipeline(desc, use ? cache_ : VK_NULL_HANDLE, error);

        if (p && use)
          dirty_.store(true, std::memory_order_release);

        return p;
      }

      size_t Save() override
      {
        if (!dirty_.exchange(false))
          return 0;

        size_t size = 0;

        if (dev_.fn().vkGetPipelineCacheData(dev_.device(), cache_, &size, nullptr) != VK_SUCCESS || !size)
          return 0;

        // (under memory pressure this can throw std::bad_alloc on the saving thread: the save is skipped and tried later)
        std::vector<uint8_t> data;

        try
        {
          data.resize(size);
        }
        catch (const std::bad_alloc &)
        {
          dirty_ = true;
          REXLOG_WARN("[sst-native] pipeline cache: no memory for saving it now ({} KB); later", size >> 10);
          return 0;
        }

        if (dev_.fn().vkGetPipelineCacheData(dev_.device(), cache_, &size, data.data()) != VK_SUCCESS)
          return 0;

        data.resize(size);

        // Pipelines made from what the file already holds add nothing
        if (size == saved_size_ || (!saved_size_ && size == file_bytes_))
          return 0;

        std::error_code ec;
        std::filesystem::create_directories(path_.parent_path(), ec);
        const auto tmp = std::filesystem::path(path_).concat(".tmp");

        {
          std::ofstream out(tmp, std::ios::binary | std::ios::trunc);

          if (!out)
            return 0;

          out.write(reinterpret_cast<const char *>(data.data()), std::streamsize(data.size()));

          if (!out)
            return 0;
        }

        std::filesystem::rename(tmp, path_, ec);
        saved_size_ = ec ? 0 : data.size();
        return saved_size_;
      }

      bool Dirty() const override
      {
        return dirty_.load(std::memory_order_acquire);
      }

      // Pipelines made with the handle elsewhere
      VkPipelineCache handle() const { return cache_; }
      void Touch() { dirty_.store(true, std::memory_order_release); }

      size_t FileBytes() const override
      {
        return file_bytes_;
      }

    private:
      Dev &dev_;
      std::filesystem::path path_;
      VkPipelineCache cache_ = VK_NULL_HANDLE;
      std::atomic<bool> dirty_{false};
      size_t file_bytes_ = 0;
      size_t saved_size_ = 0;
    };

    // device
    Dev::~Dev()
    {
      alive->store(false);

      if (submit_thread_.joinable())
      {
        Dev *self = this;
        g_submit_flusher.compare_exchange_strong(self, nullptr);

        {
          std::lock_guard lock(submit_mutex_);
          submit_stop_ = true;
        }

        submit_cv_.notify_all();
        submit_thread_.join(); // (hands what's queued to the driver first)
      }

      if (fence_thread_.joinable())
      {
        {
          std::lock_guard lock(fence_mutex_);
          fence_stop_ = true;
        }

        fence_cv_.notify_all();
        completed_cv_.notify_all();
        fence_thread_.join();
      }

      if (!loaded_)
        return; // (Initialize failed before anything was created)

      fn_.vkDeviceWaitIdle(device_);
      kernels_.reset();
      halves_.Close();
      halves_cache_.reset();

      if (compute_layout_)
        fn_.vkDestroyPipelineLayout(device_, compute_layout_, nullptr);

      // Everything retired can go now
      std::vector<std::pair<uint64_t, std::function<void()>>> garbage;

      {
        std::lock_guard lock(garbage_mutex_);
        garbage.swap(garbage_);
      }

      for (auto &g : garbage)
        g.second();

      for (VkSampler s : samplers_)
      {
        if (s)
          fn_.vkDestroySampler(device_, s, nullptr);
      }

      if (layout_)
        fn_.vkDestroyPipelineLayout(device_, layout_, nullptr);

      if (pool_)
        fn_.vkDestroyDescriptorPool(device_, pool_, nullptr);

      for (VkDescriptorSetLayout l : set_layouts_)
      {
        if (l)
          fn_.vkDestroyDescriptorSetLayout(device_, l, nullptr);
      }

      if (setup_.pool)
        fn_.vkDestroyCommandPool(device_, setup_.pool, nullptr);

      for (SetupBuffer &s : setup_done_)
        fn_.vkDestroyCommandPool(device_, s.pool, nullptr);

      for (auto &[v, f] : fences_inflight_)
        fn_.vkDestroyFence(device_, f, nullptr);

      for (VkFence f : fences_spare_)
        fn_.vkDestroyFence(device_, f, nullptr);

      if (timeline_)
        fn_.vkDestroySemaphore(device_, timeline_, nullptr);

      if (allocator_)
      {
        if (big_pool_)
          vmaDestroyPool(allocator_, big_pool_);

        vmaDestroyAllocator(allocator_);
      }
    }

    bool Dev::Load()
    {
      const auto &ifn = vk_.GetVulkanInstance()->GetFunctions();
      PFN_vkGetDeviceProcAddr gdpa = ifn.vkGetDeviceProcAddr;
      bool ok = true;

      // Core names (Vulkan 1.2 / 1.3), else the extension's
      static const std::pair<const char *, const char *> kAlternates[] = {
          {"vkCmdBeginRendering", "vkCmdBeginRenderingKHR"},
          {"vkCmdEndRendering", "vkCmdEndRenderingKHR"},
          {"vkGetSemaphoreCounterValue", "vkGetSemaphoreCounterValueKHR"},
          {"vkWaitSemaphores", "vkWaitSemaphoresKHR"},
          {"vkGetBufferDeviceAddress", "vkGetBufferDeviceAddressKHR"},
      };

      auto get = [&](const char *name) -> PFN_vkVoidFunction
      {
        PFN_vkVoidFunction f = gdpa(device_, name);

        if (!f)
        {
          for (const auto &[core, alt] : kAlternates)
          {
            if (std::strcmp(core, name) == 0)
              f = gdpa(device_, alt);
          }
        }

        if (!f)
        {
          REXLOG_ERROR("[sst-native] Vulkan: {} is not available", name);
          ok = false;
        }

        return f;
      };

#define SST_VK_LOAD(name) fn_.name = reinterpret_cast<PFN_##name>(get(#name));
      SST_VK_FUNCTIONS(SST_VK_LOAD)
#undef SST_VK_LOAD

      {
        auto opt = [&](const char *core, const char *ext)
        {
          PFN_vkVoidFunction f = gdpa(device_, core);
          return f ? f : gdpa(device_, ext);
        };

        depth_fns_.cull = reinterpret_cast<PFN_vkCmdSetCullMode>(opt("vkCmdSetCullMode", "vkCmdSetCullModeEXT"));
        depth_fns_.front = reinterpret_cast<PFN_vkCmdSetFrontFace>(opt("vkCmdSetFrontFace", "vkCmdSetFrontFaceEXT"));
        depth_fns_.test = reinterpret_cast<PFN_vkCmdSetDepthTestEnable>(opt("vkCmdSetDepthTestEnable", "vkCmdSetDepthTestEnableEXT"));
        depth_fns_.write = reinterpret_cast<PFN_vkCmdSetDepthWriteEnable>(opt("vkCmdSetDepthWriteEnable", "vkCmdSetDepthWriteEnableEXT"));
        depth_fns_.op = reinterpret_cast<PFN_vkCmdSetDepthCompareOp>(opt("vkCmdSetDepthCompareOp", "vkCmdSetDepthCompareOpEXT"));
        depth_fns_.bias = reinterpret_cast<PFN_vkCmdSetDepthBias>(gdpa(device_, "vkCmdSetDepthBias"));
      }

      image_format_properties_ = reinterpret_cast<PFN_vkGetPhysicalDeviceImageFormatProperties>(ifn.vkGetInstanceProcAddr(vk_.GetVulkanInstance()->GetInstance(), "vkGetPhysicalDeviceImageFormatProperties"));
      mvk_performance_ = ifn.vkGetInstanceProcAddr(vk_.GetVulkanInstance()->GetInstance(), "vkGetPerformanceStatisticsMVK"); // (null elsewhere)

      if (vk_.GetVulkanInstance()->GetExtensions().ext_EXT_debug_utils)
        fn_.vkCmdInsertDebugUtilsLabelEXT = reinterpret_cast<PFN_vkCmdInsertDebugUtilsLabelEXT>(ifn.vkGetInstanceProcAddr(vk_.GetVulkanInstance()->GetInstance(), "vkCmdInsertDebugUtilsLabelEXT"));

      return ok;
    }

    bool Dev::Initialize()
    {
      device_ = vk_.GetDevice();
      family_ = vk_.GetQueueFamilyGraphicsCompute();
      const auto &p = vk_.GetProperties();
      const auto &ifn = vk_.GetVulkanInstance()->GetFunctions();
      ifn.vkGetPhysicalDeviceProperties(vk_.GetPhysicalDevice(), &physical_properties_);

      // What the translated shaders and this backend rely on
      struct Need
      {
        bool have;
        const char *what;
      };

      const Need needs[] = {
          {VK_API_VERSION_MINOR(p.apiVersion) >= 3 || VK_API_VERSION_MAJOR(p.apiVersion) > 1, "Vulkan 1.3"},
          {p.dynamicRendering, "dynamic rendering"},
          {p.shaderInt64, "64-bit integers in shaders"},
          {p.bufferDeviceAddress, "buffer device addresses"},
          {p.runtimeDescriptorArray && p.descriptorBindingPartiallyBound && p.descriptorBindingVariableDescriptorCount && p.descriptorBindingSampledImageUpdateAfterBind, "bindless descriptor arrays"},
          {p.timelineSemaphore, "timeline semaphores"},
      };

      bool ok = true;

      for (const Need &n : needs)
      {
        if (!n.have)
        {
          REXLOG_ERROR("[sst-native] Vulkan: {} lacks {} (needed by the native renderer: an older graphics driver, or an SDK built without the edits of sdk/)", p.deviceName, n.what);
          ok = false;
        }
      }

      if (!ok || !Load())
        return false;

      loaded_ = true;

      uint32_t families = 0;
      ifn.vkGetPhysicalDeviceQueueFamilyProperties(vk_.GetPhysicalDevice(), &families, nullptr);
      std::vector<VkQueueFamilyProperties> fp(families);
      ifn.vkGetPhysicalDeviceQueueFamilyProperties(vk_.GetPhysicalDevice(), &families, fp.data());

      if (family_ < families)
        timestamp_bits_ = fp[family_].timestampValidBits;

      timestamp_period_ = physical_properties_.limits.timestampPeriod;

      allocator_ = rex::gpu::vulkan::CreateVMAAllocator(&vk_, false);
      moltenvk_ = vk_.GetProperties().driverID == VK_DRIVER_ID_MOLTENVK;
#if defined(__APPLE__)
      moltenvk_ = true; // (Vulkan on Apple is MoltenVK; the driver ID isn't always filled in)
#endif

#if defined(__APPLE__) && TARGET_OS_IPHONE
      {
        // iOS: textures (all but render targets) come out of 64 MB Metal heaps, a few made now, at start-up.
        // Metal stops making separate 16 MB textures after a few courts (fragmented address space, memory still free): heaps made early keep room for them
        VkImageCreateInfo sample = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        sample.imageType = VK_IMAGE_TYPE_2D;
        sample.format = VK_FORMAT_R8G8B8A8_UNORM;
        sample.extent = {2048, 2048, 1};
        sample.mipLevels = 12;
        sample.arrayLayers = 1;
        sample.samples = VK_SAMPLE_COUNT_1_BIT;
        sample.tiling = VK_IMAGE_TILING_OPTIMAL;
        sample.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        VmaAllocationCreateInfo sai = {};
        sai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
        uint32_t type = 0;

        if (vmaFindMemoryTypeIndexForImageInfo(allocator_, &sample, &sai, &type) == VK_SUCCESS)
        {
          VmaPoolCreateInfo pi = {};
          pi.memoryTypeIndex = type;
          pi.blockSize = 64ull << 20;
          pi.minBlockCount = 6; // (a court's textures fit: making more later is what fails in a long session)
          pi.maxBlockCount = 0; // (more as needed)

          if (vmaCreatePool(allocator_, &pi, &big_pool_) != VK_SUCCESS)
            big_pool_ = nullptr;

          REXLOG_INFO("[sst-native] Vulkan: textures from 64 MB heaps ({} made at start-up){}", pi.minBlockCount, big_pool_ ? "" : ": failed");
        }
      }
#endif

      if (!allocator_)
        return false;

      VkSemaphoreTypeCreateInfo ti = {VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
      ti.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
      ti.initialValue = 0;
      VkSemaphoreCreateInfo si = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
      si.pNext = &ti;

      if (fn_.vkCreateSemaphore(device_, &si, nullptr, &timeline_) != VK_SUCCESS)
        return false;

      if (sst::cvars::vk_fence_thread.Get())
      {
        use_fences_ = sst::cvars::vk_submit_fences.Get();
        fence_thread_on_ = true;
        fence_thread_ = std::thread([this]
                                    { FenceThread(); });
        REXLOG_INFO("[sst-native] Vulkan: the GPU's progress is followed on a thread of its own (vk_fence_thread){}", use_fences_ ? ", by a fence per submit (vk_submit_fences)" : "");
      }

      if (sst::cvars::vk_submit_thread.Get())
      {
        submit_thread_on_ = true;
        submit_thread_ = std::thread([this]
                                     { SubmitThread(); });
        g_submit_flusher.store(this);
        REXLOG_INFO("[sst-native] Vulkan: submits are handed to the driver on a thread of its own (vk_submit_thread)");
      }

      // D24S8 isn't a depth target everywhere (AMD): D32S8 stands in
      if (!(Features(VK_FORMAT_D24_UNORM_S8_UINT) & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT))
        d24s8_ = VK_FORMAT_D32_SFLOAT_S8_UINT;

      REXLOG_INFO("[sst-native] Vulkan device: {} (Vulkan {}.{}.{}, driver {:08X}){}", p.deviceName, VK_API_VERSION_MAJOR(p.apiVersion), VK_API_VERSION_MINOR(p.apiVersion), VK_API_VERSION_PATCH(p.apiVersion), p.driverVersion, d24s8_ != VK_FORMAT_D24_UNORM_S8_UINT ? ", D24S8 targets as D32S8" : "");

      if (!CreateCompute())
        REXLOG_INFO("[sst-native] Vulkan: no compute kernels (the GPU lacks subgroup arithmetic in compute shaders): memory-export shaders stay on the CPU");

      return true;
    }

    bool Dev::CreateCompute()
    {
      const auto &ifn = vk_.GetVulkanInstance()->GetFunctions();
      VkPhysicalDeviceSubgroupProperties sp = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES};
      VkPhysicalDeviceProperties2 p2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
      p2.pNext = &sp;
      ifn.vkGetPhysicalDeviceProperties2(vk_.GetPhysicalDevice(), &p2);
      constexpr VkSubgroupFeatureFlags kNeed = VK_SUBGROUP_FEATURE_BASIC_BIT | VK_SUBGROUP_FEATURE_ARITHMETIC_BIT; // (WaveIsFirstLane, WaveActiveSum)

      if (!(sp.supportedStages & VK_SHADER_STAGE_COMPUTE_BIT) || (sp.supportedOperations & kNeed) != kNeed)
        return false;

      const VkPushConstantRange range = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 32};
      VkPipelineLayoutCreateInfo li = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
      li.pushConstantRangeCount = 1;
      li.pPushConstantRanges = &range;

      if (fn_.vkCreatePipelineLayout(device_, &li, nullptr, &compute_layout_) != VK_SUCCESS)
      {
        compute_layout_ = VK_NULL_HANDLE;
        return false;
      }

      // (the pipelines live until the device: destroyed with kernels_ after the device is idle)
      kernels_ = std::make_unique<HlslKernels>(ShaderFormat::kSpirv, "Vulkan", [this](const std::vector<uint8_t> &code, const std::string &entry, std::string &error) -> std::shared_ptr<void>
                                               {
        VkShaderModuleCreateInfo mi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        mi.codeSize = code.size();
        mi.pCode = reinterpret_cast<const uint32_t *>(code.data());
        VkShaderModule module = VK_NULL_HANDLE;

        if (fn_.vkCreateShaderModule(device_, &mi, nullptr, &module) != VK_SUCCESS)
          return error = "vkCreateShaderModule failed", nullptr;

        VkComputePipelineCreateInfo ci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        ci.stage.module = module;
        ci.stage.pName = entry.c_str();
        ci.layout = compute_layout_;
        VkPipeline pipeline = VK_NULL_HANDLE;
        const VkResult r = fn_.vkCreateComputePipelines(device_, VK_NULL_HANDLE, 1, &ci, nullptr, &pipeline);
        fn_.vkDestroyShaderModule(device_, module, nullptr);

        if (r != VK_SUCCESS)
          return error = "vkCreateComputePipelines failed (" + std::to_string(int32_t(r)) + ")", nullptr;

        return std::shared_ptr<void>(pipeline, [this](void *p) { fn_.vkDestroyPipeline(device_, static_cast<VkPipeline>(p), nullptr); }); });
      return true;
    }

    VkFormatFeatureFlags Dev::Features(VkFormat f)
    {
      std::lock_guard lock(formats_mutex_);
      auto [it, fresh] = formats_.try_emplace(uint32_t(f), 0);

      if (fresh)
      {
        VkFormatProperties props = {};
        vk_.GetVulkanInstance()->GetFunctions().vkGetPhysicalDeviceFormatProperties(vk_.GetPhysicalDevice(), f, &props);
        it->second = props.optimalTilingFeatures;
      }

      return it->second;
    }

    FormatInfo Dev::Format(DXGI_FORMAT f) const
    {
      switch (f)
      {
      case DXGI_FORMAT_R32G32B32A32_TYPELESS:

      case DXGI_FORMAT_R32G32B32A32_FLOAT:
        return {VK_FORMAT_R32G32B32A32_SFLOAT, 16};

      case DXGI_FORMAT_R32G32B32A32_UINT:
        return {VK_FORMAT_R32G32B32A32_UINT, 16};

      case DXGI_FORMAT_R32G32B32A32_SINT:
        return {VK_FORMAT_R32G32B32A32_SINT, 16};

      case DXGI_FORMAT_R32G32B32_TYPELESS:

      case DXGI_FORMAT_R32G32B32_FLOAT:
        return {VK_FORMAT_R32G32B32_SFLOAT, 12};

      case DXGI_FORMAT_R32G32B32_UINT:
        return {VK_FORMAT_R32G32B32_UINT, 12};

      case DXGI_FORMAT_R32G32B32_SINT:
        return {VK_FORMAT_R32G32B32_SINT, 12};

      case DXGI_FORMAT_R16G16B16A16_TYPELESS:

      case DXGI_FORMAT_R16G16B16A16_FLOAT:
        return {VK_FORMAT_R16G16B16A16_SFLOAT, 8};

      case DXGI_FORMAT_R16G16B16A16_UNORM:
        return {VK_FORMAT_R16G16B16A16_UNORM, 8};

      case DXGI_FORMAT_R16G16B16A16_UINT:
        return {VK_FORMAT_R16G16B16A16_UINT, 8};

      case DXGI_FORMAT_R16G16B16A16_SNORM:
        return {VK_FORMAT_R16G16B16A16_SNORM, 8};

      case DXGI_FORMAT_R16G16B16A16_SINT:
        return {VK_FORMAT_R16G16B16A16_SINT, 8};

      case DXGI_FORMAT_R32G32_TYPELESS:

      case DXGI_FORMAT_R32G32_FLOAT:
        return {VK_FORMAT_R32G32_SFLOAT, 8};

      case DXGI_FORMAT_R32G32_UINT:
        return {VK_FORMAT_R32G32_UINT, 8};

      case DXGI_FORMAT_R32G32_SINT:
        return {VK_FORMAT_R32G32_SINT, 8};

      case DXGI_FORMAT_R32G8X24_TYPELESS:

      case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:

      case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:

      case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
        return {VK_FORMAT_D32_SFLOAT_S8_UINT, 8};

      case DXGI_FORMAT_R10G10B10A2_TYPELESS:

      case DXGI_FORMAT_R10G10B10A2_UNORM:
        return {VK_FORMAT_A2B10G10R10_UNORM_PACK32, 4};

      case DXGI_FORMAT_R10G10B10A2_UINT:
        return {VK_FORMAT_A2B10G10R10_UINT_PACK32, 4};

      case DXGI_FORMAT_R11G11B10_FLOAT:
        return {VK_FORMAT_B10G11R11_UFLOAT_PACK32, 4};

      case DXGI_FORMAT_R8G8B8A8_TYPELESS:

      case DXGI_FORMAT_R8G8B8A8_UNORM:
        return {VK_FORMAT_R8G8B8A8_UNORM, 4};

      case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        return {VK_FORMAT_R8G8B8A8_SRGB, 4};

      case DXGI_FORMAT_R8G8B8A8_UINT:
        return {VK_FORMAT_R8G8B8A8_UINT, 4};

      case DXGI_FORMAT_R8G8B8A8_SNORM:
        return {VK_FORMAT_R8G8B8A8_SNORM, 4};

      case DXGI_FORMAT_R8G8B8A8_SINT:
        return {VK_FORMAT_R8G8B8A8_SINT, 4};

      case DXGI_FORMAT_R16G16_TYPELESS:

      case DXGI_FORMAT_R16G16_FLOAT:
        return {VK_FORMAT_R16G16_SFLOAT, 4};

      case DXGI_FORMAT_R16G16_UNORM:
        return {VK_FORMAT_R16G16_UNORM, 4};

      case DXGI_FORMAT_R16G16_UINT:
        return {VK_FORMAT_R16G16_UINT, 4};

      case DXGI_FORMAT_R16G16_SNORM:
        return {VK_FORMAT_R16G16_SNORM, 4};

      case DXGI_FORMAT_R16G16_SINT:
        return {VK_FORMAT_R16G16_SINT, 4};

      case DXGI_FORMAT_R32_TYPELESS:

      case DXGI_FORMAT_R32_FLOAT:
        return {VK_FORMAT_R32_SFLOAT, 4};

      case DXGI_FORMAT_D32_FLOAT:
        return {VK_FORMAT_D32_SFLOAT, 4};

      case DXGI_FORMAT_R32_UINT:
        return {VK_FORMAT_R32_UINT, 4};

      case DXGI_FORMAT_R32_SINT:
        return {VK_FORMAT_R32_SINT, 4};

      case DXGI_FORMAT_R24G8_TYPELESS:

      case DXGI_FORMAT_D24_UNORM_S8_UINT:

      case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:

      case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
        return {d24s8_, 4};

      case DXGI_FORMAT_R8G8_TYPELESS:

      case DXGI_FORMAT_R8G8_UNORM:
        return {VK_FORMAT_R8G8_UNORM, 2};

      case DXGI_FORMAT_R8G8_UINT:
        return {VK_FORMAT_R8G8_UINT, 2};

      case DXGI_FORMAT_R8G8_SNORM:
        return {VK_FORMAT_R8G8_SNORM, 2};

      case DXGI_FORMAT_R8G8_SINT:
        return {VK_FORMAT_R8G8_SINT, 2};

      case DXGI_FORMAT_R16_TYPELESS:

      case DXGI_FORMAT_R16_FLOAT:
        return {VK_FORMAT_R16_SFLOAT, 2};

      case DXGI_FORMAT_D16_UNORM:
        return {VK_FORMAT_D16_UNORM, 2};

      case DXGI_FORMAT_R16_UNORM:
        return {VK_FORMAT_R16_UNORM, 2};

      case DXGI_FORMAT_R16_UINT:
        return {VK_FORMAT_R16_UINT, 2};

      case DXGI_FORMAT_R16_SNORM:
        return {VK_FORMAT_R16_SNORM, 2};

      case DXGI_FORMAT_R16_SINT:
        return {VK_FORMAT_R16_SINT, 2};

      case DXGI_FORMAT_R8_TYPELESS:

      case DXGI_FORMAT_R8_UNORM:

      case DXGI_FORMAT_A8_UNORM:
        return {VK_FORMAT_R8_UNORM, 1};

      case DXGI_FORMAT_R8_UINT:
        return {VK_FORMAT_R8_UINT, 1};

      case DXGI_FORMAT_R8_SNORM:
        return {VK_FORMAT_R8_SNORM, 1};

      case DXGI_FORMAT_R8_SINT:
        return {VK_FORMAT_R8_SINT, 1};

      case DXGI_FORMAT_R9G9B9E5_SHAREDEXP:
        return {VK_FORMAT_E5B9G9R9_UFLOAT_PACK32, 4};

      case DXGI_FORMAT_BC1_TYPELESS:

      case DXGI_FORMAT_BC1_UNORM:
        return {VK_FORMAT_BC1_RGBA_UNORM_BLOCK, 8, 4};

      case DXGI_FORMAT_BC1_UNORM_SRGB:
        return {VK_FORMAT_BC1_RGBA_SRGB_BLOCK, 8, 4};

      case DXGI_FORMAT_BC2_TYPELESS:

      case DXGI_FORMAT_BC2_UNORM:
        return {VK_FORMAT_BC2_UNORM_BLOCK, 16, 4};

      case DXGI_FORMAT_BC2_UNORM_SRGB:
        return {VK_FORMAT_BC2_SRGB_BLOCK, 16, 4};

      case DXGI_FORMAT_BC3_TYPELESS:

      case DXGI_FORMAT_BC3_UNORM:
        return {VK_FORMAT_BC3_UNORM_BLOCK, 16, 4};

      case DXGI_FORMAT_BC3_UNORM_SRGB:
        return {VK_FORMAT_BC3_SRGB_BLOCK, 16, 4};

      case DXGI_FORMAT_BC4_TYPELESS:

      case DXGI_FORMAT_BC4_UNORM:
        return {VK_FORMAT_BC4_UNORM_BLOCK, 8, 4};

      case DXGI_FORMAT_BC4_SNORM:
        return {VK_FORMAT_BC4_SNORM_BLOCK, 8, 4};

      case DXGI_FORMAT_BC5_TYPELESS:

      case DXGI_FORMAT_BC5_UNORM:
        return {VK_FORMAT_BC5_UNORM_BLOCK, 16, 4};

      case DXGI_FORMAT_BC5_SNORM:
        return {VK_FORMAT_BC5_SNORM_BLOCK, 16, 4};

      case DXGI_FORMAT_BC6H_TYPELESS:

      case DXGI_FORMAT_BC6H_UF16:
        return {VK_FORMAT_BC6H_UFLOAT_BLOCK, 16, 4};

      case DXGI_FORMAT_BC6H_SF16:
        return {VK_FORMAT_BC6H_SFLOAT_BLOCK, 16, 4};

      case DXGI_FORMAT_BC7_TYPELESS:

      case DXGI_FORMAT_BC7_UNORM:
        return {VK_FORMAT_BC7_UNORM_BLOCK, 16, 4};

      case DXGI_FORMAT_BC7_UNORM_SRGB:
        return {VK_FORMAT_BC7_SRGB_BLOCK, 16, 4};

      case DXGI_FORMAT_B5G6R5_UNORM:
        return {VK_FORMAT_R5G6B5_UNORM_PACK16, 2};

      case DXGI_FORMAT_B5G5R5A1_UNORM:
        return {VK_FORMAT_A1R5G5B5_UNORM_PACK16, 2};

      case DXGI_FORMAT_B8G8R8A8_TYPELESS:

      case DXGI_FORMAT_B8G8R8A8_UNORM:

      case DXGI_FORMAT_B8G8R8X8_TYPELESS:

      case DXGI_FORMAT_B8G8R8X8_UNORM:
        return {VK_FORMAT_B8G8R8A8_UNORM, 4};

      case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:

      case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        return {VK_FORMAT_B8G8R8A8_SRGB, 4};

      case DXGI_FORMAT_B4G4R4A4_UNORM:
        return {VK_FORMAT_A4R4G4B4_UNORM_PACK16, 2};

      default:
        return {};
      }
    }

    void Dev::Retire(std::function<void()> destroy)
    {
      std::lock_guard lock(garbage_mutex_);
      garbage_.emplace_back(submitted_.load(std::memory_order_acquire) + 1, std::move(destroy));
    }

    size_t Dev::Collect()
    {
      const uint64_t done = CompletedFence();
      std::vector<std::function<void()>> ready;

      {
        std::lock_guard lock(garbage_mutex_);
        auto keep = garbage_.begin();

        for (auto it = garbage_.begin(); it != garbage_.end(); ++it)
        {
          if (it->first <= done)
          {
            ready.push_back(std::move(it->second));
          }
          else
          {
            // (never onto itself: libc++ empties a std::function moved onto itself, and calling it throws bad_function_call)
            if (keep != it)
              *keep = std::move(*it);

            ++keep;
          }
        }

        garbage_.erase(keep, garbage_.end());
      }

      for (auto &f : ready)
        f();

      return ready.size();
    }

    void Dev::FreeReleased()
    {
      WaitFence(LastSubmitted());

      bool setup_pending;

      {
        // (not while setup commands wait to be submitted: they may still use something released since)
        auto lock = SetupLock();
        setup_pending = setup_.cb != VK_NULL_HANDLE;
      }

      if (setup_pending)
      {
        Collect();
        return;
      }

      std::vector<std::function<void()>> all;

      {
        std::lock_guard lock(garbage_mutex_);
        all.reserve(garbage_.size());

        for (auto &g : garbage_)
          all.push_back(std::move(g.second));

        garbage_.clear();
      }

      for (auto &f : all)
        f();
    }

    // MoltenVK's performance counters (MVK_CONFIG_PERFORMANCE_TRACKING, iOS): MVKPerformanceStatistics, shader part first (mvk_private_api.h, MoltenVK 1.4.1)
    namespace mvk_perf
    {
      struct Tracker
      {
        uint32_t count;
        double latest, previous, average, minimum, maximum;
      };

      struct Statistics
      {
        Tracker shader[11]; // hash, SPIR-V -> MSL, MSL compile, MSL load, compress, decompress, library from cache, function, specialize, pipeline, GLSL
        Tracker cache[3];
        Tracker queue[9];
        Tracker device[1];
      };

      using Fn = VkResult(VKAPI_PTR *)(VkDevice, Statistics *, size_t *);
    }

    std::string Dev::CompileStats()
    {
      if (!mvk_performance_)
        return {};

      mvk_perf::Statistics st = {};
      size_t size = sizeof(st);
      const VkResult r = reinterpret_cast<mvk_perf::Fn>(mvk_performance_)(device_, &st, &size);

      if ((r != VK_SUCCESS && r != VK_INCOMPLETE) || size < sizeof(st.shader))
        return {};

      static const char *const kNames[11] = {"hash", "SPIR-V->MSL", "MSL compile", "MSL load", "compress", "decompress", "library", "function", "specialize", "pipeline", "GLSL"};
      std::string out;

      for (int i = 0; i < 11; ++i)
      {
        const mvk_perf::Tracker &t = st.shader[i];
        const double count = double(t.count), total = double(t.count) * t.average;
        const double n = count - mvk_last_[i][0], ms = total - mvk_last_[i][1];
        mvk_last_[i][0] = count, mvk_last_[i][1] = total;

        if (n >= 1)
          out += std::format("{}{} {:.0f} x {:.1f} ms (max {:.0f})", out.empty() ? "" : ", ", kNames[i], n, ms / n, t.maximum);
      }

      return out;
    }

    std::string Dev::SubmitStats()
    {
      if (!mvk_performance_)
        return {};

      mvk_perf::Statistics st = {};
      size_t size = sizeof(st);
      const VkResult r = reinterpret_cast<mvk_perf::Fn>(mvk_performance_)(device_, &st, &size);

      if ((r != VK_SUCCESS && r != VK_INCOMPLETE) || size < offsetof(mvk_perf::Statistics, device))
        return {};

      // (MVKQueuePerformance: retrieve MTLCommandBuffer, encode, wait before encoding, submit + encode, GPU execution, drawable, wait before present, present, frame interval)
      static const char *const kNames[9] = {"get Metal command buffer", "encode", "wait to encode", "submit (encode included)", "GPU", "drawable", "wait to present", "present", "frame interval"};
      std::string out;

      for (int i : {3, 1, 0, 2, 4})
      {
        const mvk_perf::Tracker &t = st.queue[i];
        const double count = double(t.count), total = double(t.count) * t.average;
        const double n = count - mvk_queue_last_[i][0], ms = total - mvk_queue_last_[i][1];
        mvk_queue_last_[i][0] = count, mvk_queue_last_[i][1] = total;

        if (n >= 1)
          out += std::format("{}{} {:.0f} x {:.2f} ms", out.empty() ? "" : ", ", kNames[i], n, ms / n);
      }

      return out;
    }

    std::string Dev::MemoryStats()
    {
      std::string out;
      VmaBudget budgets[VK_MAX_MEMORY_HEAPS] = {};
      vmaGetHeapBudgets(allocator_, budgets);
      const VkPhysicalDeviceMemoryProperties *mp = nullptr;
      vmaGetMemoryProperties(allocator_, &mp);

      for (uint32_t i = 0; mp && i < mp->memoryHeapCount; ++i)
      {
        if (!budgets[i].statistics.blockCount && !budgets[i].usage)
          continue;

        out += std::format("{}heap {}: {} MB in use ({} MB in {} allocations), budget {} MB", out.empty() ? "" : "; ", i, budgets[i].usage >> 20, budgets[i].statistics.allocationBytes >> 20,
                           budgets[i].statistics.allocationCount, budgets[i].budget >> 20);
      }

      {
        std::lock_guard lock(shared_pipelines_mutex_);

        if (shared_builds_)
          out += std::format("; Metal pipelines {} made, {} reused for other depth / cull states", shared_builds_, shared_hits_);
      }

#if defined(__APPLE__) && TARGET_OS_IPHONE
      out += std::format("; {} MB left before iOS's memory limit", os_proc_available_memory() >> 20);

      // Where the app's memory is: its whole footprint (what iOS counts) and the C/C++ heap within it
      {
        task_vm_info_data_t vi = {};
        mach_msg_type_number_t n = TASK_VM_INFO_COUNT;
        malloc_statistics_t ms = {};
        malloc_zone_statistics(nullptr, &ms);

        if (task_info(mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&vi), &n) == KERN_SUCCESS)
          out += std::format(" (footprint {} MB, of it malloc {} MB; address space {} MB)", vi.phys_footprint >> 20, ms.size_in_use >> 20, vi.virtual_size >> 20);
      }

      if (const uint32_t n = memory_refusals_.load())
        out += std::format(" ({} textures refused)", n);
#endif

      return out;
    }

    VkCommandBuffer Dev::SetupCommands()
    {
      if (setup_.cb)
        return setup_.cb;

      // A finished setup buffer the GPU is done with, or a new one
      const uint64_t done = CompletedFence();

      for (size_t i = 0; i < setup_done_.size(); ++i)
      {
        if (setup_done_[i].fence <= done)
        {
          setup_ = setup_done_[i];
          setup_done_.erase(setup_done_.begin() + ptrdiff_t(i));
          fn_.vkResetCommandPool(device_, setup_.pool, 0);
          break;
        }
      }

      if (!setup_.pool)
      {
        VkCommandPoolCreateInfo pi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pi.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
        pi.queueFamilyIndex = family_;

        if (fn_.vkCreateCommandPool(device_, &pi, nullptr, &setup_.pool) != VK_SUCCESS)
          return VK_NULL_HANDLE;

        VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ai.commandPool = setup_.pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;

        if (fn_.vkAllocateCommandBuffers(device_, &ai, &setup_.cb) != VK_SUCCESS)
        {
          fn_.vkDestroyCommandPool(device_, setup_.pool, nullptr);
          setup_ = {};
          return VK_NULL_HANDLE;
        }
      }

      VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
      bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
      fn_.vkBeginCommandBuffer(setup_.cb, &bi);
      return setup_.cb;
    }

    void Dev::TrackBuffer(VulkanBuffer *buffer)
    {
      if (!buffer->gpu)
        return;

      std::unique_lock lock(buffers_mutex_);
      buffers_[buffer->gpu] = buffer;
    }

    void Dev::ForgetBuffer(VulkanBuffer *buffer)
    {
      if (!buffer->gpu)
        return;

      std::unique_lock lock(buffers_mutex_);
      auto it = buffers_.find(buffer->gpu);

      if (it != buffers_.end() && it->second == buffer)
        buffers_.erase(it);
    }

    VulkanBuffer *Dev::FindBuffer(GpuAddress address, VkDeviceSize *offset)
    {
      if (!address)
        return nullptr;

      std::shared_lock lock(buffers_mutex_);
      auto it = buffers_.upper_bound(address);

      if (it == buffers_.begin())
        return nullptr;

      --it;

      if (address >= it->first + it->second->size)
        return nullptr;

      *offset = address - it->first;
      return it->second;
    }

    TextureRef Dev::CreateTexture(const D3D12_RESOURCE_DESC &desc, D3D12_RESOURCE_STATES initial, const D3D12_CLEAR_VALUE * /*clear*/)
    {
      const bool rt = (uint32_t(desc.Flags) & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0;
      const bool ds = (uint32_t(desc.Flags) & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0;
      const bool volume = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D;
      VkFormat format = Format(desc.Format).vk;

      // Typeless R32 / R24G8 with a depth-stencil flag are depth formats
      if (ds && desc.Format == DXGI_FORMAT_R32_TYPELESS)
        format = VK_FORMAT_D32_SFLOAT;

      if (ds && desc.Format == DXGI_FORMAT_R16_TYPELESS)
        format = VK_FORMAT_D16_UNORM;

      if (format == VK_FORMAT_UNDEFINED || (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D && !volume))
      {
        REXLOG_WARN("[sst-native] Vulkan: no image for DXGI format {} / dimension {}", uint32_t(desc.Format), uint32_t(desc.Dimension));
        return nullptr;
      }

      const VkFormatFeatureFlags features = Features(format);
      const uint32_t samples = std::max(desc.SampleDesc.Count, 1u);

      if ((rt && !(features & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT)) || (ds && !(features & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)) || !(features & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT))
      {
        REXLOG_WARN("[sst-native] Vulkan: format {} (DXGI {}) can't be {} on this GPU", uint32_t(format), uint32_t(desc.Format), rt ? "a render target" : ds ? "a depth target"
                                                                                                                                                             : "sampled");

        return nullptr;
      }

      const uint32_t width = uint32_t(std::max<UINT64>(desc.Width, 1)), height = std::max(desc.Height, 1u);
      const uint32_t depth_or_layers = std::max<uint32_t>(desc.DepthOrArraySize, 1);
      uint32_t mips = desc.MipLevels;

      {
        // The full chain's length for this size (D3D12's MipLevels = 0), capped at what Vulkan allows (Metal returns no texture past it and MoltenVK crashes)
        uint32_t m = std::max({width, height, volume ? depth_or_layers : 1u});
        uint32_t full = 1;

        while (m > 1)
          m >>= 1, ++full;

        if (!mips)
          mips = full;
        else if (mips > full)
        {
          {
            std::lock_guard lock(tables_mutex_);

            if (WarnOnce(0x1D00000000000000ull ^ (uint64_t(width) << 32) ^ (uint64_t(height) << 8) ^ mips))
              REXLOG_WARN("[sst-native] Vulkan: a {}x{}x{} texture (DXGI {}) asked for {} mips, more than its size has: {} made", width, height, depth_or_layers, uint32_t(desc.Format), mips, full);
          }

          mips = full;
        }
      }

      VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
      ci.imageType = volume ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
      ci.format = format;
      ci.extent = {width, height, volume ? depth_or_layers : 1};
      ci.mipLevels = mips;
      ci.arrayLayers = volume ? 1 : depth_or_layers;
      ci.samples = VkSampleCountFlagBits(samples);
      ci.tiling = VK_IMAGE_TILING_OPTIMAL;
      ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT;

      if (samples == 1)
        ci.usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;

      if (rt)
        ci.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;

      if (ds)
        ci.usage |= VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;

      const bool cube = !volume && samples == 1 && ci.arrayLayers >= 6 && ci.arrayLayers % 6 == 0 && width == height;

      if (cube)
        ci.flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;

      if (volume && rt) // slices are drawn to through 2D views
        ci.flags |= VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT;

      ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
      ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

      VmaAllocationCreateInfo ai = {};
      ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;

      // MoltenVK: every texture its own allocation (a VMA block is a 256 MB Metal heap counted in full); big textures on iOS come from the start-up heaps (big_pool_)
      bool pooled = false;

      if (big_pool_ && !rt && !ds && samples == 1)
      {
        const uint64_t texel_bytes = std::max(Format(desc.Format).bytes / std::max(Format(desc.Format).block * Format(desc.Format).block, 1u), 1u);
        const uint64_t estimate = uint64_t(width) * height * (volume ? depth_or_layers : 1) * ci.arrayLayers * texel_bytes * (mips > 1 ? 4 : 3) / 3;
        pooled = estimate > 0; // (every sampled texture: Metal refuses small separate ones too under pressure)
      }

      if (pooled)
        ai.pool = big_pool_;
      else if (rt || ds || moltenvk_)
        ai.flags |= VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;

      auto t = std::make_shared<VulkanTexture>(*this);

      // Within the driver's limits for this format / usage: MoltenVK crashes later on a texture Metal can't make, so it's refused here
      if (image_format_properties_)
      {
        VkImageFormatProperties ifp = {};
        const VkResult r = image_format_properties_(vk_.GetPhysicalDevice(), ci.format, ci.imageType, ci.tiling, ci.usage, ci.flags, &ifp);

        // (a combination the driver says it doesn't support but may still work - MoltenVK is strict about some flags - is only noted)
        if (r != VK_SUCCESS)
        {
          std::lock_guard lock(tables_mutex_);

          if (WarnOnce(0x1E00000000000000ull ^ (uint64_t(format) << 32) ^ ci.usage ^ (uint64_t(ci.flags) << 16) ^ (uint64_t(ci.imageType) << 28)))
            REXLOG_WARN("[sst-native] Vulkan: the driver reports DXGI {} images with usage {:X} flags {:X} as unsupported ({}); made anyway", uint32_t(desc.Format), uint32_t(ci.usage),
                        uint32_t(ci.flags), int32_t(r));
        }
        else if (ci.extent.width > ifp.maxExtent.width || ci.extent.height > ifp.maxExtent.height || ci.extent.depth > ifp.maxExtent.depth || ci.mipLevels > ifp.maxMipLevels ||
                 ci.arrayLayers > ifp.maxArrayLayers || !(ifp.sampleCounts & ci.samples))
        {
          std::lock_guard lock(tables_mutex_);

          if (WarnOnce(0x1F00000000000000ull ^ (uint64_t(format) << 40) ^ (uint64_t(ci.extent.width) << 24) ^ (uint64_t(ci.extent.height) << 8) ^ ci.arrayLayers ^ (uint64_t(ci.extent.depth) << 52)))
            REXLOG_WARN("[sst-native] Vulkan: a {}x{}x{} texture (DXGI {}, {} mips, {} layers, {} samples) is past this GPU's limits ({}x{}x{}, {} mips, {} layers; result {}): not made",
                        ci.extent.width, ci.extent.height, ci.extent.depth, uint32_t(desc.Format), ci.mipLevels, ci.arrayLayers, uint32_t(ci.samples), ifp.maxExtent.width, ifp.maxExtent.height,
                        ifp.maxExtent.depth, ifp.maxMipLevels, ifp.maxArrayLayers, int32_t(r));

          return nullptr;
        }
      }

      VmaAllocationInfo alloc_info = {};

      // (pool: while a new heap recently failed, only the existing heaps' room is used - no new heap asked for per texture)
      const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();

      if (pooled && now_ms - pool_full_ms_.load(std::memory_order_relaxed) < 2000)
        ai.flags |= VMA_ALLOCATION_CREATE_NEVER_ALLOCATE_BIT;

      VkResult made = vmaCreateImage(allocator_, &ci, &ai, &t->image, &t->allocation, &alloc_info);

      if (made != VK_SUCCESS && pooled)
      {
        // Heaps full and no new one possible: the texture waits (the renderer frees unused ones and asks again on a later draw)
        if (!(ai.flags & VMA_ALLOCATION_CREATE_NEVER_ALLOCATE_BIT))
          REXLOG_WARN("[sst-native] Vulkan: the texture heaps are full and Metal can't make another: freeing textures not used lately");

        pool_full_ms_.store(now_ms, std::memory_order_relaxed);
        sst::native::ReportTextureShortage();
        t->image = VK_NULL_HANDLE;
        return nullptr;
      }

      if (made != VK_SUCCESS)
      {
        t->image = VK_NULL_HANDLE;
        return nullptr;
      }

#if defined(__APPLE__) && TARGET_OS_IPHONE
      // iOS: refused here with room to spare rather than crash in MoltenVK's first use: the caller goes without the texture (a missing effect, not a crash)
      {
        constexpr uint64_t kSpare = 192ull << 20;
        const uint64_t available = os_proc_available_memory();

        // (MTLTextureType: 2D 2, 2D array 3, cube 5, cube array 6, 3D 7; multisampled textures aren't probed)
        const uint32_t mtl_type = volume ? 7 : cube             ? (ci.arrayLayers > 6 ? 6 : 5)
                                           : ci.arrayLayers > 1 ? 3
                                                                : 2;
        // (MoltenVK adds RenderTarget usage for TRANSFER_DST - every image here - when the format can be rendered to)
        const bool renderable = rt || ds || (features & (VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT)) != 0;
        // (a texture in one of the heaps has its place already: nothing to probe)
        const bool metal_ok = pooled || ci.samples != VK_SAMPLE_COUNT_1_BIT || MetalCanMakeTexture(mtl_type, uint32_t(format), width, height, volume ? depth_or_layers : 1, cube ? ci.arrayLayers / 6 : volume ? 1
                                                                                                                                                                                                               : ci.arrayLayers,
                                                                                                   mips, std::max(Format(desc.Format).bytes / std::max(Format(desc.Format).block * Format(desc.Format).block, 1u), 1u), renderable);

        if (!metal_ok)
        {
          const uint32_t n = memory_refusals_.fetch_add(1) + 1;
          sst::native::ReportTextureShortage(); // (the renderer frees textures not used lately)

          // What still works when Metal says no (first time, then every 1000): smaller textures and plain heap blocks (all memory gone, or only big pieces)
          if (n == 1 || n % 1000 == 0)
          {
            std::string probes;

            for (uint32_t side : {2048u, 1024u, 512u, 256u, 64u})
              probes += std::format(" {}:{}", side, MetalCanMakeTexture(2, VK_FORMAT_R8G8B8A8_UNORM, side, side, 1, 1, 1, 4, false) ? "ok" : "no");

            for (size_t mb : {256u, 64u, 16u})
            {
              void *p = std::malloc(mb << 20);
              probes += std::format(" malloc {}MB:{}", mb, p ? "ok" : "no");
              std::free(p);
            }

            task_vm_info_data_t vi = {};
            mach_msg_type_number_t vn = TASK_VM_INFO_COUNT;
            task_info(mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&vi), &vn);
            REXLOG_WARN("[sst-native] Vulkan: Metal refuses textures now; RGBA8 textures that can still be made:{}; footprint {} MB, address space {} MB", probes,
                        vi.phys_footprint >> 20, vi.virtual_size >> 20);
          }

          if (n <= 20 || n % 500 == 0)
            REXLOG_WARN("[sst-native] Vulkan: Metal can't make a {}x{}x{} texture now (DXGI {}, {} KB, {} mips): not made; {} MB left before iOS's memory limit (refused {} so far)", width, height,
                        depth_or_layers, uint32_t(desc.Format), alloc_info.size >> 10, mips, available >> 20, n);

          return nullptr;
        }

        if (available && uint64_t(alloc_info.size) + kSpare > available)
        {
          const uint32_t n = memory_refusals_.fetch_add(1) + 1;

          if (n <= 20 || n % 500 == 0)
            REXLOG_WARN("[sst-native] Vulkan: not making a {}x{}x{} texture (DXGI {}, {} KB): {} MB left before iOS's memory limit (refused {} so far)", width, height, depth_or_layers,
                        uint32_t(desc.Format), alloc_info.size >> 10, available >> 20, n);

          return nullptr; // (the destructor frees the image)
        }

        // Every texture made with under 1000 MB left (the last one logged is the one being made), and every big one
        if (available < (1000ull << 20) || alloc_info.size >= (24u << 20))
          REXLOG_INFO("[sst-native] Vulkan: {}x{}x{} texture (DXGI {}, VkFormat {}, type {}, {} mips, {} layers, usage {:X}, flags {:X}, {} KB); {} MB left before iOS's memory limit", width, height,
                      depth_or_layers, uint32_t(desc.Format), uint32_t(format), mtl_type, mips, ci.arrayLayers, uint32_t(ci.usage), uint32_t(ci.flags), alloc_info.size >> 10, available >> 20);
      }
#endif

      t->desc = desc;
      t->format = format;
      t->aspect = FullAspect(format);
      t->extent = ci.extent;
      t->mips = mips;
      t->layers = ci.arrayLayers;
      t->samples = ci.samples;
      t->volume = volume;
      t->cube_compatible = cube;

      // UNDEFINED -> the initial state, ahead of the next submitted list
      const Sync to = MapState(initial);

      {
        auto lock = SetupLock();

        if (VkCommandBuffer cb = SetupCommands())
        {
          VkImageMemoryBarrier ib = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
          ib.srcAccessMask = 0;
          ib.dstAccessMask = to.access;
          ib.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
          ib.newLayout = to.layout;
          ib.srcQueueFamilyIndex = ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
          ib.image = t->image;
          ib.subresourceRange = {t->aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
          fn_.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, to.stage, 0, 0, nullptr, 0, nullptr, 1, &ib);
        }
      }

      return t;
    }

    BufferRef Dev::CreateBuffer(uint64_t size, HeapType heap, D3D12_RESOURCE_STATES /*initial*/)
    {
      VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
      bi.size = std::max<uint64_t>(size, 4);
      bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
      bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

      VmaAllocationCreateInfo ai = {};

      switch (heap)
      {
      case HeapType::kUpload:
        ai.usage = VMA_MEMORY_USAGE_AUTO;
        ai.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
        ai.requiredFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT; // written by the CPU, read at submit: no flushes
        break;

      case HeapType::kReadback:
        ai.usage = VMA_MEMORY_USAGE_AUTO;
        ai.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
        ai.requiredFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
        ai.preferredFlags = VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
        break;

      case HeapType::kGpuOutput:
        ai.usage = VMA_MEMORY_USAGE_AUTO;
        ai.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
        ai.requiredFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT; // (mapped for good: no flushes or invalidates)
        ai.preferredFlags = VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
        break;

      default:
        ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
        break;
      }

      // (MoltenVK: big buffers their own allocation, as textures above)
      if (moltenvk_ && size >= (1u << 20))
        ai.flags |= VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;

#if defined(__APPLE__) && TARGET_OS_IPHONE
      // iOS: as CreateTexture, refused with room to spare rather than taking the app past its memory limit
      if (size >= (1u << 20))
      {
        constexpr uint64_t kSpare = 192ull << 20;
        const uint64_t available = os_proc_available_memory();

        if (available && size + kSpare > available)
        {
          const uint32_t n = memory_refusals_.fetch_add(1) + 1;

          if (n <= 20 || n % 500 == 0)
            REXLOG_WARN("[sst-native] Vulkan: not making a {} MB buffer: {} MB left before iOS's memory limit (refused {} so far)", size >> 20, available >> 20, n);

          return nullptr;
        }
      }
#endif

      auto b = std::make_shared<VulkanBuffer>(*this);
      VmaAllocationInfo info = {};

      if (vmaCreateBuffer(allocator_, &bi, &ai, &b->buffer, &b->allocation, &info) != VK_SUCCESS)
      {
        b->buffer = VK_NULL_HANDLE;
        return nullptr;
      }

      b->size = size;
      b->heap = heap;
      b->mapped = static_cast<uint8_t *>(info.pMappedData);

      if (heap == HeapType::kUpload)
        b->cpu = b->mapped;

      VkBufferDeviceAddressInfo da = {VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
      da.buffer = b->buffer;
      b->gpu = fn_.vkGetBufferDeviceAddress(device_, &da);
      TrackBuffer(b.get());
      return b;
    }

    void Dev::Footprints(const D3D12_RESOURCE_DESC &desc, uint32_t first, uint32_t count, D3D12_PLACED_SUBRESOURCE_FOOTPRINT *footprints, uint32_t *rows, uint64_t *row_bytes, uint64_t *total)
    {
      // D3D12's GetCopyableFootprints layout: rows padded to 256 bytes, subresources at 512-byte boundaries
      const FormatInfo fi = Format(desc.Format);
      const uint32_t bytes = std::max(fi.bytes, 1u), block = fi.block;
      const bool volume = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D;
      const uint32_t mips = std::max<uint32_t>(desc.MipLevels, 1);
      uint64_t offset = 0, end = 0;

      for (uint32_t i = 0; i < count; ++i)
      {
        const uint32_t mip = (first + i) % mips;
        const uint32_t w = std::max<uint32_t>(uint32_t(desc.Width) >> mip, 1), h = std::max<uint32_t>(desc.Height >> mip, 1);
        const uint32_t d = volume ? std::max<uint32_t>(uint32_t(desc.DepthOrArraySize) >> mip, 1) : 1;
        const uint32_t bw = (w + block - 1) / block, bh = (h + block - 1) / block;
        const uint32_t row = bw * bytes;
        const uint32_t pitch = (row + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1) & ~uint32_t(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1);
        offset = (offset + D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1) & ~uint64_t(D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1);

        if (footprints)
        {
          footprints[i].Offset = offset;
          footprints[i].Footprint = {desc.Format, bw * block, bh * block, d, pitch};
        }

        if (rows)
          rows[i] = bh;

        if (row_bytes)
          row_bytes[i] = row;

        end = offset + uint64_t(pitch) * (uint64_t(bh) * d - 1) + row;
        offset += uint64_t(pitch) * bh * d;
      }

      if (total)
        *total = end;
    }

    uint64_t Dev::TextureBytes(const D3D12_RESOURCE_DESC &desc)
    {
      const bool volume = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D;
      const uint32_t subresources = std::max<uint32_t>(desc.MipLevels, 1) * (volume ? 1 : std::max<uint32_t>(desc.DepthOrArraySize, 1));
      uint64_t total = 0;
      Footprints(desc, 0, subresources, nullptr, nullptr, nullptr, &total);
      return total * std::max(desc.SampleDesc.Count, 1u);
    }

    bool Dev::SupportsSamples(DXGI_FORMAT format, uint32_t samples)
    {
      const VkFormat f = Format(format).vk;

      if (f == VK_FORMAT_UNDEFINED)
        return false;

      const auto &p = vk_.GetProperties();
      const bool depth = IsDepth(f);
      const VkSampleCountFlags counts = depth ? (p.framebufferDepthSampleCounts & (HasStencil(f) ? p.framebufferStencilSampleCounts : ~0u)) : p.framebufferColorSampleCounts;
      const VkFormatFeatureFlags need = depth ? VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT;
      return (Features(f) & need) && (counts & samples) && (p.sampledImageColorSampleCounts & samples);
    }

    bool Dev::CreateTables(TableSizes &sizes)
    {
      VkPhysicalDeviceDescriptorIndexingProperties dip = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_PROPERTIES};
      VkPhysicalDeviceProperties2 pp2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
      pp2.pNext = &dip;
      const bool have_limits = vk_.GetVulkanInstance()->GetFunctions().vkGetPhysicalDeviceProperties2 != nullptr;

      if (have_limits)
        vk_.GetVulkanInstance()->GetFunctions().vkGetPhysicalDeviceProperties2(vk_.GetPhysicalDevice(), &pp2);

      // Tables the GPU can't hold are made smaller (MoltenVK is bound by Metal's argument-buffer and sampler limits); the texture cache works within them
      auto limit = [](uint32_t want, std::initializer_list<uint32_t> caps)
      {
        for (uint32_t c : caps)
          if (c)
            want = std::min(want, c);

        return want;
      };

      const uint32_t want_srv = std::max(sizes.srv, 1u), want_sampler = std::max(sizes.sampler, 1u);
      const auto &lim = physical_properties_.limits;

      // Three image sets (2D, 3D, cube) of srv_count_ each, visible to every stage at once
      srv_count_ = have_limits ? limit(want_srv, {dip.maxPerStageDescriptorUpdateAfterBindSampledImages / 3, dip.maxDescriptorSetUpdateAfterBindSampledImages / 3}) : want_srv;

      //  the blit sampler, plus headroom for samplers retired but not yet destroyed (maxSamplerAllocationCount counts live objects)
      // + the blit sampler; a little headroom for samplers retired but not yet destroyed (maxSamplerAllocationCount counts live objects)
      const uint32_t alloc_cap = lim.maxSamplerAllocationCount > 64 ? lim.maxSamplerAllocationCount - 32 : lim.maxSamplerAllocationCount;
      sampler_count_ = (have_limits ? limit(want_sampler + 1, {dip.maxPerStageDescriptorUpdateAfterBindSamplers, dip.maxDescriptorSetUpdateAfterBindSamplers, alloc_cap}) : want_sampler + 1);
      sampler_count_ = std::max(sampler_count_, 2u);

      if (srv_count_ < want_srv || sampler_count_ < want_sampler + 1)
        REXLOG_WARN("[sst-native] Vulkan: descriptor tables lowered to the GPU's limits: {} textures per set (asked {}), {} samplers (asked {})", srv_count_, want_srv, sampler_count_ - 1, want_sampler);

      sizes.srv = srv_count_;
      sizes.sampler = sampler_count_ - 1;
      blit_sampler_slot_ = sampler_count_ - 1;
      samplers_.assign(sampler_count_, VK_NULL_HANDLE);
      rtvs_.assign(sizes.rtv, TargetView{});
      dsvs_.assign(sizes.dsv, TargetView{});

      const auto &p = vk_.GetProperties();
      VkDescriptorBindingFlags flags = VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT | VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT | VK_DESCRIPTOR_BINDING_VARIABLE_DESCRIPTOR_COUNT_BIT;

      if (p.descriptorBindingUpdateUnusedWhilePending)
        flags |= VK_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT;

      for (uint32_t i = 0; i < kSets; ++i)
      {
        VkDescriptorSetLayoutBinding b = {};
        b.binding = 0;
        b.descriptorType = i < 3 ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLER;
        b.descriptorCount = i < 3 ? srv_count_ : sampler_count_;
        b.stageFlags = kStages;
        VkDescriptorSetLayoutBindingFlagsCreateInfo bf = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO};
        bf.bindingCount = 1;
        bf.pBindingFlags = &flags;
        VkDescriptorSetLayoutCreateInfo li = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        li.pNext = &bf;
        li.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT;
        li.bindingCount = 1;
        li.pBindings = &b;

        if (fn_.vkCreateDescriptorSetLayout(device_, &li, nullptr, &set_layouts_[i]) != VK_SUCCESS)
        {
          REXLOG_ERROR("[sst-native] Vulkan: descriptor set layout {} failed", i);
          return false;
        }
      }

      const VkDescriptorPoolSize sizes_[2] = {{VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 3 * srv_count_}, {VK_DESCRIPTOR_TYPE_SAMPLER, sampler_count_}};
      VkDescriptorPoolCreateInfo pi = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
      pi.flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT;
      pi.maxSets = kSets;
      pi.poolSizeCount = 2;
      pi.pPoolSizes = sizes_;

      if (fn_.vkCreateDescriptorPool(device_, &pi, nullptr, &pool_) != VK_SUCCESS)
      {
        REXLOG_ERROR("[sst-native] Vulkan: descriptor pool ({} textures, {} samplers) failed", 3 * srv_count_, sampler_count_);
        return false;
      }

      const uint32_t counts[kSets] = {srv_count_, srv_count_, srv_count_, sampler_count_};
      VkDescriptorSetVariableDescriptorCountAllocateInfo vc = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_VARIABLE_DESCRIPTOR_COUNT_ALLOCATE_INFO};
      vc.descriptorSetCount = kSets;
      vc.pDescriptorCounts = counts;
      VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
      ai.pNext = &vc;
      ai.descriptorPool = pool_;
      ai.descriptorSetCount = kSets;
      ai.pSetLayouts = set_layouts_;

      if (fn_.vkAllocateDescriptorSets(device_, &ai, sets_) != VK_SUCCESS)
      {
        REXLOG_ERROR("[sst-native] Vulkan: descriptor sets failed");
        sets_[0] = VK_NULL_HANDLE;
        return false;
      }

      // The blits' linear clamp sampler
      D3D12_SAMPLER_DESC linear = {};
      linear.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
      linear.AddressU = linear.AddressV = linear.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
      linear.MaxAnisotropy = 1;
      linear.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
      linear.MaxLOD = D3D12_FLOAT32_MAX;
      WriteSampler(blit_sampler_slot_, linear);
      return true;
    }

    void Dev::WriteSrv(uint32_t slot, Texture &texture, const D3D12_SHADER_RESOURCE_VIEW_DESC &desc)
    {
      auto &t = static_cast<VulkanTexture &>(texture);

      if (slot >= srv_count_ || !t.image)
        return;

      VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
      vi.image = t.image;
      VkFormat format = desc.Format == DXGI_FORMAT_UNKNOWN ? t.format : Format(desc.Format).vk;

      if (format != t.format)
      {
        // Views keep the image's format (images aren't created mutable); typeless depth views read the depth plane
        if (!IsDepth(t.format))
        {
          std::lock_guard lock(tables_mutex_);

          if (WarnOnce((uint64_t(t.format) << 32) | uint32_t(desc.Format)))
            REXLOG_WARN("[sst-native] Vulkan: SRV format DXGI {} on a VkFormat {} image: using the image's format", uint32_t(desc.Format), uint32_t(t.format));
        }

        format = t.format;
      }

      vi.format = format;
      vi.components = Components(desc.Shader4ComponentMapping);
      VkImageAspectFlags aspect = t.aspect;

      if (IsDepth(t.format))
        aspect = desc.Format == DXGI_FORMAT_X32_TYPELESS_G8X24_UINT || desc.Format == DXGI_FORMAT_X24_TYPELESS_G8_UINT ? VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_DEPTH_BIT;

      auto mip_range = [&](UINT most_detailed, UINT levels)
      {
        const uint32_t base = std::min<uint32_t>(most_detailed, t.mips - 1);
        const uint32_t count = levels == UINT(-1) || levels == 0 ? t.mips - base : std::min<uint32_t>(levels, t.mips - base);
        return std::pair<uint32_t, uint32_t>(base, count);
      };

      uint32_t set = 0, base_mip = 0, mip_count = 1, base_layer = 0, layer_count = 1;

      switch (desc.ViewDimension)
      {
      case D3D12_SRV_DIMENSION_TEXTURE2D:
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        std::tie(base_mip, mip_count) = mip_range(desc.Texture2D.MostDetailedMip, desc.Texture2D.MipLevels);
        break;

      case D3D12_SRV_DIMENSION_TEXTURE2DARRAY:
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
        std::tie(base_mip, mip_count) = mip_range(desc.Texture2DArray.MostDetailedMip, desc.Texture2DArray.MipLevels);
        base_layer = std::min(desc.Texture2DArray.FirstArraySlice, t.layers - 1);
        layer_count = std::min(std::max(desc.Texture2DArray.ArraySize, 1u), t.layers - base_layer);
        break;

      case D3D12_SRV_DIMENSION_TEXTURE2DMS:
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        break;

      case D3D12_SRV_DIMENSION_TEXTURE3D:
        vi.viewType = VK_IMAGE_VIEW_TYPE_3D;
        set = 1;
        std::tie(base_mip, mip_count) = mip_range(desc.Texture3D.MostDetailedMip, desc.Texture3D.MipLevels);
        break;

      case D3D12_SRV_DIMENSION_TEXTURECUBE:
        if (!t.cube_compatible)
        {
          std::lock_guard lock(tables_mutex_);

          if (WarnOnce(0xC0BE000000000000ull | (uint64_t(t.extent.width) << 16) | t.layers))
            REXLOG_WARN("[sst-native] Vulkan: cube view of a {}x{}x{} image that can't be a cube", t.extent.width, t.extent.height, t.layers);

          return;
        }

        vi.viewType = VK_IMAGE_VIEW_TYPE_CUBE;
        set = 2;
        std::tie(base_mip, mip_count) = mip_range(desc.TextureCube.MostDetailedMip, desc.TextureCube.MipLevels);
        layer_count = 6;
        break;

      default:
        return;
      }

      if ((vi.viewType == VK_IMAGE_VIEW_TYPE_3D) != t.volume)
        return; // D3D12 doesn't allow it either

      vi.subresourceRange = {aspect, base_mip, mip_count, base_layer, layer_count};
      const VkImageView view = t.AddView(vi);

      if (!view)
        return;

      VkDescriptorImageInfo ii = {VK_NULL_HANDLE, view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
      VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
      w.dstSet = sets_[set];
      w.dstBinding = 0;
      w.dstArrayElement = slot;
      w.descriptorCount = 1;
      w.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
      w.pImageInfo = &ii;
      std::lock_guard lock(tables_mutex_);
      fn_.vkUpdateDescriptorSets(device_, 1, &w, 0, nullptr);
    }

    void Dev::WriteSampler(uint32_t slot, const D3D12_SAMPLER_DESC &desc)
    {
      if (slot >= sampler_count_)
        return;

      const auto &p = vk_.GetProperties();
      const uint32_t f = uint32_t(desc.Filter);
      const bool aniso = (f & 0x40) != 0;
      const uint32_t reduction = (f >> 7) & 3;
      VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
      si.minFilter = ((f >> 4) & 1) || aniso ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
      si.magFilter = ((f >> 2) & 1) || aniso ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
      si.mipmapMode = (f & 1) || aniso ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
      si.addressModeU = AddressMode(desc.AddressU, p.samplerMirrorClampToEdge);
      si.addressModeV = AddressMode(desc.AddressV, p.samplerMirrorClampToEdge);
      si.addressModeW = AddressMode(desc.AddressW, p.samplerMirrorClampToEdge);
      const float max_bias = physical_properties_.limits.maxSamplerLodBias;
      si.mipLodBias = std::clamp(desc.MipLODBias, -max_bias, max_bias);
      si.anisotropyEnable = aniso && p.samplerAnisotropy && desc.MaxAnisotropy > 1 ? VK_TRUE : VK_FALSE;
      si.maxAnisotropy = si.anisotropyEnable ? std::clamp(float(desc.MaxAnisotropy), 1.0f, p.maxSamplerAnisotropy) : 1.0f;
      si.compareEnable = reduction == 1 ? VK_TRUE : VK_FALSE;
      si.compareOp = CompareOp(desc.ComparisonFunc);
      si.minLod = desc.MinLOD;
      si.maxLod = desc.MaxLOD >= 1000.0f ? VK_LOD_CLAMP_NONE : desc.MaxLOD;
      const float *bc = desc.BorderColor;

      // Vulkan has three fixed border colours
      si.borderColor = bc[0] >= 0.5f && bc[1] >= 0.5f && bc[2] >= 0.5f ? VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE : bc[3] >= 0.5f ? VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK
                                                                                                                            : VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;

      VkSampler sampler = VK_NULL_HANDLE;

      if (fn_.vkCreateSampler(device_, &si, nullptr, &sampler) != VK_SUCCESS)
        return;

      VkDescriptorImageInfo ii = {sampler, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED};
      VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
      w.dstSet = sets_[3];
      w.dstBinding = 0;
      w.dstArrayElement = slot;
      w.descriptorCount = 1;
      w.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
      w.pImageInfo = &ii;
      VkSampler old;

      {
        std::lock_guard lock(tables_mutex_);
        fn_.vkUpdateDescriptorSets(device_, 1, &w, 0, nullptr);
        old = samplers_[slot];
        samplers_[slot] = sampler;
      }

      if (old)
      {
        Retire([this, old]
               { fn_.vkDestroySampler(device_, old, nullptr); });
      }
    }

    void Dev::WriteRtv(uint32_t slot, Texture &texture, const D3D12_RENDER_TARGET_VIEW_DESC *desc)
    {
      auto &t = static_cast<VulkanTexture &>(texture);

      if (slot >= rtvs_.size() || !t.image)
        return;

      uint32_t mip = 0, layer = 0;

      if (desc && desc->ViewDimension == D3D12_RTV_DIMENSION_TEXTURE3D)
      {
        mip = desc->Texture3D.MipSlice;
        layer = std::min(desc->Texture3D.FirstWSlice, std::max(t.extent.depth >> mip, 1u) - 1);
      }
      else if (desc && desc->ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2DARRAY)
      {
        mip = desc->Texture2DArray.MipSlice;
        layer = desc->Texture2DArray.FirstArraySlice;
      }
      else if (desc && desc->ViewDimension == D3D12_RTV_DIMENSION_TEXTURE2D)
      {
        mip = desc->Texture2D.MipSlice;
      }

      mip = std::min(mip, t.mips - 1);
      VkImageViewUsageCreateInfo usage = {VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO};
      usage.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT; // (a 2D view of a 3D image may only be an attachment)
      VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
      vi.pNext = &usage;
      vi.image = t.image;
      vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
      vi.format = t.format;
      vi.components = {VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY};
      vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, mip, 1, layer, 1};
      const VkImageView view = t.AddView(vi);
      std::lock_guard lock(tables_mutex_);
      rtvs_[slot] = {view, {std::max(t.extent.width >> mip, 1u), std::max(t.extent.height >> mip, 1u)}, t.format, VK_IMAGE_ASPECT_COLOR_BIT, t.image};
    }

    void Dev::WriteDsv(uint32_t slot, Texture &texture, const D3D12_DEPTH_STENCIL_VIEW_DESC *desc)
    {
      auto &t = static_cast<VulkanTexture &>(texture);

      if (slot >= dsvs_.size() || !t.image || !IsDepth(t.format))
        return;

      const uint32_t mip = desc && desc->ViewDimension == D3D12_DSV_DIMENSION_TEXTURE2D ? std::min(desc->Texture2D.MipSlice, t.mips - 1) : 0;
      VkImageViewUsageCreateInfo usage = {VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO};
      usage.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
      VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
      vi.pNext = &usage;
      vi.image = t.image;
      vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
      vi.format = t.format;
      vi.subresourceRange = {t.aspect, mip, 1, 0, 1};
      const VkImageView view = t.AddView(vi);
      std::lock_guard lock(tables_mutex_);
      dsvs_[slot] = {view, {std::max(t.extent.width >> mip, 1u), std::max(t.extent.height >> mip, 1u)}, t.format, t.aspect, t.image};
    }

    bool Dev::CreateLayouts()
    {
      if (!has_sets())
        return false;

      const VkPushConstantRange range = {kStages, 0, kPushBytes};
      VkPipelineLayoutCreateInfo li = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
      li.setLayoutCount = kSets;
      li.pSetLayouts = set_layouts_;
      li.pushConstantRangeCount = 1;
      li.pPushConstantRanges = &range;
      return fn_.vkCreatePipelineLayout(device_, &li, nullptr, &layout_) == VK_SUCCESS;
    }

    VkShaderModule Dev::Module(const ShaderCode &code)
    {
      VkShaderModuleCreateInfo mi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
      std::vector<uint32_t> aligned;
      mi.codeSize = code.size & ~size_t(3);

      if (reinterpret_cast<uintptr_t>(code.data) & 3)
      {
        aligned.resize(mi.codeSize / 4);
        std::memcpy(aligned.data(), code.data, mi.codeSize);
        mi.pCode = aligned.data();
      }
      else
      {
        mi.pCode = reinterpret_cast<const uint32_t *>(code.data);
      }

      VkShaderModule m = VK_NULL_HANDLE;
      return fn_.vkCreateShaderModule(device_, &mi, nullptr, &m) == VK_SUCCESS ? m : VK_NULL_HANDLE;
    }

    PipelineRef Dev::BuildPipeline(const PipelineDesc &desc, VkPipelineCache cache, int32_t *error, Halves halves)
    {
      auto fail = [&](VkResult r) -> PipelineRef
      {
        if (error)
          *error = int32_t(r);

        return nullptr;
      };

      if (!layout_ || !desc.vs)
        return fail(VK_ERROR_INITIALIZATION_FAILED);

      // MoltenVK: depth, cull, front face and depth bias are dynamic, so pipelines differing only in those share a VkPipeline. The key: everything else
      const bool share = moltenvk_ && depth_fns_.ok();
      const D3D12_RASTERIZER_DESC &r0 = desc.raster;
      const D3D12_DEPTH_STENCIL_DESC &d0 = desc.depth;
      uint64_t share_key = 0;

      auto with_dynamic = [&](VulkanPipeline &pl)
      {
        pl.dynamic_depth = true;
        pl.cull = r0.CullMode == D3D12_CULL_MODE_FRONT ? VK_CULL_MODE_FRONT_BIT : r0.CullMode == D3D12_CULL_MODE_BACK ? VK_CULL_MODE_BACK_BIT
                                                                                                                      : VK_CULL_MODE_NONE;
        pl.front = r0.FrontCounterClockwise ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
        pl.depth_test = d0.DepthEnable ? VK_TRUE : VK_FALSE;
        pl.depth_write = d0.DepthEnable && d0.DepthWriteMask == D3D12_DEPTH_WRITE_MASK_ALL ? VK_TRUE : VK_FALSE;
        pl.depth_op = CompareOp(d0.DepthFunc);
        pl.bias_constant = float(r0.DepthBias);
        pl.bias_clamp = r0.DepthBiasClamp;
        pl.bias_slope = r0.SlopeScaledDepthBias;
      };

      if (share)
      {
        uint64_t h = 0xCBF29CE484222325ull;
        auto mix = [&](const void *data, size_t size)
        {
          const auto *b = static_cast<const uint8_t *>(data);

          for (size_t i = 0; i < size; ++i)
            h = (h ^ b[i]) * 0x100000001B3ull;
        };
        auto mix_v = [&](const auto &v)
        { mix(&v, sizeof(v)); };

        mix_v(desc.vs.data);
        mix_v(desc.vs.size);
        mix_v(desc.vs.spec);
        mix_v(desc.ps.data);
        mix_v(desc.ps.size);
        mix_v(desc.ps.spec);

        for (const InputElement &e : desc.inputs)
        {
          if (e.d3d.SemanticName)
            mix(e.d3d.SemanticName, std::strlen(e.d3d.SemanticName));

          mix_v(e.d3d.SemanticIndex);
          mix_v(e.d3d.Format);
          mix_v(e.d3d.InputSlot);
          mix_v(e.d3d.AlignedByteOffset);
          mix_v(e.d3d.InputSlotClass);
          mix_v(e.location);
        }

        D3D12_RASTERIZER_DESC r = desc.raster;
        r.CullMode = D3D12_CULL_MODE_NONE;
        r.FrontCounterClockwise = FALSE;
        r.DepthBias = 0;
        r.DepthBiasClamp = 0;
        r.SlopeScaledDepthBias = 0;
        mix_v(r.FillMode);
        mix_v(r.DepthClipEnable);
        D3D12_DEPTH_STENCIL_DESC d = desc.depth;
        d.DepthEnable = FALSE;
        d.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
        d.DepthFunc = D3D12_COMPARISON_FUNC(0);
        mix_v(d.StencilEnable);
        mix_v(d.StencilReadMask);
        mix_v(d.StencilWriteMask);
        mix_v(d.FrontFace);
        mix_v(d.BackFace);
        mix_v(desc.blend.AlphaToCoverageEnable);
        mix_v(desc.blend.RenderTarget[0]);
        mix_v(desc.rtv);
        mix_v(desc.dsv);
        mix_v(desc.samples);
        mix_v(desc.topology);
        mix_v(desc.strip_cut);
        share_key = h;
        std::lock_guard lock(shared_pipelines_mutex_);

        if (auto it = shared_pipelines_.find(share_key); it != shared_pipelines_.end())
        {
          if (auto existing = it->second.lock())
          {
            // No compile: the same Metal pipeline, other depth / cull values
            auto pipeline = std::make_shared<VulkanPipeline>(*this);
            pipeline->shared = existing;
            pipeline->pipeline = existing->pipeline;
            pipeline->strip_cut = desc.strip_cut != D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;
            pipeline->vertex_input = !desc.inputs.empty();
            with_dynamic(*pipeline);
            ++shared_hits_;

            if (error)
              *error = 0;

            return pipeline;
          }
        }
      }

      const bool parts = halves != Halves::kNo;

      // What the ready-made shaders have fixed; the game's draws never use the others
      if (parts && (r0.FillMode == D3D12_FILL_MODE_WIREFRAME || !r0.DepthClipEnable || r0.DepthBiasClamp != 0 || d0.StencilEnable || desc.blend.AlphaToCoverageEnable))
        return fail(VK_ERROR_FEATURE_NOT_PRESENT);

      const VkShaderModule vs = parts ? VK_NULL_HANDLE : Module(desc.vs);
      const VkShaderModule ps = desc.ps && !parts ? Module(desc.ps) : VK_NULL_HANDLE;

      struct Modules
      {
        const Fn &fn;
        VkDevice device;
        VkShaderModule a, b;

        ~Modules()
        {
          if (a)
            fn.vkDestroyShaderModule(device, a, nullptr);

          if (b)
            fn.vkDestroyShaderModule(device, b, nullptr);
        }
      } modules{fn_, device_, vs, ps};

      if (!parts && (!vs || (desc.ps && !ps)))
        return fail(VK_ERROR_INVALID_SHADER_NV);

      // Specialization constant 0: the variant (g_SpecConstants)
      const VkSpecializationMapEntry entry = {0, 0, 4};
      const VkSpecializationInfo spec_vs = {1, &entry, 4, &desc.vs.spec};
      const VkSpecializationInfo spec_ps = {1, &entry, 4, &desc.ps.spec};
      VkPipelineShaderStageCreateInfo stages[2] = {{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}, {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}};
      stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
      stages[0].module = vs;
      stages[0].pName = "main";
      stages[0].pSpecializationInfo = &spec_vs;
      stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
      stages[1].module = ps;
      stages[1].pName = "main";
      stages[1].pSpecializationInfo = &spec_ps;

      // Vertex input: D3D12 slots -> bindings (strides are dynamic)
      std::vector<VkVertexInputBindingDescription> bindings;
      std::vector<VkVertexInputAttributeDescription> attributes;
      std::unordered_map<uint32_t, uint32_t> next_offset; // D3D12_APPEND_ALIGNED_ELEMENT

      for (const InputElement &e : desc.inputs)
      {
        const uint32_t binding = Binding(e.d3d.InputSlot);
        const VkVertexInputRate rate = e.d3d.InputSlotClass == D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX;

        if (std::none_of(bindings.begin(), bindings.end(), [&](const auto &b)
                         { return b.binding == binding; }))
          bindings.push_back({binding, 0, rate});

        const FormatInfo fi = Format(e.d3d.Format);
        uint32_t &next = next_offset[binding];
        const uint32_t offset = e.d3d.AlignedByteOffset == D3D12_APPEND_ALIGNED_ELEMENT ? next : e.d3d.AlignedByteOffset;
        next = offset + fi.bytes;
        attributes.push_back({e.location, binding, fi.vk, offset});
      }

      VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
      vi.vertexBindingDescriptionCount = uint32_t(bindings.size());
      vi.pVertexBindingDescriptions = bindings.data();
      vi.vertexAttributeDescriptionCount = uint32_t(attributes.size());
      vi.pVertexAttributeDescriptions = attributes.data();

      VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
      ia.topology = desc.topology == D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT ? VK_PRIMITIVE_TOPOLOGY_POINT_LIST : desc.topology == D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST
                                                                                                                                                                  : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
      ia.primitiveRestartEnable = moltenvk_ ? VK_TRUE : VK_FALSE; // (see moltenvk())

      VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
      vp.viewportCount = 1;
      vp.scissorCount = 1;

      const auto &p = vk_.GetProperties();
      const D3D12_RASTERIZER_DESC &r = desc.raster;
      VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
      rs.depthClampEnable = !r.DepthClipEnable && p.depthClamp ? VK_TRUE : VK_FALSE;
      rs.polygonMode = r.FillMode == D3D12_FILL_MODE_WIREFRAME && p.fillModeNonSolid ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL;
      rs.cullMode = r.CullMode == D3D12_CULL_MODE_FRONT ? VK_CULL_MODE_FRONT_BIT : r.CullMode == D3D12_CULL_MODE_BACK ? VK_CULL_MODE_BACK_BIT
                                                                                                                      : VK_CULL_MODE_NONE;

      // (-fvk-invert-y keeps the screen-space winding D3D12 sees)
      rs.frontFace = r.FrontCounterClockwise ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
      rs.depthBiasEnable = share || r.DepthBias != 0 || r.SlopeScaledDepthBias != 0 ? VK_TRUE : VK_FALSE; // (shared: the values are dynamic, 0 = none)
      rs.depthBiasConstantFactor = float(r.DepthBias);
      rs.depthBiasClamp = r.DepthBiasClamp;
      rs.depthBiasSlopeFactor = r.SlopeScaledDepthBias;
      rs.lineWidth = 1.0f;

      VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
      ms.rasterizationSamples = VkSampleCountFlagBits(std::max(desc.samples, 1u));
      ms.alphaToCoverageEnable = desc.blend.AlphaToCoverageEnable ? VK_TRUE : VK_FALSE;

      const D3D12_DEPTH_STENCIL_DESC &d = desc.depth;
      VkPipelineDepthStencilStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
      ds.depthTestEnable = d.DepthEnable ? VK_TRUE : VK_FALSE;
      ds.depthWriteEnable = d.DepthEnable && d.DepthWriteMask == D3D12_DEPTH_WRITE_MASK_ALL ? VK_TRUE : VK_FALSE;
      ds.depthCompareOp = CompareOp(d.DepthFunc);
      ds.stencilTestEnable = d.StencilEnable ? VK_TRUE : VK_FALSE;

      auto stencil = [&](const D3D12_DEPTH_STENCILOP_DESC &o)
      {
        VkStencilOpState s = {};
        s.failOp = StencilOp(o.StencilFailOp);
        s.passOp = StencilOp(o.StencilPassOp);
        s.depthFailOp = StencilOp(o.StencilDepthFailOp);
        s.compareOp = CompareOp(o.StencilFunc);
        s.compareMask = d.StencilReadMask;
        s.writeMask = d.StencilWriteMask;
        s.reference = 0;
        return s;
      };

      ds.front = stencil(d.FrontFace);
      ds.back = stencil(d.BackFace);

      const bool color = desc.rtv != DXGI_FORMAT_UNKNOWN;
      const D3D12_RENDER_TARGET_BLEND_DESC &b = desc.blend.RenderTarget[0];
      VkPipelineColorBlendAttachmentState att = {};
      att.blendEnable = b.BlendEnable ? VK_TRUE : VK_FALSE;
      att.srcColorBlendFactor = BlendFactor(b.SrcBlend);
      att.dstColorBlendFactor = BlendFactor(b.DestBlend);
      att.colorBlendOp = BlendOp(b.BlendOp);
      att.srcAlphaBlendFactor = BlendFactor(b.SrcBlendAlpha);
      att.dstAlphaBlendFactor = BlendFactor(b.DestBlendAlpha);
      att.alphaBlendOp = BlendOp(b.BlendOpAlpha);
      att.colorWriteMask = b.RenderTargetWriteMask & 0xF;
      VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
      cb.attachmentCount = color ? 1 : 0;
      cb.pAttachments = &att;

      // (vertex strides only with vertex input: Vulkan wants them bound even for a pipeline with no vertex buffers)
      VkDynamicState dynamic[12] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS, VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY};
      uint32_t dynamic_count = 4;

      if (!moltenvk_)
        dynamic[dynamic_count++] = VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE;

      if (share)
      {
        for (VkDynamicState st : {VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_FRONT_FACE, VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE,
                                  VK_DYNAMIC_STATE_DEPTH_COMPARE_OP, VK_DYNAMIC_STATE_DEPTH_BIAS})
          dynamic[dynamic_count++] = st;
      }

      if (!bindings.empty())
        dynamic[dynamic_count++] = VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE;

      VkPipelineDynamicStateCreateInfo dy = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
      dy.dynamicStateCount = dynamic_count;
      dy.pDynamicStates = dynamic;

      const VkFormat color_format = color ? Format(desc.rtv).vk : VK_FORMAT_UNDEFINED;
      const VkFormat depth_format = desc.dsv != DXGI_FORMAT_UNKNOWN ? Format(desc.dsv).vk : VK_FORMAT_UNDEFINED;
      VkPipelineRenderingCreateInfo ri = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
      ri.colorAttachmentCount = color ? 1 : 0;
      ri.pColorAttachmentFormats = &color_format;
      ri.depthAttachmentFormat = IsDepth(depth_format) ? depth_format : VK_FORMAT_UNDEFINED;
      ri.stencilAttachmentFormat = HasStencil(depth_format) ? depth_format : VK_FORMAT_UNDEFINED;

      if (parts)
      {
        PipelineHalves::State s;
        s.bindings = bindings;
        s.attributes = attributes;
        s.topology = ia.topology;
        s.color = color_format;
        s.depth = ri.depthAttachmentFormat;
        s.stencil = ri.stencilAttachmentFormat;
        s.samples = ms.rasterizationSamples;

        if (color)
          s.blend = att;

        const VkPipeline linked = halves_.Link({desc.vs.data, desc.vs.size, desc.vs.spec}, desc.ps ? PipelineHalves::Code{desc.ps.data, desc.ps.size, desc.ps.spec} : PipelineHalves::Code{}, s, halves == Halves::kBuild);

        if (halves == Halves::kBuild && halves_cache_)
          static_cast<VulkanPipelineCache *>(halves_cache_.get())->Touch();

        if (!linked)
          return fail(VK_ERROR_INITIALIZATION_FAILED);

        auto pipeline = std::make_shared<VulkanPipeline>(*this);
        pipeline->pipeline = linked;
        pipeline->strip_cut = desc.strip_cut != D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;
        pipeline->vertex_input = !bindings.empty();
        with_dynamic(*pipeline);

        if (error)
          *error = 0;

        return pipeline;
      }

      VkGraphicsPipelineCreateInfo pi = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
      pi.pNext = &ri;
      pi.stageCount = ps ? 2 : 1;
      pi.pStages = stages;
      pi.pVertexInputState = &vi;
      pi.pInputAssemblyState = &ia;
      pi.pViewportState = &vp;
      pi.pRasterizationState = &rs;
      pi.pMultisampleState = &ms;
      pi.pDepthStencilState = &ds;
      pi.pColorBlendState = &cb;
      pi.pDynamicState = &dy;
      pi.layout = layout_;

      auto pipeline = std::make_shared<VulkanPipeline>(*this);
      const VkResult result = fn_.vkCreateGraphicsPipelines(device_, cache, 1, &pi, nullptr, &pipeline->pipeline);

      if (error)
        *error = int32_t(result);

      if (result != VK_SUCCESS)
      {
        pipeline->pipeline = VK_NULL_HANDLE;
        return nullptr;
      }

      pipeline->strip_cut = desc.strip_cut != D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;
      pipeline->vertex_input = !bindings.empty();

      if (share)
      {
        pipeline->shared = std::make_shared<VulkanPipeline::Shared>(*this, pipeline->pipeline);
        with_dynamic(*pipeline);
        std::lock_guard lock(shared_pipelines_mutex_);
        shared_pipelines_[share_key] = pipeline->shared;
        ++shared_builds_;

        // (now and then: drop the keys of shared pipelines that are gone)
        if (shared_pipelines_.size() > 256 && (shared_builds_ & 63) == 0)
          std::erase_if(shared_pipelines_, [](const auto &e)
                        { return e.second.expired(); });
      }

      return pipeline;
    }

    std::unique_ptr<PipelineCache> Dev::OpenPipelineCache(const std::filesystem::path &path)
    {
      // Next to the D3D12 one: pipelines.bin -> pipelines.vulkan.bin
      std::filesystem::path vk_path = path;
      vk_path.replace_extension(".vulkan.bin");
      auto cache = std::make_unique<VulkanPipelineCache>(*this, vk_path);
      return cache->Open() ? std::move(cache) : nullptr;
    }

    bool Dev::OpenShaderHalves(const std::filesystem::path &path)
    {
      const auto &p = vk_.GetProperties();

      // Without fast linking a driver may compile again when linking
      if (halves_.ok() || moltenvk_ || !layout_ || !p.graphicsPipelineLibrary || !p.graphicsPipelineLibraryFastLinking || !depth_fns_.ok())
        return halves_.ok();

      std::filesystem::path vk_path = path;
      vk_path.replace_extension(".vulkan.bin");
      auto cache = std::make_unique<VulkanPipelineCache>(*this, vk_path);

      if (!cache->Open())
        return false;

      halves_.Open(device_, {fn_.vkCreateGraphicsPipelines, fn_.vkDestroyPipeline, fn_.vkCreateShaderModule, fn_.vkDestroyShaderModule}, layout_);
      halves_.SetCache(cache->handle());
      halves_cache_ = std::move(cache);
      return true;
    }

    bool Dev::PrepareShader(const ShaderCode &code, bool vertex, bool keep)
    {
      if (!halves_.ok() || !code)
        return false;

      const bool ok = halves_.Prepare({code.data, code.size, code.spec}, vertex, keep);
      static_cast<VulkanPipelineCache *>(halves_cache_.get())->Touch();
      return ok;
    }

    TimestampPoolRef Dev::CreateTimestampPool(uint32_t count)
    {
      return timestamp_bits_ ? CreateQueries(VK_QUERY_TYPE_TIMESTAMP, count) : nullptr;
    }

    TimestampPoolRef Dev::CreateSampleCountPool(uint32_t count)
    {
      return CreateQueries(VK_QUERY_TYPE_OCCLUSION, count);
    }

    TimestampPoolRef Dev::CreateQueries(VkQueryType type, uint32_t count)
    {
      if (!count)
        return nullptr;

      VkQueryPoolCreateInfo qi = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
      qi.queryType = type;
      qi.queryCount = count;
      auto pool = std::make_shared<VulkanTimestampPool>(*this);

      if (fn_.vkCreateQueryPool(device_, &qi, nullptr, &pool->pool) != VK_SUCCESS)
      {
        pool->pool = VK_NULL_HANDLE;
        return nullptr;
      }

      pool->count = count;
      auto lock = SetupLock();

      if (VkCommandBuffer cb = SetupCommands())
        fn_.vkCmdResetQueryPool(cb, pool->pool, 0, count);

      return pool;
    }

    std::unique_ptr<CommandList> Dev::CreateCommandList(uint32_t slots)
    {
      auto list = std::make_unique<VulkanCommandList>(*this);
      return list->Create(slots) ? std::move(list) : nullptr;
    }

    uint64_t Dev::Submit(CommandList &list, CommandList *first)
    {
      const uint64_t value = submitted_.load(std::memory_order_relaxed) + 1;
      VkCommandBuffer cbs[3];
      uint32_t n = 0;
      const auto t_setup = std::chrono::steady_clock::now();

      {
        auto lock = SetupLock();
        submit_stats_.setup_lock_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_setup).count();

        if (setup_.cb)
        {
          fn_.vkEndCommandBuffer(setup_.cb);
          cbs[n++] = setup_.cb;
          setup_.fence = value;
          setup_done_.push_back(setup_);
          setup_ = {};
        }
      }

      if (first)
        cbs[n++] = static_cast<VulkanCommandList &>(*first).cb();

      cbs[n++] = static_cast<VulkanCommandList &>(list).cb();
      PendingSubmit p;
      std::copy(cbs, cbs + n, p.cbs);
      p.n = n;
      p.value = value;
      const auto t0 = std::chrono::steady_clock::now();

      {
        std::lock_guard stats(submit_stats_mutex_);
        submit_stats_.setup_ms += std::chrono::duration<double, std::milli>(t0 - t_setup).count();
      }

      if (submit_thread_on_)
      {
        // (the submit thread hands it to the driver; at most 2 waiting, so a GPU-bound frame holds the render thread up here and no further)
        std::unique_lock lock(submit_mutex_);
        submit_room_cv_.wait(lock, [&]
                             { return pending_submits_.size() < 2; });
        const auto t_room = std::chrono::steady_clock::now();
        p.queued = t_room;
        pending_submits_.push_back(p);
        lock.unlock();
        submit_cv_.notify_one();
        std::lock_guard stats(submit_stats_mutex_);
        submit_stats_.room_ms += std::chrono::duration<double, std::milli>(t_room - t0).count();
      }
      else
      {
        p.queued = t0;
        DriverSubmit(p);
      }

      submitted_.store(value, std::memory_order_release);

      if (fence_thread_on_)
      {
        {
          std::lock_guard lock(fence_mutex_);
        }

        fence_cv_.notify_one();
      }

      const auto t4 = std::chrono::steady_clock::now();
      const uint32_t freed = Collect();
      const double collect_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t4).count();

      {
        std::lock_guard stats(submit_stats_mutex_);
        submit_stats_.freed += freed;
        submit_stats_.collect_ms += collect_ms;
        submit_stats_.collect_max_ms = std::max(submit_stats_.collect_max_ms, collect_ms);
      }

      return value;
    }

    // The driver's vkQueueSubmit for one submit (on the submit thread, or the caller's with vk_submit_thread off)
    void Dev::DriverSubmit(const PendingSubmit &p)
    {
      const uint64_t value = p.value;
      VkTimelineSemaphoreSubmitInfo ts = {VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO};
      ts.signalSemaphoreValueCount = 1;
      ts.pSignalSemaphoreValues = &value;
      VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
      si.pNext = &ts;
      si.commandBufferCount = p.n;
      si.pCommandBuffers = p.cbs;
      si.signalSemaphoreCount = 1;
      si.pSignalSemaphores = &timeline_;
      VkFence fence = VK_NULL_HANDLE;

      if (use_fences_)
      {
        // (no timeline signal: see vk_submit_fences)
        si.pNext = nullptr;
        si.signalSemaphoreCount = 0;
        si.pSignalSemaphores = nullptr;

        {
          std::lock_guard lock(fence_mutex_);

          if (!fences_spare_.empty())
          {
            fence = fences_spare_.back();
            fences_spare_.pop_back();
          }
        }

        if (!fence)
        {
          VkFenceCreateInfo fi = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
          fn_.vkCreateFence(device_, &fi, nullptr, &fence);
        }
      }

      VkResult result;
      uint64_t behind_before = 0;
      // Where the submit's time goes (logged every 600 submits): waiting for the queue (the presenter holds it while presenting), the driver's vkQueueSubmit, and how far the GPU is behind
      const auto t0 = std::chrono::steady_clock::now();
      std::chrono::steady_clock::time_point t1, t2;
      {
        const sst::gpu::background::SubmitScope gate; // (iOS: no GPU work in the background - gpu/app_background.h)
        auto queue = vk_.AcquireQueue(family_, 0);
        if (fence_thread_on_)
          behind_before = value - 1 - std::min<uint64_t>(value - 1, completed_.load(std::memory_order_acquire)); // (unfinished submits as this one goes in: with "behind" after it near 0, the call waited for them)
        t1 = std::chrono::steady_clock::now();
        result = fn_.vkQueueSubmit(queue.GetQueue(), 1, &si, fence);
        t2 = std::chrono::steady_clock::now();
      }

      if (use_fences_)
      {
        {
          std::lock_guard lock(fence_mutex_);
          fences_inflight_.emplace_back(value, fence);
        }

        fence_cv_.notify_one();
      }
      const auto t3 = std::chrono::steady_clock::now(); // (after the background gate's exit)

      if (result != VK_SUCCESS)
        REXLOG_ERROR("[sst-native] Vulkan: vkQueueSubmit failed ({})", int32_t(result));

      std::lock_guard stats(submit_stats_mutex_);
      submit_stats_.behind_before += behind_before;
      submit_stats_.queued_ms += std::chrono::duration<double, std::milli>(t0 - p.queued).count();
      submit_stats_.lock_ms += std::chrono::duration<double, std::milli>(t1 - t0).count();
      submit_stats_.call_ms += std::chrono::duration<double, std::milli>(t2 - t1).count();
      submit_stats_.call_max_ms = std::max(submit_stats_.call_max_ms, std::chrono::duration<double, std::milli>(t2 - t1).count());
      if (fence_thread_on_)
        submit_stats_.behind += value - 1 - std::min<uint64_t>(value - 1, completed_.load(std::memory_order_acquire)); // (submits the GPU hasn't finished yet; asking the driver here waited for the GPU on Turnip / KGSL)
      submit_stats_.gate_ms += std::chrono::duration<double, std::milli>(t3 - t2).count();

      if (++submit_stats_.count == 600)
      {
        const double n = double(submit_stats_.count);
        REXLOG_INFO("[sst-native] Vulkan submits: setup list {:.2f} ms avg (waiting for its lock {:.2f}), {}waiting for the queue {:.2f} ms avg, vkQueueSubmit {:.2f} ms avg / {:.2f} max, leaving the background gate {:.2f} ms avg, freeing finished resources {:.2f} ms avg ({:.1f} a submit, {:.2f} ms max), GPU behind by {:.2f} submits avg before the call / {:.2f} after it (fence thread {})",
                    submit_stats_.setup_ms / n, submit_stats_.setup_lock_ms / n,
                    submit_thread_on_ ? std::format("on the submit thread: queued {:.2f} ms avg (render thread waited for room {:.2f}), ", submit_stats_.queued_ms / n, submit_stats_.room_ms / n) : std::string(),
                    submit_stats_.lock_ms / n, submit_stats_.call_ms / n, submit_stats_.call_max_ms, submit_stats_.gate_ms / n, submit_stats_.collect_ms / n, double(submit_stats_.freed) / n, submit_stats_.collect_max_ms, double(submit_stats_.behind_before) / n, double(submit_stats_.behind) / n,
                    !fence_thread_on_ ? "off" : sst::cvars::vk_fence_poll_us.Get() > 0 ? std::format("polling every {} us", sst::cvars::vk_fence_poll_us.Get())
                                                                                       : std::string("waiting in the driver"));
        REXLOG_INFO("[sst-native] Vulkan {}", TakePassStats(n));
        submit_stats_ = {};
      }
    }

    void Dev::SubmitThread()
    {
#if defined(__ANDROID__)
      sst::android::HelperThread("Vulkan submit");
#endif

      for (;;)
      {
        PendingSubmit p;

        {
          std::unique_lock lock(submit_mutex_);
          submit_cv_.wait(lock, [&]
                          { return submit_stop_ || !pending_submits_.empty(); });

          if (pending_submits_.empty())
            return; // stopping, all handed over

          p = pending_submits_.front();
          pending_submits_.pop_front();
          submit_busy_ = true;
        }

        submit_room_cv_.notify_all();
        DriverSubmit(p);

        {
          std::lock_guard lock(submit_mutex_);
          submit_busy_ = false;
        }

        submit_room_cv_.notify_all();
      }
    }

    void Dev::FlushSubmits()
    {
      if (!submit_thread_on_)
        return;

      std::unique_lock lock(submit_mutex_);
      submit_room_cv_.wait(lock, [&]
                           { return pending_submits_.empty() && !submit_busy_; });
    }

    void Dev::NoteCompleted(uint64_t value)
    {
      uint64_t seen = completed_.load(std::memory_order_relaxed);

      while (seen < value && !completed_.compare_exchange_weak(seen, value, std::memory_order_acq_rel))
      {
      }
    }

    // Waits for each submit in turn (vkWaitSemaphores may be called from any thread) and publishes it in completed_
    void Dev::FenceThread()
    {
#if defined(__ANDROID__)
      sst::android::HelperThread("GPU progress");
#endif
      bool failed_logged = false;

      while (use_fences_)
      {
        uint64_t value;
        VkFence fence;

        {
          std::unique_lock lock(fence_mutex_);
          fence_cv_.wait(lock, [&]
                         { return fence_stop_ || !fences_inflight_.empty(); });

          if (fence_stop_)
            return;

          value = fences_inflight_.front().first;
          fence = fences_inflight_.front().second;
        }

        const VkResult r = fn_.vkWaitForFences(device_, 1, &fence, VK_TRUE, 100'000'000ull);

        if (r == VK_SUCCESS)
        {
          fn_.vkResetFences(device_, 1, &fence);

          {
            std::lock_guard lock(fence_mutex_);
            fences_inflight_.pop_front();
            fences_spare_.push_back(fence);
            NoteCompleted(value);
          }

          completed_cv_.notify_all();
        }
        else if (r != VK_TIMEOUT)
        {
          if (!failed_logged)
            REXLOG_ERROR("[sst-native] Vulkan: waiting on a submit's fence failed ({}); counted as done so nothing waits for it forever", int32_t(r));

          failed_logged = true;

          {
            std::lock_guard lock(fence_mutex_);
            fences_inflight_.pop_front();
            NoteCompleted(value);
          }

          fn_.vkDestroyFence(device_, fence, nullptr);
          completed_cv_.notify_all();
        }
      }

      for (;;)
      {
        uint64_t target;

        {
          std::unique_lock lock(fence_mutex_);
          fence_cv_.wait(lock, [&]
                         { return fence_stop_ || submitted_.load(std::memory_order_acquire) > completed_.load(std::memory_order_acquire); });

          if (fence_stop_)
            return;

          target = completed_.load(std::memory_order_acquire) + 1;
        }

        VkSemaphoreWaitInfo wi = {VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
        wi.semaphoreCount = 1;
        wi.pSemaphores = &timeline_;
        wi.pValues = &target;
        // Polling: a wait held in the driver / kernel can hold up the next submit until the GPU is done (Turnip on KGSL)
        const int32_t poll_us = sst::cvars::vk_fence_poll_us.Get();
        const VkResult r = fn_.vkWaitSemaphores(device_, &wi, poll_us > 0 ? 0ull : 100'000'000ull); // (100 ms, so stopping is never held up long)

        if (r == VK_SUCCESS)
          NoteCompleted(target);
        else if (r == VK_TIMEOUT && poll_us > 0)
          std::this_thread::sleep_for(std::chrono::microseconds(poll_us));
        else if (r != VK_TIMEOUT)
        {
          if (!failed_logged)
            REXLOG_ERROR("[sst-native] Vulkan: waiting on the timeline semaphore failed ({}); the GPU's progress is asked for directly from now on", int32_t(r));

          failed_logged = true;
          fence_thread_on_ = false; // (CompletedFence / WaitFence go back to asking the driver)
          return;
        }
      }
    }

    uint64_t Dev::CompletedFence()
    {
      if (fence_thread_on_)
        return completed_.load(std::memory_order_acquire);

      uint64_t value = 0;
      fn_.vkGetSemaphoreCounterValue(device_, timeline_, &value);
      return value;
    }

    void Dev::WaitFence(uint64_t value)
    {
      if (!value || CompletedFence() >= value)
        return;

      if (fence_thread_on_ && use_fences_)
      {
        std::unique_lock lock(fence_mutex_);
        completed_cv_.wait(lock, [&]
                           { return completed_.load(std::memory_order_acquire) >= value || fence_stop_; });
        return;
      }

      if (fence_thread_on_)
      {
        VkSemaphoreWaitInfo wi = {VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
        wi.semaphoreCount = 1;
        wi.pSemaphores = &timeline_;
        wi.pValues = &value;

        if (fn_.vkWaitSemaphores(device_, &wi, UINT64_MAX) == VK_SUCCESS)
          NoteCompleted(value);

        return;
      }

      VkSemaphoreWaitInfo wi = {VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
      wi.semaphoreCount = 1;
      wi.pSemaphores = &timeline_;
      wi.pValues = &value;
      fn_.vkWaitSemaphores(device_, &wi, UINT64_MAX);
    }
  }

  void FlushSubmits()
  {
    if (Dev *dev = g_submit_flusher.load())
      dev->FlushSubmits();
  }

  std::unique_ptr<Device> CreateDevice(const VulkanProvider &provider)
  {
    if (!provider.GetVulkanDevice())
      return nullptr;

    auto device = std::make_unique<Dev>(provider);
    return device->Initialize() ? std::move(device) : nullptr;
  }

  uint64_t NativeImage(Texture &texture)
  {
    auto *t = dynamic_cast<VulkanTexture *>(&texture);
    return t ? uint64_t(reinterpret_cast<uintptr_t>(t->image)) : 0;
  }
}
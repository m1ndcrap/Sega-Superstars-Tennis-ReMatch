// Precompile Vulkan shader stages using VK_EXT_graphics_pipeline_library.
//
// Link precompiled stages with draw state on first use to avoid compilation stalls.
// Dynamic rasterizer and depth state allow shader stages to be reused.

#pragma once

#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <map>
#include <mutex>
#include <unordered_map>
#include <vector>

// Include Vulkan headers with platform definitions first.

namespace sst::gfx::vulkan
{
  class PipelineHalves
  {
  public:
    struct Fns
    {
      PFN_vkCreateGraphicsPipelines create = nullptr;
      PFN_vkDestroyPipeline destroy = nullptr;
      PFN_vkCreateShaderModule create_module = nullptr;
      PFN_vkDestroyShaderModule destroy_module = nullptr;
    };

    // SPIR-V and specialization constant 0. Keep the data address stable.
    struct Code
    {
      const void *data = nullptr;
      size_t size = 0;
      uint32_t spec = 0;
      bool operator==(const Code &) const = default;
    };

    // Draw-specific pipeline state.
    struct State
    {
      std::vector<VkVertexInputBindingDescription> bindings;
      std::vector<VkVertexInputAttributeDescription> attributes;
      VkPrimitiveTopology topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
      VkPipelineColorBlendAttachmentState blend = {};
      VkFormat color = VK_FORMAT_UNDEFINED, depth = VK_FORMAT_UNDEFINED, stencil = VK_FORMAT_UNDEFINED;
      VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
    };

    void Open(VkDevice device, const Fns &fns, VkPipelineLayout layout)
    {
      device_ = device;
      fns_ = fns;
      layout_ = layout;
    }

    bool ok() const { return device_ && layout_; }
    void SetCache(VkPipelineCache cache) { cache_ = cache; }

    // Close only when no threads are using it.
    void Close()
    {
      for (auto &[key, h] : halves_)
        Destroy(h.pipeline);

      for (auto &[key, p] : inputs_)
        Destroy(p);

      for (auto &[key, p] : outputs_)
        Destroy(p);

      halves_.clear();
      inputs_.clear();
      outputs_.clear();
      device_ = VK_NULL_HANDLE;
    }

    // Cache a compiled shader; keep retains it for linking. False on failure.
    bool Prepare(const Code &code, bool vertex, bool keep)
    {
      if (keep)
        return Half(code, vertex, true) != VK_NULL_HANDLE;

      {
        std::lock_guard lock(mutex_);

        if (halves_.contains(Key{code, vertex}))
          return true;
      }

      const VkPipeline p = Compile(code, vertex);
      Destroy(p);
      return p != VK_NULL_HANDLE;
    }

    // Link shader stages (no pixel shader data: depth only).
    // Build missing stages if requested; otherwise return null if not ready.
    VkPipeline Link(const Code &vs, const Code &ps, const State &state, bool build)
    {
      const VkPipeline v = Half(vs, true, build);

      if (!v && !build)
        return VK_NULL_HANDLE;

      const VkPipeline f = Half(ps, false, build);

      if (!v || !f)
        return VK_NULL_HANDLE;

      const VkPipeline parts[4] = {Input(state), v, f, Output(state)};

      if (!parts[0] || !parts[3])
        return VK_NULL_HANDLE;

      VkPipelineLibraryCreateInfoKHR li = {VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR};
      li.libraryCount = 4;
      li.pLibraries = parts;
      VkGraphicsPipelineCreateInfo pi = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
      pi.pNext = &li;
      pi.layout = layout_;
      VkPipeline out = VK_NULL_HANDLE;
      return fns_.create(device_, VK_NULL_HANDLE, 1, &pi, nullptr, &out) == VK_SUCCESS ? out : VK_NULL_HANDLE;
    }

    size_t kept()
    {
      std::lock_guard lock(mutex_);
      return halves_.size();
    }

  private:
    struct Key
    {
      Code code;
      bool vertex = false;
      bool operator==(const Key &) const = default;
    };

    struct KeyHash
    {
      size_t operator()(const Key &k) const
      {
        const uint64_t h = (uint64_t(uintptr_t(k.code.data)) >> 2) * 0x9E3779B97F4A7C15ull;
        return size_t(h ^ (h >> 32) ^ (uint64_t(k.code.spec) << 1) ^ uint64_t(k.vertex));
      }
    };

    struct Entry
    {
      VkPipeline pipeline = VK_NULL_HANDLE;
      bool done = false;
    };

    void Destroy(VkPipeline p)
    {
      if (p)
        fns_.destroy(device_, p, nullptr);
    }

    VkPipeline Half(const Code &code, bool vertex, bool build)
    {
      const Key key{code, vertex};

      {
        std::unique_lock lock(mutex_);

        if (auto it = halves_.find(key); it != halves_.end())
        {
          Entry &e = it->second; // References survive insertions

          if (!e.done && !build)
            return VK_NULL_HANDLE;

          cv_.wait(lock, [&]
                   { return e.done; });
          return e.pipeline;
        }

        if (!build)
          return VK_NULL_HANDLE;

        halves_.try_emplace(key);
      }

      const VkPipeline p = Compile(code, vertex);

      {
        std::lock_guard lock(mutex_);
        Entry &e = halves_[key];
        e.pipeline = p;
        e.done = true;
      }

      cv_.notify_all();
      return p;
    }

    static constexpr VkDynamicState kDynamic[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS, VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY, VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE, VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_FRONT_FACE, VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE, VK_DYNAMIC_STATE_DEPTH_COMPARE_OP, VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE}; // Stride state requires vertex bindings

    static VkPipelineDynamicStateCreateInfo Dynamic(bool strides)
    {
      VkPipelineDynamicStateCreateInfo dy = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
      dy.dynamicStateCount = uint32_t(std::size(kDynamic)) - (strides ? 0 : 1);
      dy.pDynamicStates = kDynamic;
      return dy;
    }

    VkPipeline Library(VkGraphicsPipelineCreateInfo &pi, VkGraphicsPipelineLibraryFlagsEXT part, const void *next, VkPipelineCache cache)
    {
      VkGraphicsPipelineLibraryCreateInfoEXT gi = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT};
      gi.pNext = next;
      gi.flags = part;
      pi.pNext = &gi;
      pi.flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR;
      VkPipeline out = VK_NULL_HANDLE;
      return fns_.create(device_, cache, 1, &pi, nullptr, &out) == VK_SUCCESS ? out : VK_NULL_HANDLE;
    }

    VkPipeline Compile(const Code &code, bool vertex)
    {
      VkShaderModule module = VK_NULL_HANDLE;
      const VkSpecializationMapEntry entry = {0, 0, 4};
      const VkSpecializationInfo spec = {1, &entry, 4, &code.spec};
      VkPipelineShaderStageCreateInfo stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};

      if (code.data)
      {
        VkShaderModuleCreateInfo mi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        std::vector<uint32_t> aligned;
        mi.codeSize = code.size & ~size_t(3);
        mi.pCode = static_cast<const uint32_t *>(code.data);

        if (uintptr_t(code.data) & 3)
        {
          aligned.resize(mi.codeSize / 4);
          std::memcpy(aligned.data(), code.data, mi.codeSize);
          mi.pCode = aligned.data();
        }

        if (fns_.create_module(device_, &mi, nullptr, &module) != VK_SUCCESS)
          return VK_NULL_HANDLE;

        stage.stage = vertex ? VK_SHADER_STAGE_VERTEX_BIT : VK_SHADER_STAGE_FRAGMENT_BIT;
        stage.module = module;
        stage.pName = "main";
        stage.pSpecializationInfo = &spec;
      }

      const VkPipelineDynamicStateCreateInfo dy = Dynamic(false);
      const VkPipelineRenderingCreateInfo ri = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO}; // Attachment formats are set in the output library
      VkGraphicsPipelineCreateInfo pi = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
      pi.stageCount = code.data ? 1 : 0;
      pi.pStages = code.data ? &stage : nullptr;
      pi.pDynamicState = &dy;
      pi.layout = layout_;

      VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
      vp.viewportCount = 1;
      vp.scissorCount = 1;
      VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
      rs.polygonMode = VK_POLYGON_MODE_FILL;
      rs.depthBiasEnable = VK_TRUE; // Dynamic values, zero disables bias
      rs.lineWidth = 1.0f;
      VkPipelineDepthStencilStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO}; // Dynamic depth state, no stencil

      if (vertex)
      {
        pi.pViewportState = &vp;
        pi.pRasterizationState = &rs;
      }
      else
      {
        pi.pDepthStencilState = &ds;
      }

      const VkPipeline out = Library(pi, vertex ? VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT : VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT, &ri, cache_);

      if (module)
        fns_.destroy_module(device_, module, nullptr);

      return out;
    }

    // Create non-shader pipeline libraries on demand.
    VkPipeline Input(const State &s)
    {
      std::vector<uint32_t> key = {uint32_t(s.topology)};

      for (const auto &b : s.bindings)
        key.insert(key.end(), {b.binding, uint32_t(b.inputRate)});

      key.push_back(~0u);

      for (const auto &a : s.attributes)
        key.insert(key.end(), {a.location, a.binding, uint32_t(a.format), a.offset});

      std::lock_guard lock(parts_mutex_);

      if (auto it = inputs_.find(key); it != inputs_.end())
        return it->second;

      VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
      vi.vertexBindingDescriptionCount = uint32_t(s.bindings.size());
      vi.pVertexBindingDescriptions = s.bindings.data();
      vi.vertexAttributeDescriptionCount = uint32_t(s.attributes.size());
      vi.pVertexAttributeDescriptions = s.attributes.data();
      VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
      ia.topology = s.topology;
      const VkPipelineDynamicStateCreateInfo dy = Dynamic(!s.bindings.empty());
      VkGraphicsPipelineCreateInfo pi = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
      pi.pVertexInputState = &vi;
      pi.pInputAssemblyState = &ia;
      pi.pDynamicState = &dy;
      const VkPipeline p = Library(pi, VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT, nullptr, VK_NULL_HANDLE);

      if (p)
        inputs_.emplace(std::move(key), p);

      return p;
    }

    VkPipeline Output(const State &s)
    {
      const VkPipelineColorBlendAttachmentState &b = s.blend;
      const std::vector<uint32_t> key = {uint32_t(s.color), uint32_t(s.depth), uint32_t(s.stencil), uint32_t(s.samples), b.blendEnable, uint32_t(b.srcColorBlendFactor), uint32_t(b.dstColorBlendFactor), uint32_t(b.colorBlendOp), uint32_t(b.srcAlphaBlendFactor), uint32_t(b.dstAlphaBlendFactor), uint32_t(b.alphaBlendOp), b.colorWriteMask};
      std::lock_guard lock(parts_mutex_);

      if (auto it = outputs_.find(key); it != outputs_.end())
        return it->second;

      VkPipelineRenderingCreateInfo ri = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
      ri.colorAttachmentCount = s.color != VK_FORMAT_UNDEFINED ? 1 : 0;
      ri.pColorAttachmentFormats = &s.color;
      ri.depthAttachmentFormat = s.depth;
      ri.stencilAttachmentFormat = s.stencil;
      VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
      cb.attachmentCount = ri.colorAttachmentCount;
      cb.pAttachments = &s.blend;
      VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
      ms.rasterizationSamples = s.samples;
      const VkPipelineDynamicStateCreateInfo dy = Dynamic(false);
      VkGraphicsPipelineCreateInfo pi = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
      pi.pColorBlendState = &cb;
      pi.pMultisampleState = &ms;
      pi.pDynamicState = &dy;
      const VkPipeline p = Library(pi, VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT, &ri, VK_NULL_HANDLE);

      if (p)
        outputs_.emplace(key, p);

      return p;
    }

    VkDevice device_ = VK_NULL_HANDLE;
    Fns fns_;
    VkPipelineLayout layout_ = VK_NULL_HANDLE;
    VkPipelineCache cache_ = VK_NULL_HANDLE;
    std::mutex mutex_;
    std::condition_variable cv_;
    std::unordered_map<Key, Entry, KeyHash> halves_;
    std::mutex parts_mutex_;
    std::map<std::vector<uint32_t>, VkPipeline> inputs_, outputs_;
  };
}
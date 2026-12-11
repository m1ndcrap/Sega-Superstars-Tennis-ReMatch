// SPIR-V to MSL conversion

#include "gpu/native/gfx/metal/metal_shaders.h"

#include "spirv_msl.hpp"

#include <cstring>
#include <cstdlib>
#include <exception>
#include <vector>

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

namespace sst::gfx::metal
{
  namespace
  {
#if defined(SST_MSL_FOR_MAC) || (defined(__APPLE__) && TARGET_OS_OSX && !defined(SST_MSL_FOR_IOS))
    constexpr bool kMac = true; // SST_MSL_FOR_IOS / SST_MSL_FOR_MAC: the bake tool's target, whatever machine it runs on
#else
    constexpr bool kMac = false;
#endif
  }

  bool MslForIos() { return !kMac; }

  uint64_t MslStageInputs(const std::string &source)
  {
    uint64_t mask = 0;

    for (size_t at = source.find("[[user(locn"); at != std::string::npos; at = source.find("[[user(locn", at + 1))
    {
      const uint32_t n = uint32_t(std::strtoul(source.c_str() + at + 11, nullptr, 10));

      if (n >= 64)
        return ~0ull;

      mask |= 1ull << n;
    }

    return mask;
  }

  MslResult SpirvToMsl(const void *spirv, size_t bytes, const MslRequest &request)
  {
    MslResult r;

    if (!spirv || bytes < 20 || (bytes & 3))
    {
      r.error = "not SPIR-V";
      return r;
    }

    std::vector<uint32_t> words(bytes / 4);
    std::memcpy(words.data(), spirv, bytes);

    try
    {
      spirv_cross::CompilerMSL msl(std::move(words));
      const spv::ExecutionModel model = msl.get_execution_model();

      spirv_cross::CompilerMSL::Options o = msl.get_msl_options();
      o.platform = kMac ? spirv_cross::CompilerMSL::Options::macOS : spirv_cross::CompilerMSL::Options::iOS;
      o.set_msl_version(3, 0);
      o.argument_buffers = true;
      o.argument_buffers_tier = spirv_cross::CompilerMSL::Options::ArgumentBuffersTier::Tier2;
      o.runtime_array_rich_descriptor = true; // Bindless arrays of 8-byte resource IDs
      o.ios_support_base_vertex_instance = true;
      o.pad_fragment_output_components = true;
      o.enable_frag_output_mask = request.color ? 0xFFFFFFFFu : 0u;
      o.enable_frag_depth_builtin = request.depth;
      msl.set_msl_options(o);

      // Reverse Vulkan's Y inversion (-fvk-invert-y) for Metal
      spirv_cross::CompilerGLSL::Options common = msl.get_common_options();
      common.vertex.flip_vert_y = model == spv::ExecutionModelVertex;
      msl.set_common_options(common);

      for (uint32_t set = 0; set < kTableBuffers; ++set)
      {
        msl.set_argument_buffer_device_address_space(set, true); // Runtime-sized arrays require device memory
        spirv_cross::MSLResourceBinding b;
        b.stage = model;
        b.desc_set = set;
        b.binding = spirv_cross::kArgumentBufferBinding;
        b.msl_buffer = set;
        msl.add_msl_resource_binding(b);
      }

      spirv_cross::MSLResourceBinding pc;
      pc.stage = model;
      pc.desc_set = spirv_cross::kPushConstDescSet;
      pc.binding = spirv_cross::kPushConstBinding;
      pc.msl_buffer = kPushConstantBuffer;
      msl.add_msl_resource_binding(pc);

      for (const spirv_cross::SpecializationConstant &c : msl.get_specialization_constants())
      {
        if (c.constant_id == 0)
          r.spec_constant = true;
      }

      // Remove unused vertex outputs
      if (model == spv::ExecutionModelVertex && request.keep_outputs != ~0ull)
      {
        for (const spirv_cross::Resource &out : msl.get_shader_resources().stage_outputs)
        {
          if (!msl.has_decoration(out.id, spv::DecorationLocation))
            continue;

          const uint32_t location = msl.get_decoration(out.id, spv::DecorationLocation);

          if (location < 64 && !((request.keep_outputs >> location) & 1))
            msl.mask_stage_output_by_location(location, msl.get_decoration(out.id, spv::DecorationComponent));
        }
      }

      r.source = msl.compile();
      r.entry = msl.get_cleansed_entry_point_name("main", model);

      // Record fragment inputs required from the vertex shader
      if (model == spv::ExecutionModelFragment)
        r.inputs = MslStageInputs(r.source);

      if (r.entry.empty())
        r.entry = "main0";
    }
    catch (const std::exception &e)
    {
      r.source.clear();
      r.error = e.what();
    }

    return r;
  }
}
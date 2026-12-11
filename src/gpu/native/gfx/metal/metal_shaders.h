// Metal shaders converted from SPIR-V via SPIRV-Cross and compiled at runtime.

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace sst::gfx::metal
{
  // Buffer slots: 0-3 bindless tables (2D, 3D, cube, samplers), 4 push constants, 8-23 vertex buffers (D3D12 slots 0-15).
  // Texture tables share one MTLResourceID buffer.
  inline constexpr uint32_t kTableBuffers = 4;
  inline constexpr uint32_t kSamplerTableBuffer = 3;
  inline constexpr uint32_t kPushConstantBuffer = 4;
  inline constexpr uint32_t kVertexBufferBase = 8;
  inline constexpr uint32_t kVertexBufferSlots = 16;

  struct MslRequest
  {
    bool vertex = false; // Vertex shader with Vulkan Y inversion reversed
    bool color = true;   // Keep color outputs
    bool depth = true;   // Keep depth output
    uint8_t math = 0;    // 0: IEEE, 1: relaxed (keeps Inf/NaN), 2: fast
    // Vertex output mask: bit N = [[user(locnN)]], ~0: all
    uint64_t keep_outputs = ~0ull;
  };

  struct MslResult
  {
    std::string source;         // MSL source
    std::string entry;          // Entry point (main0)
    std::string error;          // Error if source is empty
    bool spec_constant = false; // Uses function constant 0 (g_SpecConstants)
    uint64_t inputs = ~0ull;    // Fragment input mask; ~0: unknown or beyond 63
  };

  MslResult SpirvToMsl(const void *spirv, size_t bytes, const MslRequest &request);

  // True when targeting iOS (app or MSL bake tool)
  bool MslForIos();

  // Fragment input location mask (~0: locations beyond 63)
  uint64_t MslStageInputs(const std::string &source);

  // Increment when conversion output changes to invalidate old MSL packs
  inline constexpr uint32_t kMslConvertVersion = 1;
}
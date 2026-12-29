// Fast blend shape shaders: position = base + sum(target * weight).
// Matches interpreter results; unsupported cases use the interpreter.

#pragma once

#include "gpu/native/memexport.h"

#include <cstdint>

namespace sst::native::memexport_blend
{
  struct Shader
  {
    uint32_t targets = 0; // 0: unrecognized shader
    uint32_t slot = 0, stride = 0;
    int32_t offsets[5] = {}; // Base and target offsets (dwords)
  };

  // Per-thread shader recognition cache.
  const Shader &Recognise(const uint32_t *ucode, uint32_t dwords);

  struct Run
  {
    const uint8_t *in = nullptr; // First vertex
    uint32_t stride = 0;         // Bytes
    uint32_t base = 0;
    uint32_t count = 0; // Nonzero-weight targets
    uint32_t target[4] = {};
    float weight[4] = {};
    uint32_t last = 0;                     // Highest vertex index
    uint32_t out_begin = 0, out_count = 0; // Output address and element count
  };

  // Returns false if interpreter fallback is needed.
  bool Prepare(const Shader &shader, const VsConstants &constants, const uint8_t *membase, const uint32_t *indices, uint32_t count, Run &run);

  // Blend indexed vertices, writing three floats per vertex at out + 12 * v.
  void Blend(const Run &run, const uint32_t *indices, uint32_t count, uint8_t *out);
}
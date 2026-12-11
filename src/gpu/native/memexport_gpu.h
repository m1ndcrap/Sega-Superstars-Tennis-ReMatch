// GPU memory-export shaders (morphing / skinning) using the CPU interpreter as a compute kernel.
// --sst_gpu_memexport=verify: render CPU output and compare sampled GPU runs word by word.
// Microcode is decoded once on the CPU (BuildProgram) to avoid parsing on the GPU.

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace sst::native::memexport_gpu
{
  // Kernel statistics counters
  enum Stat : uint32_t
  {
    kStatElements = 0,
    kStatBadAddress,
    kStatOutOfRange,
    kStatBadFormat,
    kStatFetchOob,
    kStatMalformed,
    kStatVertices,
    kStatOutsideWindow,
    kStatUnsupportedFormat,
    kStatCount = 16, // Buffer size
  };

  constexpr uint32_t kSlots = 96;
  constexpr uint32_t kNoInput = 0xFFFFFFFFu;

  // Decoded microcode
  struct Program
  {
    std::vector<uint32_t> cf;    // 4 words per control flow instruction
    std::vector<uint32_t> instr; // 8 words per ALU / fetch instruction
    bool ok = false;
    std::string why; // Failure reason
  };

  bool BuildProgram(const uint32_t *ucode, uint32_t dwords, Program *out);

  // Vertex fetch slot addresses and guest physical ranges
  struct SlotTable
  {
    uint64_t address[kSlots]; // GPU address (0: none)
    uint32_t begin[kSlots], size[kSlots];

    SlotTable()
    {
      for (uint32_t i = 0; i < kSlots; ++i)
        address[i] = 0, begin[i] = size[i] = 0;
    }
  };

  // Pack constants, fetch slots, decoded program and vertex indices into kernel parameters.
  // out_begin / out_size define the guest output range.
  std::vector<uint32_t> BuildParams(const Program &program, const float *constants, const uint32_t bools[8], const uint32_t loops[32], const uint32_t fetch[192],
                                    const SlotTable &slots, const uint32_t *indices, uint32_t count, uint32_t out_begin, uint32_t out_size);

  // Kernel languages: Metal MSL, Vulkan SPIR-V and D3D12 DXIL
  enum class Language
  {
    kMsl,
    kSpirv,
    kDxil,
  };

  // Generic kernel (sst_memexport): interprets control flow at runtime.
  // Buffers: 0 params, 1 input, 2 output, 3 stats.
  const std::string &KernelSource(Language language);

  // Shader-specific kernel with literal instructions and minimal temp registers.
  // Falls back to the generic kernel for loops, calls, jumps or relative temps.
  struct Specialised
  {
    bool ok = false;
    uint32_t temps = 0;   // MX_TEMPS
    std::string function; // Generated MxProgram function
    std::string why;      // Failure reason
  };

  Specialised Specialise(const Program &program);

  // Specialised kernel source with the same entry point and buffers as KernelSource
  std::string SpecialisedSource(const Specialised &s, Language language);

  // GPU vertex decoding (sst_vdecode, VdVertex layout). Buffers: 0 params, 1 output.
  const std::string &VertexDecodeSource(Language language);

  struct VdStream
  {
    uint64_t address = 0; // First vertex address
    uint32_t stride = 0, endian = 0;
  };

  struct VdElement
  {
    uint32_t stream = 0, format = 0, offset = 0;
    int32_t exp_adjust = 0;
    bool is_signed = false, normalized = true, no_zero = false, as_uint = false;
    uint8_t sel[4] = {0, 1, 2, 3};
  };

  std::vector<uint32_t> BuildVertexDecodeParams(uint32_t vertices, const VdStream *streams, uint32_t stream_count, const VdElement *elements, uint32_t element_count);

  // D3D12 / Vulkan startup probe (sst_probe, one thread).
  // Tests kernel operations and a two-instruction program for driver errors.
  // Buffers: params, params, output, counters.
  inline constexpr uint32_t kProbeOutputWords = 128;
  const std::string &ProbeSource(Language language);

  // Probe parameters; data_address = params GPU address + 64 bytes
  std::vector<uint32_t> ProbeParams(uint64_t data_address);

  // Validate probe output (initialized to 0xCDCDCDCD); empty if correct
  std::string CheckProbe(const uint32_t *params, const uint32_t *output);

  // Compare CPU / GPU output: exact bits or 1e-4 float tolerance
  // (relative, absolute below 1) to account for rounding differences.
  struct Comparison
  {
    uint64_t words = 0, exact = 0, close = 0, mismatched = 0;
    double max_abs = 0, max_rel = 0;
    bool has_first = false;
    uint32_t first_word = 0;
    float first_cpu = 0, first_gpu = 0;
  };

  void Compare(const uint8_t *cpu, const uint8_t *gpu, size_t bytes, uint32_t endian, Comparison *c);
}
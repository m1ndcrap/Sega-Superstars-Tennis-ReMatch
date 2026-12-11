// GPU memexport decoding, kernel parameters, and CPU/GPU comparison

#include "gpu/native/memexport_gpu.h"

#include "gpu/native/cpu_shader.h"
#include "gpu/native/cpu_shader_values.h"
#include "gpu/native/memexport_gpu_kernel.h"

#include <rex/xenos/ucode.h>

#include <format>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace sst::native::memexport_gpu
{
  namespace ucode = rex::xenos::ucode;
  using cpu_shader::AsUint;
  using cpu_shader::ReadCf;

  namespace
  {
    uint32_t Source(const ucode::AluInstruction &a, uint32_t i)
    {
      const uint32_t reg = a.GetSrcReg(i);
      uint32_t w = reg & 0xFFu;

      if (a.IsSrcTemp(i))
      {
        w |= 1u << 8;
        w |= ucode::AluInstruction::GetSrcTempReg(reg) << 9;
        w |= uint32_t(ucode::AluInstruction::IsSrcTempRelative(reg)) << 15;
        w |= uint32_t(ucode::AluInstruction::IsSrcTempValueAbsolute(reg)) << 16;
      }

      w |= uint32_t(a.IsSrcNegated(i)) << 17;
      w |= uint32_t(a.IsSrcConstAddressed(i)) << 18;
      const uint32_t swz = a.GetSrcSwizzle(i);

      for (uint32_t c = 0; c < 4; ++c)
        w |= ucode::AluInstruction::GetSwizzledComponentIndex(swz, c) << (20 + 2 * c);

      return w;
    }

    void Instruction(const uint32_t *ins, bool fetch, uint32_t out[8])
    {
      std::fill(out, out + 8, 0u);

      if (fetch)
      {
        const auto &f = *reinterpret_cast<const ucode::FetchInstruction *>(ins);
        const uint32_t pred = uint32_t(f.IsPredicated()) << 2 | uint32_t(f.GetPredicateCondition()) << 3;

        if (f.GetOpcode() == ucode::FetchOpcode::kVertexFetch)
        {
          const auto &v = *reinterpret_cast<const ucode::VertexFetchInstruction *>(ins);
          out[0] = 1u | pred | uint32_t(v.IsMiniFetch()) << 4 | uint32_t(v.IsIndexRounded()) << 5 | uint32_t(v.IsSigned()) << 6 | uint32_t(v.IsNormalized()) << 7 | uint32_t(v.GetSignedRFMode() == rex::xenos::SignedRepeatingFractionMode::kNoZero) << 8 | uint32_t(v.IsSrcRelative()) << 9 | uint32_t(v.IsDestRelative()) << 10 | (v.GetSrcSwizzle() & 3u) << 11 | (v.GetFetchConstantIndex() & 127u) << 13 | (uint32_t(v.GetDataFormat()) & 63u) << 20;
          out[1] = (v.GetSrcReg() & 63u) | (v.GetDest() & 63u) << 6 | (v.GetDestSwizzle() & 0xFFFu) << 12;
          out[2] = v.GetStride();
          out[3] = uint32_t(v.GetOffset());
          out[4] = uint32_t(int32_t(v.GetExpAdjust()));
        }
        else
        {
          out[0] = 3u | pred | uint32_t(f.IsDestRelative()) << 10;
          out[1] = (f.GetDest() & 63u) << 6 | (f.GetDestSwizzle() & 0xFFFu) << 12;
        }

        return;
      }

      const auto &a = *reinterpret_cast<const ucode::AluInstruction *>(ins);
      const ucode::AluVectorOpcodeTraits &vi = ucode::GetAluVectorOpcodeTraits(a.GetVectorOpcode());
      const ucode::AluScalarOpcodeTraits &si = ucode::GetAluScalarOpcodeTraits(a.GetScalarOpcode());
      uint32_t used = 0;

      for (uint32_t i = 0; i < 3; ++i)
        used |= uint32_t(vi.operand_components_used[i] != 0) << i;

      out[0] = 2u | uint32_t(a.IsPredicated()) << 2 | uint32_t(a.GetPredicateCondition()) << 3 | uint32_t(a.IsExport()) << 4 | uint32_t(a.IsVectorClamped()) << 5 | uint32_t(a.IsScalarClamped()) << 6 | uint32_t(vi.changed_state != 0) << 7 | (uint32_t(a.GetScalarOpcode()) & 63u) << 8 | (uint32_t(a.GetVectorOpcode()) & 31u) << 14 | used << 19 | (std::min<uint32_t>(si.operand_count, 3) & 3u) << 22 | uint32_t(si.single_operand_is_two_component) << 24 | uint32_t(a.IsConstAddressRegisterRelative()) << 25;
      out[1] = a.GetVectorOpResultWriteMask() | a.GetScalarOpResultWriteMask() << 4 | a.GetConstant0WriteMask() << 8 | a.GetConstant1WriteMask() << 12 | (a.GetVectorDest() & 63u) << 16 | uint32_t(a.IsVectorDestRelative()) << 22 | (a.GetScalarDest() & 63u) << 23 | uint32_t(a.IsScalarDestRelative()) << 29;
      out[2] = Source(a, 1);
      out[3] = Source(a, 2);
      out[4] = Source(a, 3);
      out[5] = a.GetScalarConstRegOpSrcTempReg();
    }
  }

  bool BuildProgram(const uint32_t *ucode, uint32_t dwords, Program *out)
  {
    using Op = ucode::ControlFlowOpcode;
    out->cf.clear();
    out->instr.clear();
    out->ok = false;

    if (!ucode || dwords < 3)
    {
      out->why = "no microcode";
      return false;
    }

    for (uint32_t cf = 0;; ++cf)
    {
      ucode::ControlFlowInstruction ci;

      if (!ReadCf(ucode, dwords, cf, &ci))
        break;

      uint32_t e[4] = {};
      const Op op = ci.GetOpcode();

      switch (op)
      {
      case Op::kNop:
      case Op::kMarkVSFetchDone:
        break;

      case Op::kExec:
      case Op::kExecEnd:
      case Op::kCondExec:
      case Op::kCondExecEnd:
      case Op::kCondExecPred:
      case Op::kCondExecPredEnd:
      case Op::kCondExecPredClean:
      case Op::kCondExecPredCleanEnd:
      {
        const auto &exec = *reinterpret_cast<const ucode::ControlFlowExecInstruction *>(&ci);
        uint32_t flags = ucode::IsControlFlowOpcodeEnd(op) ? 1u : 0u;

        if (op == Op::kCondExec || op == Op::kCondExecEnd || op == Op::kCondExecPredClean || op == Op::kCondExecPredCleanEnd)
        {
          const auto &c = *reinterpret_cast<const ucode::ControlFlowCondExecInstruction *>(&ci);
          flags |= 1u << 1 | uint32_t(c.GetCondition()) << 3 | (c.GetBoolAddress() & 0xFFu) << 8;
        }
        else if (op == Op::kCondExecPred || op == Op::kCondExecPredEnd)
        {
          const auto &c = *reinterpret_cast<const ucode::ControlFlowCondExecPredInstruction *>(&ci);
          flags |= 2u << 1 | uint32_t(c.GetCondition()) << 3;
        }

        // Copy instructions in order; flag out-of-range execs as malformed after the valid instructions, matching CPU behavior
        const uint32_t first = uint32_t(out->instr.size() / 8);
        uint32_t n = 0;

        for (uint32_t i = 0; i < exec.GetCount(); ++i)
        {
          const uint32_t address = exec.GetAddress() + i;

          if (3 * size_t(address) + 3 > dwords)
          {
            flags |= 1u << 4;
            break;
          }

          uint32_t w[8];
          Instruction(&ucode[3 * address], (exec.GetSequence() >> (2 * i)) & 1, w);
          out->instr.insert(out->instr.end(), w, w + 8);
          ++n;
        }

        e[0] = 1, e[1] = first, e[2] = n, e[3] = flags;
        break;
      }

      case Op::kLoopStart:
      {
        const auto &l = *reinterpret_cast<const ucode::ControlFlowLoopStartInstruction *>(&ci);
        e[0] = 2, e[1] = l.GetAddress(), e[2] = l.GetLoopID(), e[3] = l.IsRepeat() ? 1u : 0u;
        break;
      }

      case Op::kLoopEnd:
      {
        const auto &l = *reinterpret_cast<const ucode::ControlFlowLoopEndInstruction *>(&ci);
        e[0] = 3, e[1] = l.GetAddress(), e[2] = l.IsPredicatedBreak() ? 1u : 0u, e[3] = l.GetCondition() ? 1u : 0u;
        break;
      }

      case Op::kCondCall:
      {
        const auto &c = *reinterpret_cast<const ucode::ControlFlowCondCallInstruction *>(&ci);
        e[0] = 4, e[1] = c.GetAddress();
        e[3] = uint32_t(c.IsUnconditional()) | uint32_t(c.IsPredicated()) << 1 | uint32_t(c.GetCondition()) << 2 | (c.GetBoolAddress() & 0xFFu) << 8;
        break;
      }

      case Op::kReturn:
        e[0] = 5;
        break;

      case Op::kCondJmp:
      {
        const auto &c = *reinterpret_cast<const ucode::ControlFlowCondJmpInstruction *>(&ci);
        e[0] = 6, e[1] = c.GetAddress();
        e[3] = uint32_t(c.IsUnconditional()) | uint32_t(c.IsPredicated()) << 1 | uint32_t(c.GetCondition()) << 2 | (c.GetBoolAddress() & 0xFFu) << 8;
        break;
      }

      case Op::kAlloc:
        e[0] = 7;
        break;

      default:
        e[0] = 9;
        break;
      }

      out->cf.insert(out->cf.end(), e, e + 4);
    }

    if (out->cf.empty())
    {
      out->why = "no control flow";
      return false;
    }

    out->ok = true;
    return true;
  }

  std::vector<uint32_t> BuildParams(const Program &program, const float *constants, const uint32_t bools[8], const uint32_t loops[32], const uint32_t fetch[192], const SlotTable &slots, const uint32_t *indices, uint32_t count, uint32_t out_begin, uint32_t out_size)
  {
    constexpr uint32_t kHeader = 16;
    const uint32_t off_const = kHeader, off_bool = off_const + 1024, off_loop = off_bool + 8, off_fetch = off_loop + 32, off_slots = off_fetch + 192;
    const uint32_t off_cf = off_slots + 4 * kSlots, off_instr = off_cf + uint32_t(program.cf.size());
    const uint32_t off_indices = off_instr + uint32_t(program.instr.size());
    std::vector<uint32_t> p(size_t(off_indices) + count);

    p[0] = uint32_t(program.cf.size() / 4);
    p[1] = uint32_t(program.instr.size() / 8);
    p[2] = count;
    p[3] = out_begin;
    p[4] = out_size;
    p[5] = off_const;
    p[6] = off_bool;
    p[7] = off_loop;
    p[8] = off_fetch;
    p[9] = off_slots;
    p[10] = off_cf;
    p[11] = off_instr;
    p[12] = off_indices;

    std::memcpy(&p[off_const], constants, 1024 * 4);
    std::memcpy(&p[off_bool], bools, 8 * 4);

    if (loops)
      std::memcpy(&p[off_loop], loops, 32 * 4);

    std::memcpy(&p[off_fetch], fetch, 192 * 4);

    for (uint32_t s = 0; s < kSlots; ++s)
    {
      p[off_slots + 4 * s] = uint32_t(slots.address[s]);
      p[off_slots + 4 * s + 1] = uint32_t(slots.address[s] >> 32);
      p[off_slots + 4 * s + 2] = slots.begin[s];
      p[off_slots + 4 * s + 3] = slots.size[s];
    }

    std::copy(program.cf.begin(), program.cf.end(), p.begin() + off_cf);
    std::copy(program.instr.begin(), program.instr.end(), p.begin() + off_instr);
    std::memcpy(&p[off_indices], indices, size_t(count) * 4);
    return p;
  }

  namespace
  {
    std::string Prelude(Language language)
    {
      if (language == Language::kMsl)
        return kKernelMslPrelude;

      return std::string(kKernelHlslPrelude) + (language == Language::kSpirv ? kKernelSpirvPrelude : kKernelDxilPrelude);
    }

    const char *Entry(Language language)
    {
      return language == Language::kMsl ? kKernelMslEntry : language == Language::kSpirv ? kKernelSpirvEntry
                                                                                         : kKernelDxilEntry;
    }
  }

  const std::string &KernelSource(Language language)
  {
    static const std::string sources[3] = {Prelude(Language::kMsl) + kKernelBody + Entry(Language::kMsl), Prelude(Language::kSpirv) + kKernelBody + Entry(Language::kSpirv), Prelude(Language::kDxil) + kKernelBody + Entry(Language::kDxil)};
    return sources[size_t(language)];
  }

  Specialised Specialise(const Program &program)
  {
    Specialised out;
    uint32_t temps = 1; // r0: vertex index
    bool relative = false;

    auto use = [&](uint32_t reg, bool rel)
    {
      relative |= rel;
      temps = std::max(temps, (reg & 63u) + 1);
    };

    // Stop at the first end exec, even if skipped; no jumps past it
    size_t cf_end = program.cf.size();

    for (size_t c = 0; c + 4 <= program.cf.size(); c += 4)
    {
      const uint32_t op = program.cf[c];

      if ((op == 1 && (program.cf[c + 3] & 1u)) || op == 9)
      {
        cf_end = c + 4;
        break;
      }
    }

    // Registers used by executed instructions
    std::vector<uint32_t> run;

    for (size_t c = 0; c + 4 <= cf_end; c += 4)
    {
      if (program.cf[c] == 1)
      {
        for (uint32_t i = 0; i < program.cf[c + 2]; ++i)
        {
          if (size_t(program.cf[c + 1] + i) * 8 + 8 <= program.instr.size())
            run.push_back(program.cf[c + 1] + i);
        }
      }
    }

    for (const uint32_t index : run)
    {
      const uint32_t *w = &program.instr[size_t(index) * 8];
      const uint32_t kind = w[0] & 3u;

      if (kind == 2)
      {
        const uint32_t vmask = w[1] & 15u, smask = (w[1] >> 4) & 15u, vused = (w[0] >> 19) & 7u, sop = (w[0] >> 8) & 63u, scount = (w[0] >> 22) & 3u;
        const bool exported = (w[0] >> 4) & 1u, vchanged = (w[0] >> 7) & 1u;

        if (vmask || vchanged)
          for (uint32_t k = 0; k < 3; ++k)
            if (((vused >> k) & 1u) && ((w[2 + k] >> 8) & 1u))
              use((w[2 + k] >> 9) & 63u, (w[2 + k] >> 15) & 1u);

        if (sop != 50 && scount == 1 && ((w[4] >> 8) & 1u))
          use((w[4] >> 9) & 63u, (w[4] >> 15) & 1u);

        if (sop != 50 && scount == 2)
          use(w[5] & 63u, false);

        if (!exported && vmask)
          use((w[1] >> 16) & 63u, (w[1] >> 22) & 1u);

        if (!exported && smask)
          use((w[1] >> 23) & 63u, (w[1] >> 29) & 1u);
      }
      else if (kind == 1)
      {
        if (!((w[0] >> 4) & 1u))
          use(w[1] & 63u, (w[0] >> 9) & 1u);

        use((w[1] >> 6) & 63u, (w[0] >> 10) & 1u);
      }
      else
      {
        use((w[1] >> 6) & 63u, (w[0] >> 10) & 1u);
      }
    }

    if (relative)
    {
      out.why = "relative temp addressing";
      return out;
    }

    std::string f = "inline void MxProgram(MX_REF(MxJob) j, uint vtx)\n{\n  MxState s;\n  MxInit(j, s, vtx);\n  do\n  {\n";

    auto instruction = [&](const uint32_t *w, std::string &code)
    {
      const uint32_t kind = w[0] & 3u;
      std::string call;

      if (kind == 2)
        call = std::format("MxAlu(j, s, 0x{:08X}u, 0x{:08X}u, 0x{:08X}u, 0x{:08X}u, 0x{:08X}u, 0x{:08X}u);", w[0], w[1], w[2], w[3], w[4], w[5]);
      else if (kind == 1)
        call = std::format("MxVfetch(j, s, 0x{:08X}u, 0x{:08X}u, 0x{:08X}u, 0x{:08X}u, 0x{:08X}u);", w[0], w[1], w[2], w[3], w[4]);
      else
        call = std::format("{{ float z[4] = {{0.0f, 0.0f, 0.0f, 0.0f}}; MxStoreFetch(s, {}u, {}, 0x{:03X}u, z); }}", (w[1] >> 6) & 63u, ((w[0] >> 10) & 1u) ? "true" : "false", (w[1] >> 12) & 0xFFFu);

      if ((w[0] >> 2) & 1u)
        code += std::format("      if (s.pred == {})\n        {}\n", ((w[0] >> 3) & 1u) ? "true" : "false", call);
      else
        code += "      " + call + "\n";
    };

    for (size_t c = 0; c + 4 <= cf_end; c += 4)
    {
      const uint32_t op = program.cf[c], a = program.cf[c + 1], b = program.cf[c + 2], flags = program.cf[c + 3];
      f += std::format("    // cf {}\n", c / 4);

      switch (op)
      {
      case 0:
        break;

      case 1:
      {
        const uint32_t kind = (flags >> 1) & 3u;
        const bool cond = (flags >> 3) & 1u;

        if (kind == 1)
          f += std::format("    if (MxBool(j, {}u) == {})\n", (flags >> 8) & 0xFFu, cond ? "true" : "false");
        else if (kind == 2)
          f += std::format("    if (s.pred == {})\n", cond ? "true" : "false");

        f += "    {\n";

        for (uint32_t i = 0; i < b; ++i)
        {
          if (size_t(a + i) * 8 + 8 > program.instr.size())
            break;

          instruction(&program.instr[size_t(a + i) * 8], f);
        }

        if ((flags >> 4) & 1u)
          f += "      STAT_ADD(j, 5, 1);\n      break;\n";

        f += "    }\n";

        if (flags & 1u)
          f += "    break;\n";

        break;
      }

      case 7:
        f += "    MxFlushExport(j, s);\n";
        break;

      case 9:
        f += "    STAT_ADD(j, 5, 1);\n    break;\n";
        break;

      default:
        out.why = op == 2 || op == 3 ? "a loop" : op == 4 || op == 5 ? "a call"
                                                                     : "a jump";
        return out;
      }
    }

    // Missing control-flow end is malformed, matching the generic kernel
    f += "    STAT_ADD(j, 5, 1);\n  } while (false);\n  MxFlushExport(j, s);\n  STAT_ADD(j, 6, 1);\n}\n";
    out.ok = true;
    out.temps = temps;
    out.function = std::move(f);
    return out;
  }

  std::string SpecialisedSource(const Specialised &s, Language language)
  {
    if (!s.ok)
      return {};

    return Prelude(language) + std::format("#define MX_TEMPS {}u\n", s.temps) + kKernelBody + s.function + "#define MX_RUN MxProgram\n" + Entry(language);
  }

  const std::string &VertexDecodeSource(Language language)
  {
    static const std::string sources[3] = {Prelude(Language::kMsl) + kKernelBody + kVertexDecodeEntry, Prelude(Language::kSpirv) + kKernelBody + kVertexDecodeSpirvEntry, Prelude(Language::kDxil) + kKernelBody + kVertexDecodeDxilEntry};
    return sources[size_t(language)];
  }

  const std::string &ProbeSource(Language language)
  {
    static const std::string sources[3] = {std::string(), Prelude(Language::kSpirv) + kKernelBody + kProbeBody + kProbeSpirvEntry, Prelude(Language::kDxil) + kKernelBody + kProbeBody + kProbeDxilEntry};
    return sources[size_t(language)];
  }

  namespace
  {
    constexpr uint32_t kProbeOut = 0x00800000u;
    constexpr uint32_t kProbeData[4] = {0x3F562000u, 0x3E112000u, 0x12345678u, 0xBF800000u};
    constexpr float kProbeFloats[4] = {1.5f, -2.25f, 0.8364258f, 3.0f};

    uint32_t Swap(uint32_t v, uint32_t endian)
    {
      if (endian == 1)
        return ((v & 0x00FF00FFu) << 8) | ((v >> 8) & 0x00FF00FFu);
      if (endian == 2)
        return (v << 24) | ((v & 0xFF00u) << 8) | ((v >> 8) & 0xFF00u) | (v >> 24);
      if (endian == 3)
        return (v << 16) | (v >> 16);
      return v;
    }

    uint32_t Bits(float f)
    {
      uint32_t u;
      std::memcpy(&u, &f, 4);
      return u;
    }
  }

  std::vector<uint32_t> ProbeParams(uint64_t data_address)
  {
    std::vector<uint32_t> p(72, 0);
    const uint32_t alu = 2u | (50u << 8) | (3u << 19), temp1 = (1u << 8) | (1u << 9) | (0xE4u << 20), temp2 = (1u << 8) | (2u << 9) | (0xE4u << 20);
    const uint32_t ea0 = (1u << 30) | (kProbeOut >> 2), ea2 = 0x4B000000u | (38u << 8) | 2u;
    p[0] = 1;         // cf entries
    p[2] = 1;         // vertices
    p[3] = kProbeOut; // output window
    p[4] = 256;
    p[5] = 44;  // constants
    p[10] = 48; // cf
    p[11] = 52; // instructions
    p[12] = 40; // indices
    std::copy(std::begin(kProbeData), std::end(kProbeData), p.begin() + 16);
    p[20] = uint32_t(data_address);
    p[21] = uint32_t(data_address >> 32);
    p[22] = 37;                         // Temp register beyond the specialized kernel range
    p[23] = 3u | (2u << 3) | (1u << 6); // fetch swizzle w z y x

    for (int k = 0; k < 4; ++k)
      p[24 + k] = Bits(kProbeFloats[k]);

    // eA: element 1 of 16, 4 floats, endian 2
    p[28] = ea0;
    p[29] = 0x4B000001u;
    p[30] = ea2;
    p[31] = 0x4B000010u;

    // ALU: r1 + r2 into eM0 (exported), then into r3
    p[32] = alu | (1u << 4);
    p[33] = 15u | (33u << 16);
    p[34] = temp1;
    p[35] = temp2;
    p[36] = alu;
    p[37] = 15u | (3u << 16);
    p[38] = temp1;
    p[39] = temp2;
    p[40] = 7;      // Vertex 0 index
    p[41] = 0x0123; // selectors w z y x

    // Program: eA = max(c0, c0) (element 3); eM0 = r0 + r0 (index 7)
    p[44] = ea0;
    p[45] = 0x4B000003u;
    p[46] = ea2;
    p[47] = 0x4B000010u;
    p[48] = 1; // exec instructions 0-1, end
    p[49] = 0;
    p[50] = 2;
    p[51] = 1;
    p[52] = alu | (1u << 4) | (2u << 14);
    p[53] = 15u | (32u << 16);
    p[54] = 0xE4u << 20;
    p[55] = 0xE4u << 20;
    p[60] = alu | (1u << 4);
    p[61] = 15u | (33u << 16);
    p[62] = (1u << 8) | (0xE4u << 20);
    p[63] = (1u << 8) | (0xE4u << 20);
    return p;
  }

  std::string CheckProbe(const uint32_t *params, const uint32_t *output)
  {
    uint32_t want[kProbeOutputWords];
    std::fill(std::begin(want), std::end(want), 0xCDCDCDCDu);
    const uint64_t address = uint64_t(params[20]) | (uint64_t(params[21]) << 32), sum = address + 0xFFFFFFF0u;

    for (uint32_t k = 0; k < 4; ++k)
    {
      want[k] = kProbeData[k];
      want[4 + k] = Swap(kProbeData[0], k);
      want[8 + k] = Swap(kProbeData[k], 2);
      want[15 + k] = Bits(kProbeFloats[k]);
      want[19 + k] = want[23 + k] = Bits(kProbeFloats[k] * 2.0f);
      want[68 + k] = Swap(Bits(kProbeFloats[k] * 2.0f), 2);
      want[76 + k] = k == 0 ? Swap(Bits(14.0f), 2) : 0u;
    }

    // Format 26: little-endian 16-bit components in words 2-3 (second word holds Z/W)
    const float packed[4] = {float(kProbeData[2] & 0xFFFF), float(kProbeData[2] >> 16), float(kProbeData[3] & 0xFFFF), float(kProbeData[3] >> 16)};

    for (uint32_t k = 0; k < 4; ++k)
    {
      want[33 + k] = Bits(kProbeFloats[3 - k]);
      want[37 + k] = Bits(packed[k]);
      want[41 + k] = Bits(packed[3 - k]);
      want[45 + k] = Swap(kProbeData[0], k);
      want[49 + k] = Bits(kProbeFloats[k] * 2.0f);
    }

    want[53] = 2;
    want[54] = Swap(Bits(kProbeFloats[0] * 2.0f), 2);
    want[12] = uint32_t(address >> 32) ^ uint32_t(address);
    want[13] = uint32_t(sum >> 32);
    want[14] = uint32_t(sum);
    want[27] = Bits(7.0f);
    want[28] = 1;
    want[29] = 0;
    want[30] = 1;
    want[31] = 0;
    want[32] = 1;

    struct Part
    {
      const char *name;
      uint32_t first, count;
    };

    static constexpr Part kParts[] = {{"loads", 0, 4}, {"byte swaps", 4, 4}, {"format decode", 8, 4}, {"64-bit address math", 12, 3}, {"a temp register", 15, 4}, {"ALU to export", 19, 4}, {"ALU to a temp", 23, 4}, {"state init", 27, 1}, {"export counters", 28, 2}, {"program counters", 30, 3}, {"a swizzled fetch", 33, 4}, {"a packed decode", 37, 4}, {"selectors", 41, 4}, {"byte swaps at a run-time endian", 45, 4}, {"the export's row", 49, 4}, {"the export's endian and word", 53, 2}, {"export write", 64, 16}};
    std::string out;

    for (const Part &part : kParts)
    {
      std::string words;
      uint32_t shown = 0;

      for (uint32_t i = part.first; i < part.first + part.count && shown < 4; ++i)
      {
        if (output[i] != want[i])
        {
          words += std::format("{}word {}: {:08X}, should be {:08X}", shown ? "; " : "", i, output[i], want[i]);
          ++shown;
        }
      }

      if (shown)
        out += std::format("{}{} ({})", out.empty() ? "" : ", ", part.name, words);
    }

    return out;
  }

  std::vector<uint32_t> BuildVertexDecodeParams(uint32_t vertices, const VdStream *streams, uint32_t stream_count, const VdElement *elements, uint32_t element_count)
  {
    std::vector<uint32_t> p(3 + 4 * size_t(stream_count) + 4 * size_t(element_count));
    p[0] = vertices;
    p[1] = element_count;
    p[2] = stream_count;

    for (uint32_t s = 0; s < stream_count; ++s)
    {
      uint32_t *w = &p[3 + 4 * s];
      w[0] = uint32_t(streams[s].address);
      w[1] = uint32_t(streams[s].address >> 32);
      w[2] = streams[s].stride;
      w[3] = streams[s].endian;
    }

    for (uint32_t e = 0; e < element_count; ++e)
    {
      const VdElement &x = elements[e];
      uint32_t *w = &p[3 + 4 * stream_count + 4 * e];
      w[0] = (x.stream & 255u) | (x.format & 63u) << 8 | uint32_t(x.is_signed) << 16 | uint32_t(x.normalized) << 17 | uint32_t(x.no_zero) << 18 | uint32_t(x.as_uint) << 19;
      w[1] = x.offset;
      w[2] = uint32_t(x.exp_adjust);
      w[3] = 0;

      for (uint32_t i = 0; i < 4; ++i)
        w[3] |= uint32_t(x.sel[i] & 15u) << (4 * i);
    }

    return p;
  }

  void Compare(const uint8_t *cpu, const uint8_t *gpu, size_t bytes, uint32_t endian, Comparison *c)
  {
    for (size_t i = 0; i + 4 <= bytes; i += 4)
    {
      uint32_t a, b;
      std::memcpy(&a, cpu + i, 4);
      std::memcpy(&b, gpu + i, 4);
      ++c->words;

      if (a == b)
      {
        ++c->exact;
        continue;
      }

      const float fa = cpu_shader::AsFloat(cpu_shader::Swap32(a, endian)), fb = cpu_shader::AsFloat(cpu_shader::Swap32(b, endian));
      const double diff = std::fabs(double(fa) - double(fb));
      const double scale = std::max({1.0, std::fabs(double(fa)), std::fabs(double(fb))});
      const bool both_nan = std::isnan(fa) && std::isnan(fb);

      if (both_nan || (fa == fb) || diff <= 1e-4 * scale)
      {
        ++c->close;
      }
      else
      {
        ++c->mismatched;

        if (!c->has_first)
        {
          c->has_first = true;
          c->first_word = uint32_t(i / 4);
          c->first_cpu = fa;
          c->first_gpu = fb;
        }
      }

      if (!both_nan && std::isfinite(diff))
      {
        c->max_abs = std::max(c->max_abs, diff);
        c->max_rel = std::max(c->max_rel, diff / std::max({1e-6, std::fabs(double(fa)), std::fabs(double(fb))}));
      }
    }
  }
}
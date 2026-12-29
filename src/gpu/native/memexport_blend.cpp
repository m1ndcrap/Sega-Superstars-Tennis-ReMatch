#include "gpu/native/memexport_blend.h"

#include "gpu/native/cpu_shader.h"
#include "gpu/native/cpu_shader_values.h"
#include "gpu/native/memexport_gpu.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

namespace sst::native::memexport_blend
{
  using cpu_shader::AsFloat;
  using cpu_shader::AsUint;

  namespace
  {
    // Programs as BuildProgram lists them (6 words an instruction). Fetches: the slot, stride and offset are the declaration's, so read from the program instead
    constexpr uint32_t kFetchSlotMask = 127u << 13;

    constexpr uint32_t kFour[][6] = {
        {0x020BE041, 0x0060F000},                                                 // r0._xyz = base (swizzles: halves come out in pairs, swapped)
        {0x020BE051, 0x00EC1100},                                                 // r4 = target 1
        {0x020BE051, 0x00EC10C0},                                                 // r3 = target 2
        {0x020BE051, 0x00EC1080},                                                 // r2 = target 3
        {0x020BE041, 0x00EC1040},                                                 // r1 = target 4
        {0x0098AA02, 0x00000010, 0x0E400100, 0x0E400100, 0x0A4000FF, 0x00000000}, // r0.x = index * 3
        {0x003AF202, 0x0000000E, 0x09000904, 0x00000001, 0x0E500100, 0x00000002}, // + target 1 * c1.x
        {0x003AF202, 0x0000000E, 0x06000703, 0x00000002, 0x0B500100, 0x00000012}, // + target 2 * c2.x
        {0x003AF202, 0x0000000E, 0x01A00502, 0x00000003, 0x07A00100, 0x00000016}, // + target 3 * c3.x
        {0x003AF202, 0x0000000E, 0x04A00301, 0x00000004, 0x0B500100, 0x00000012}, // + target 4 * c4.x
        {0x003AF212, 0x0020000F, 0x00000100, 0x004000FF, 0x0E400000, 0x00000000}, // address = c0 + r0.x
        {0x0018B212, 0x0021000F, 0x0AA00100, 0x0AA00100, 0x0E400100, 0x00000002}, // x, y, z
        {0x0018B212, 0x0022000F, 0x0FF00100, 0x0FF00100, 0x0E400100, 0x00000002},
        {0x0018B212, 0x0023000F, 0x05500100, 0x05500100, 0x0E400100, 0x00000002},
        {0x00197212, 0x003E000F, 0x00030180, 0x000000FF, 0x0E400100, 0x00000002}, // (position: nothing is drawn)
    };

    constexpr uint32_t kOne[][6] = {
        {0x020BE041, 0x0060F000},
        {0x020BE051, 0x00EC1040}, // r1 = target 1
        {0x0098AA02, 0x00000010, 0x0E400100, 0x0E400100, 0x0A4000FF, 0x00000000},
        {0x003AF202, 0x0000000E, 0x09000301, 0x00000001, 0x0E500100, 0x00000002},
        {0x003AF212, 0x0020000F, 0x00000100, 0x004000FF, 0x0E400000, 0x00000000},
        {0x0018B212, 0x0021000F, 0x05500100, 0x05500100, 0x0E400100, 0x00000002},
        {0x0018B212, 0x0022000F, 0x0AA00100, 0x0AA00100, 0x0E400100, 0x00000002},
        {0x0018B212, 0x0023000F, 0x0FF00100, 0x0FF00100, 0x0E400100, 0x00000002},
        {0x00197212, 0x003E000F, 0x00030180, 0x000000FF, 0x0E400100, 0x00000002},
    };

    // `address`: the instruction exporting the stream address; the three after it are the data
    bool Match(const std::vector<uint32_t> &instr, const std::vector<uint32_t> &allocs, const uint32_t (*want)[6], uint32_t n, uint32_t targets, Shader &s)
    {
      if (instr.size() != size_t(n) * 8)
        return false;

      const uint32_t address = n - 5;

      for (uint32_t a : allocs) // An alloc ends an export
        if (a > address && a < address + 4)
          return false;

      for (uint32_t i = 0; i < n; ++i)
      {
        const uint32_t *w = &instr[size_t(i) * 8];

        if (i <= targets)
        {
          if ((w[0] & ~kFetchSlotMask) != (want[i][0] & ~kFetchSlotMask) || w[1] != want[i][1] || w[4])
            return false;

          const bool mini = (w[0] >> 4) & 1;

          if (i == 0)
            s.slot = (w[0] >> 13) & 127, s.stride = w[2];
          else if (!mini && (((w[0] >> 13) & 127) != s.slot || w[2] != s.stride))
            return false;

          s.offsets[i] = int32_t(w[3]);

          if (s.offsets[i] < 0 || s.offsets[i] > 256)
            return false;
        }
        else if (std::memcmp(w, want[i], 24))
        {
          return false;
        }
      }

      if (s.slot >= 96 || !s.stride || s.stride > 255)
        return false;

      s.targets = targets;
      return true;
    }

    Shader Look(const uint32_t *ucode, uint32_t dwords)
    {
      memexport_gpu::Program p;
      Shader s;

      if (dwords > 1024 || !memexport_gpu::BuildProgram(ucode, dwords, &p))
        return {};

      // Straight-line code only, up to the first end
      std::vector<uint32_t> instr, allocs;
      bool ended = false;

      for (size_t c = 0; c + 4 <= p.cf.size() && !ended; c += 4)
      {
        const uint32_t *cf = &p.cf[c];

        if (cf[0] == 1)
        {
          if (cf[3] & ~1u)
            return {};

          instr.insert(instr.end(), p.instr.begin() + size_t(cf[1]) * 8, p.instr.begin() + size_t(cf[1] + cf[2]) * 8);
          ended = cf[3] & 1;
        }
        else if (cf[0] == 7)
        {
          allocs.push_back(uint32_t(instr.size() / 8));
        }
        else if (cf[0])
        {
          return {};
        }
      }

      if (ended && (Match(instr, allocs, kFour, uint32_t(std::size(kFour)), 4, s) || (s = {}, Match(instr, allocs, kOne, uint32_t(std::size(kOne)), 1, s))))
        return s;

      return {};
    }

    // One vertex, any platform
    void One(const Run &r, uint32_t index, uint8_t *out)
    {
      const uint8_t *v = r.in + size_t(index) * r.stride;

      auto load = [&](uint32_t at, uint32_t c)
      {
        uint16_t h;
        std::memcpy(&h, v + at + 2 * c, 2);
        return AsFloat(cpu_shader::HalfToFloatBits(__builtin_bswap16(h)));
      };

      for (uint32_t c = 0; c < 3; ++c)
      {
        float p = load(r.base, c);

        for (uint32_t t = 0; t < r.count; ++t)
        {
          const volatile float term = load(r.target[t], c) * r.weight[t]; // (volatile: never fused with the add)
          p = p + term;
        }

        const uint32_t bits = __builtin_bswap32(AsUint(p + 0.0f)); // (-0 -> 0, as 0 * x = +0 leaves it)
        std::memcpy(out + 4 * c, &bits, 4);
      }
    }

#if defined(__aarch64__)
    // Halves the console can hold and IEEE can't gather in 'odd'; the caller does those with one
    template <uint32_t kTargets>
    uint16x4_t Vectors(const Run &r, const uint32_t *indices, uint32_t count, uint8_t *out)
    {
      const uint16x4_t exponent = vdup_n_u16(0x7C00);
      const float32x4_t zero = vdupq_n_f32(0.0f);
      uint16x4_t odd = vdup_n_u16(0);

      auto load = [&](const uint8_t *p)
      {
        const uint16x4_t h = vreinterpret_u16_u8(vrev16_u8(vld1_u8(p)));
        odd = vorr_u16(odd, vceq_u16(vand_u16(h, exponent), exponent));
        return vcvt_f32_f16(vreinterpret_f16_u16(h));
      };

      for (uint32_t i = 0; i < count; ++i)
      {
        const uint8_t *v = r.in + size_t(indices[i]) * r.stride;
        __builtin_prefetch(v + 256);
        float32x4_t p = load(v + r.base);

        if constexpr (kTargets > 0)
          p = vaddq_f32(p, vmulq_n_f32(load(v + r.target[0]), r.weight[0]));

        if constexpr (kTargets > 1)
          p = vaddq_f32(p, vmulq_n_f32(load(v + r.target[1]), r.weight[1]));

        if constexpr (kTargets > 2)
          p = vaddq_f32(p, vmulq_n_f32(load(v + r.target[2]), r.weight[2]));

        if constexpr (kTargets > 3)
          p = vaddq_f32(p, vmulq_n_f32(load(v + r.target[3]), r.weight[3]));

        const uint8x16_t b = vrev32q_u8(vreinterpretq_u8_f32(vaddq_f32(p, zero)));
        uint8_t *const o = out + 12 * size_t(indices[i]);
        vst1_u8(o, vget_low_u8(b));
        vst1q_lane_u32(reinterpret_cast<uint32_t *>(o + 8), vreinterpretq_u32_u8(b), 2);
      }

      return odd;
    }
#endif
  }

  const Shader &Recognise(const uint32_t *ucode, uint32_t dwords)
  {
    struct Seen
    {
      std::vector<uint32_t> ucode;
      Shader shader;
    };

    thread_local Seen seen[4];
    thread_local uint32_t next = 0;

    for (const Seen &s : seen)
    {
      if (s.ucode.size() == dwords && dwords && !std::memcmp(s.ucode.data(), ucode, size_t(dwords) * 4))
        return s.shader;
    }

    Seen &s = seen[next++ & 3];
    s.ucode.assign(ucode, ucode + dwords);
    s.shader = Look(ucode, dwords);
    return s.shader;
  }

  bool Prepare(const Shader &shader, const VsConstants &c, const uint8_t *membase, const uint32_t *indices, uint32_t count, Run &run)
  {
    if (!shader.targets || !count || (c.override_data && c.override_slot == shader.slot))
      return false;

    const uint32_t *literal = reinterpret_cast<const uint32_t *>(c.float_constants + 4 * 255);
    uint32_t stream[4], want[4] = {0, 0x3F800000u, 0x40400000u, 0}; // c255 = (0, 1, 3, -)
    std::memcpy(stream, c.float_constants, 16);

    if (std::memcmp(literal, want, 12))
      return false;

    // The stream: 32-bit floats, 8-in-32
    if ((stream[0] >> 30) != 1 || stream[1] != 0x4B000000u || (stream[2] >> 23) != 0x96 || (stream[3] >> 23) != 0x96 || ((stream[2] >> 8) & 0x3F) != 36 || (stream[2] & 7) != 2 || ((stream[2] >> 19) & 1))
      return false;

    uint32_t last = 0;

    for (uint32_t i = 0; i < count; ++i)
      last = std::max(last, indices[i]);

    run.last = last;
    run.out_begin = stream[0] << 2;
    run.out_count = stream[3] & 0x7FFFFFu;

    if (last >= (1u << 21) || 3 * last + 2 >= run.out_count || uint64_t(run.out_begin) + 12 * (uint64_t(last) + 1) > cpu_shader::kGuestPhysicalSize)
      return false;

    // The vertices
    const uint32_t fc0 = c.fetch_constants[2 * shader.slot], fc1 = c.fetch_constants[2 * shader.slot + 1];

    if ((fc0 & 3) != 3 || (fc1 & 3) != 2)
      return false;

    const uint32_t begin = fc0 & 0x1FFFFFFCu;
    const uint64_t end = std::min<uint64_t>(uint64_t(begin) + (fc1 & 0x03FFFFFCu), cpu_shader::kGuestPhysicalSize);
    run.stride = shader.stride * 4;
    run.in = membase + begin;
    run.base = uint32_t(shader.offsets[0]) * 4;
    run.count = 0;

    for (uint32_t t = 0; t <= shader.targets; ++t)
    {
      if (uint64_t(begin) + uint64_t(last) * run.stride + uint64_t(shader.offsets[t]) * 4 + 8 > end)
        return false;
    }

    // (its own output as input: batch by batch, as the interpreter does it)
    if (run.out_begin < end && uint64_t(run.out_begin) + 12 * (uint64_t(last) + 1) > begin)
      return false;

    for (uint32_t t = 0; t < shader.targets; ++t)
    {
      const float w = cpu_shader::FlushDenormal(c.float_constants[4 * (t + 1)]);

      if (w == 0.0f)
        continue;

      // Within these no product or sum can be a denormal, so nothing has to be flushed on the way
      if (!(std::fabs(w) >= 0x1p-60f && std::fabs(w) <= 0x1p60f))
        return false;

      run.target[run.count] = uint32_t(shader.offsets[t + 1]) * 4;
      run.weight[run.count++] = w;
    }

    return true;
  }

  void Blend(const Run &run, const uint32_t *indices, uint32_t count, uint8_t *out)
  {
#if defined(__aarch64__)
    constexpr uint32_t kBlock = 256;

    for (uint32_t i = 0; i < count; i += kBlock)
    {
      const uint32_t n = std::min(kBlock, count - i);
      uint16x4_t odd;

      switch (run.count)
      {
      case 0:
        odd = Vectors<0>(run, indices + i, n, out);
        break;
      case 1:
        odd = Vectors<1>(run, indices + i, n, out);
        break;
      case 2:
        odd = Vectors<2>(run, indices + i, n, out);
        break;
      case 3:
        odd = Vectors<3>(run, indices + i, n, out);
        break;
      default:
        odd = Vectors<4>(run, indices + i, n, out);
        break;
      }

      if (vget_lane_u64(vreinterpret_u64_u16(odd), 0))
        for (uint32_t k = 0; k < n; ++k)
          One(run, indices[i + k], out + 12 * size_t(indices[i + k]));
    }
#else
    for (uint32_t i = 0; i < count; ++i)
      One(run, indices[i], out + 12 * size_t(indices[i]));
#endif
  }
}
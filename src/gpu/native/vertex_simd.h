// ARM64 NEON vertex decoding, matching DecodeElement for supported formats.

#pragma once

#include "gpu/native/vertex_format.h"

#if defined(__aarch64__)
#define SST_VERTEX_SIMD 1
#include <arm_neon.h>

#include <cstring>

namespace sst::native::vertex_simd
{
  enum class Kind : uint8_t
  {
    kFloat1,
    kFloat2,
    kFloat3,
    kFloat4,
    kHalf2,
    kHalf4,
    kPacked, // 8_8_8_8, 2_10_10_10
  };

  struct Element
  {
    uint8x16_t select;   // Byte selection and ordering
    uint32x4_t constant; // Swizzle constants
    int32x4_t shift_up;  // Align packed components to bit 31
    int32x4_t shift_down;
    float32x4_t divide, add, floor;
    uint8x8_t order; // Half-float byte order
    uint32_t offset;
    Kind kind;
    bool swap, is_signed, to_uint;
  };

  // Returns false for formats requiring DecodeElement.
  inline bool Make(const FetchElement &f, uint32_t endian, Element &e)
  {
    if (f.exp_adjust || (endian != 0 && endian != 2))
      return false;

    int components = 4;

    switch (f.format)
    {
    case 36:
      e.kind = Kind::kFloat1;
      components = 1;
      break;

    case 37:
      e.kind = Kind::kFloat2;
      components = 2;
      break;

    case 57:
      e.kind = Kind::kFloat3;
      components = 3;
      break;

    case 38:
      e.kind = Kind::kFloat4;
      break;

    case 31:
      e.kind = Kind::kHalf2;
      components = 2;
      break;

    case 32:
      e.kind = Kind::kHalf4;
      break;

    case 6:
    case 7:
      e.kind = Kind::kPacked;
      break;

    default:
      return false;
    }

    const bool is_float = e.kind <= Kind::kFloat4;
    e.swap = endian == 2;
    e.is_signed = f.is_signed;
    e.to_uint = f.out == FetchElement::Out::kUint;
    e.offset = f.offset;

    uint8_t select[16];
    uint32_t constant[4];

    for (int i = 0; i < 4; ++i)
    {
      const int s = f.sel[i];
      constant[i] = s == 5 ? 0x3F800000u : 0u;

      for (int b = 0; b < 4; ++b)
        select[4 * i + b] = s < components ? uint8_t(4 * s + (is_float && e.swap ? 3 - b : b)) : uint8_t(0xFF); // Out of range returns zero
    }

    e.select = vld1q_u8(select);
    e.constant = vld1q_u32(constant);

    const uint8_t swapped[8] = {3, 2, 1, 0, 7, 6, 5, 4}, plain[8] = {0, 1, 2, 3, 4, 5, 6, 7};
    e.order = vld1_u8(e.swap ? swapped : plain);

    if (e.kind == Kind::kPacked)
    {
      const int width[4] = {f.format == 6 ? 8 : 10, f.format == 6 ? 8 : 10, f.format == 6 ? 8 : 10, f.format == 6 ? 8 : 2};
      int32_t up[4], down[4];
      float divide[4], add[4], floor[4];

      for (int i = 0, at = 0; i < 4; at += width[i++])
      {
        up[i] = 32 - width[i] - at;
        down[i] = width[i] - 32;
        const float range = float((1u << (f.is_signed ? width[i] - 1 : width[i])) - 1);
        const bool half = f.is_signed && f.normalized && f.no_zero;
        divide[i] = f.normalized ? range + (half ? 0.5f : 0.0f) : 1.0f;
        add[i] = half ? 0.5f : 0.0f;
        floor[i] = f.is_signed && f.normalized && !f.no_zero ? -1.0f : -1e9f;
      }

      e.shift_up = vld1q_s32(up);
      e.shift_down = vld1q_s32(down);
      e.divide = vld1q_f32(divide);
      e.add = vld1q_f32(add);
      e.floor = vld1q_f32(floor);
    }

    return true;
  }

  // Decode without reading beyond the element.
  inline void Decode(const Element &e, const uint8_t *vertex, uint32_t *out)
  {
    const uint8_t *p = vertex + e.offset;
    uint8x16_t c;

    switch (e.kind)
    {
    case Kind::kFloat1:
    {
      uint32_t w;
      std::memcpy(&w, p, 4);
      c = vreinterpretq_u8_u32(vsetq_lane_u32(w, vdupq_n_u32(0), 0));
      break;
    }

    case Kind::kFloat2:
      c = vcombine_u8(vld1_u8(p), vdup_n_u8(0));
      break;

    case Kind::kFloat3:
    {
      uint32_t w;
      std::memcpy(&w, p + 8, 4);
      c = vcombine_u8(vld1_u8(p), vreinterpret_u8_u32(vset_lane_u32(w, vdup_n_u32(0), 0)));
      break;
    }

    case Kind::kFloat4:
      c = vld1q_u8(p);
      break;

    case Kind::kHalf2:
    case Kind::kHalf4:
    {
      uint8x8_t raw;

      if (e.kind == Kind::kHalf4)
      {
        raw = vld1_u8(p);
      }
      else
      {
        uint32_t w;
        std::memcpy(&w, p, 4);
        raw = vreinterpret_u8_u32(vset_lane_u32(w, vdup_n_u32(0), 0));
      }

      // Xenos half-floats treat exponent 31 as finite.
      const uint32x4_t h = vmovl_u16(vreinterpret_u16_u8(vtbl1_u8(raw, e.order)));
      const uint32x4_t magnitude = vandq_u32(h, vdupq_n_u32(0x7FFF));
      const uint32x4_t normal = vaddq_u32(vshlq_n_u32(magnitude, 13), vdupq_n_u32(112u << 23));
      const uint32x4_t small = vreinterpretq_u32_f32(vmulq_n_f32(vcvtq_f32_u32(magnitude), 0x1p-24f));
      const uint32x4_t bits = vbslq_u32(vcltq_u32(magnitude, vdupq_n_u32(0x400)), small, normal);
      c = vreinterpretq_u8_u32(vorrq_u32(bits, vshlq_n_u32(vandq_u32(h, vdupq_n_u32(0x8000)), 16)));
      break;
    }

    default:
    {
      uint32_t w;
      std::memcpy(&w, p, 4);
      const uint32x4_t top = vshlq_u32(vdupq_n_u32(e.swap ? __builtin_bswap32(w) : w), e.shift_up);
      const float32x4_t v = e.is_signed ? vcvtq_f32_s32(vshlq_s32(vreinterpretq_s32_u32(top), e.shift_down)) : vcvtq_f32_u32(vshlq_u32(top, e.shift_down));
      c = vreinterpretq_u8_f32(vmaxq_f32(vdivq_f32(vaddq_f32(v, e.add), e.divide), e.floor));
      break;
    }
    }

    uint32x4_t r = vorrq_u32(vreinterpretq_u32_u8(vqtbl1q_u8(c, e.select)), e.constant);

    if (e.to_uint) // Clamp negative values to zero
    {
      const float32x4_t v = vreinterpretq_f32_u32(r);
      r = vandq_u32(vcvtq_u32_f32(vaddq_f32(v, vdupq_n_f32(0.5f))), vcgtq_f32(v, vdupq_n_f32(0.0f)));
    }

    vst1q_u32(out, r);
  }
}
#endif
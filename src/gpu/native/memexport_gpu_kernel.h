// GPU memory-export kernel: cpu_shader.cpp semantics, one thread per vertex, CPU-decoded program (MxProgram). Shared body for MSL and HLSL.
// Use the common MSL/C++ subset for offline fuzzing against cpu_shader.cpp: no vector types, swizzles, Metal keywords as names, or unwrapped Metal built-ins.

#pragma once

namespace sst::native::memexport_gpu
{
  inline constexpr const char *kKernelMslPrelude = R"MSL(
#include <metal_stdlib>
using namespace metal;
#define DEV device
#define TH thread
#define F_BITS(u) as_type<float>(uint(u))
#define U_BITS(f) as_type<uint>(float(f))
#define F_FLOOR(x) floor(x)
#define F_TRUNC(x) trunc(x)
#define F_EXP2(x) precise::exp2(x)
#define F_LOG2(x) precise::log2(x)
#define F_SQRT(x) precise::sqrt(x)
#define F_SIN(x) precise::sin(x)
#define F_COS(x) precise::cos(x)
#define F_ISFINITE(x) isfinite(x)
#define F_LDEXP1(e) ldexp(1.0f, int(e))
#define FLT_MAX_V 3.402823466e+38f
#define MX_PTR(a) reinterpret_cast<device const uchar *>(a)
#define MX_REF(T) thread T &
#define MX_ARR(T, n, d) thread T (&n)d
#define MX_PARAMS device const uint *
#define MX_CADDR device const uchar *
#define MX_WADDR device uchar *
#define MX_PP(p, i) ((p)[i])
#define MX_P(j, i) ((j).p[i])
#define MX_LD32(a) (*(device const uint *)(a))
#define MX_ST32(b, i, v) (((device uint *)(b))[i] = (v))
)MSL";

  // HLSL shared body: inout references (no aliasing), backend-specific memory macros.
  inline constexpr const char *kKernelHlslPrelude = R"MSL(
#define ulong uint64_t
#define MX_REF(T) inout T
#define MX_ARR(T, n, d) inout T n d
#define F_BITS(u) asfloat(uint(u))
#define U_BITS(f) asuint(float(f))
#define F_FLOOR(x) floor(x)
#define F_TRUNC(x) trunc(x)
#define F_EXP2(x) exp2(x)
#define F_LOG2(x) log2(x)
#define F_SQRT(x) sqrt(x)
#define F_SIN(x) sin(x)
#define F_COS(x) cos(x)
#define F_ISFINITE(x) isfinite(x)
#define F_LDEXP1(e) ldexp(1.0f, float(int(e)))
#define FLT_MAX_V 3.402823466e+38f
#define MX_PTR(a) (a)
)MSL";

  // Vulkan: device addresses in push constants, ordered by Dispatch buffer index.
  inline constexpr const char *kKernelSpirvPrelude = R"MSL(
#define MX_PARAMS uint64_t
#define MX_CADDR uint64_t
#define MX_WADDR uint64_t
#define MX_PP(p, i) vk::RawBufferLoad<uint>((p) + uint64_t(4u * uint(i)), 4)
#define MX_P(j, i) MX_PP((j).p, i)
#define MX_LD32(a) vk::RawBufferLoad<uint>((a), 4)
#define MX_ST32(b, i, v) vk::RawBufferStore<uint>((b) + uint64_t(4u * uint(i)), (v), 4)
struct MxPush
{
  uint64_t b[4];
};
[[vk::push_constant]] MxPush g_push;
)MSL";

  // D3D12: root views for params, output and stats; other addresses encode descriptor slot (high word, bit 31 writable) and offset (low word). See gfx::Device::ShaderAddress.
  inline constexpr const char *kKernelDxilPrelude = R"MSL(
ByteAddressBuffer g_params : register(t0);
RWByteAddressBuffer g_output : register(u0);
RWByteAddressBuffer g_stats : register(u1);
ByteAddressBuffer g_in[] : register(t0, space1);
RWByteAddressBuffer g_rw[] : register(u0, space1);
uint MxLoad(uint64_t a)
{
  const uint table = uint(a >> 32);
  if ((table & 0x80000000u) != 0u)
    return g_rw[NonUniformResourceIndex(table & 0x7FFFFFFFu)].Load(uint(a));
  return g_in[NonUniformResourceIndex(table)].Load(uint(a));
}
#define MX_PARAMS uint
#define MX_CADDR uint64_t
#define MX_WADDR uint
#define MX_PP(p, i) g_params.Load(4u * uint(i))
#define MX_P(j, i) MX_PP(0u, i)
#define MX_LD32(a) MxLoad(a)
#define MX_ST32(b, i, v) g_output.Store((b) + 4u * uint(i), (v))
)MSL";

  // Shared kernel body (MSL / C++ / HLSL)
  // Split literals to stay within MSVC's 16 KB limit.
  inline constexpr const char *kKernelBody = R"MSL(
// BuildProgram header: 0 CF count, 1 instruction count, 2 vertices, 3 output begin, 4 output size, 5 constants, 6 bools, 7 loops, 8 fetch constants, 9 slots (96 x {addr lo, addr hi, phys begin, size}), 10 CF, 11 instructions, 12 indices.
// CF (4 words): op (0 nop, 1 exec, 2 loop start, 3 loop end, 4 call, 5 return, 6 jump, 7 alloc, 9 stop). Exec: first, count, flags (bit 0 end, 1-2 condition type none/bool/pred, 3 condition, 4 malformed after, 8-15 bool address).
// CF loop start: skip address, ID, repeat; loop end: address, predicated break, condition. Call/jump: address, unused, flags (0 unconditional, 1 predicated, 2 condition, 8-15 bool address).
// Instruction (8 words), w0: bits 0-1 kind (1 vfetch, 2 ALU, 3 other fetch), 2 predicated, 3 condition.
// ALU w0: 4 export, 5 vector clamp, 6 scalar clamp, 7 vector state change, 8-13 scalar op, 14-18 vector op, 19-21 vector operands, 22-23 scalar operand count, 24 two-component scalar operand, 25 a0-relative constants.
// ALU w1: 0-3 vector mask, 4-7 scalar mask, 8-11 const 0 mask, 12-15 const 1 mask, 16-21 vector dest, 22 relative, 23-28 scalar dest, 29 relative.
// ALU w2-w4 (src1-3): 0-7 reg, 8 temp, 9-14 temp reg, 15 relative, 16 abs, 17 negate, 18 constant addressed, 20-27 swizzle. w5: scalar-constant temp reg.
// Vfetch w0: 4 mini, 5 rounded index, 6 signed, 7 normalized, 8 no zero, 9 src relative, 10 dest relative, 11-12 src component, 13-19 slot, 20-25 format. w1: 0-5 src, 6-11 dest, 12-23 dest swizzle; w2 stride (dwords), w3 offset, w4 exp adjust.
// Other fetch: w0 bit 10 dest relative; w1 bits 6-11 dest, 12-23 dest swizzle.
// Stats: 0 elements, 1 bad address, 2 out of range, 3 bad format, 4 fetch OOB, 5 malformed, 6 vertices, 7 outside output window, 8 CPU-only formats (packed/half).

// 64 temps for generic kernels; specialised kernels use only needed registers.
#ifndef MX_TEMPS
#define MX_TEMPS 64
#endif
#ifndef MX_TEMP_DECL
#define MX_TEMP_DECL float t[MX_TEMPS][4]
#endif

#define STAT_ADD(job, i, n) ((job).counts[i] += uint(n))

// Avoid dynamic indexing of small register arrays (Intel Gen9 D3D12/Vulkan compiler bug).
// Fixed four-iteration loops allow constant-index unrolling.
inline float MxAt4f(MX_ARR(float, a, [4]), uint i)
{
  return i == 0u ? a[0] : (i == 1u ? a[1] : (i == 2u ? a[2] : a[3]));
}

inline uint MxAt4u(MX_ARR(uint, a, [4]), uint i)
{
  return i == 0u ? a[0] : (i == 1u ? a[1] : (i == 2u ? a[2] : a[3]));
}

struct MxJob
{
  MX_PARAMS p;
  MX_CADDR src_data;
  MX_WADDR dst_data;
  uint counts[9]; // Per-thread counters, reduced per SIMD group to avoid per-element atomics.
};

struct MxLoop
{
  uint count;
  int start;
  int step;
};

struct MxState
{
  MX_TEMP_DECL;
  float ps;
  int a0;
  bool pred;
  uint loop_depth;
  MxLoop loops[4];
  uint iters[4];
  uint call_depth;
  uint call_ret[4];
  uint vaddr; // Last full fetch element address (dwords)
  uint full_slot;
  uint eA[4];
  bool eA_valid;
  float eM[5][4];
  uint written;
};

inline float MxFlush(float v)
{
  const uint b = U_BITS(v);
  return F_BITS(b & ((b & 0x7F800000u) != 0u ? 0xFFFFFFFFu : 0x80000000u));
}

inline float MxMul(float a, float b)
{
  return (a != 0.0f && b != 0.0f) ? a * b : 0.0f;
}

// Saturate to [0, 1]; NaN and -0 become +0.
inline float MxSat(float v)
{
  return v > 0.0f ? (v < 1.0f ? v : 1.0f) : 0.0f;
}

// Dynamic indexing of small state arrays without dynamic array reads.
inline uint MxLoopCount(MX_REF(MxState) s, uint d)
{
  return d == 0u ? s.loops[0].count : (d == 1u ? s.loops[1].count : (d == 2u ? s.loops[2].count : s.loops[3].count));
}

inline int MxLoopStart(MX_REF(MxState) s, uint d)
{
  return d == 0u ? s.loops[0].start : (d == 1u ? s.loops[1].start : (d == 2u ? s.loops[2].start : s.loops[3].start));
}

inline int MxLoopStep(MX_REF(MxState) s, uint d)
{
  return d == 0u ? s.loops[0].step : (d == 1u ? s.loops[1].step : (d == 2u ? s.loops[2].step : s.loops[3].step));
}

inline void MxEmRow(MX_REF(MxState) s, uint k, MX_ARR(float, row, [4]))
{
  for (uint c = 0u; c < 4u; ++c)
    row[c] = k == 0u ? s.eM[0][c] : (k == 1u ? s.eM[1][c] : (k == 2u ? s.eM[2][c] : (k == 3u ? s.eM[3][c] : s.eM[4][c])));
}

inline int MxLoopAddress(MX_REF(MxState) s)
{
  if (s.loop_depth == 0u)
    return 0;
  const uint d = s.loop_depth - 1u;
  const int v = int(MxAt4u(s.iters, d)) * MxLoopStep(s, d) + MxLoopStart(s, d);
  return v < -256 ? -256 : (v > 256 ? 256 : v);
}

inline uint MxTemp(MX_REF(MxState) s, uint addr, bool rel)
{
  return uint(int(addr) + (rel ? MxLoopAddress(s) : 0)) & 63u;
}

inline bool MxBool(MX_REF(MxJob) j, uint addr)
{
  return ((MX_P(j, MX_P(j, 6) + ((addr >> 5) & 7u)) >> (addr & 31u)) & 1u) != 0u;
}

inline float MxConst(MX_REF(MxJob) j, int index, uint comp)
{
  return (index < 0 || index >= 256) ? 0.0f : F_BITS(MX_P(j, MX_P(j, 5) + 4u * uint(index) + comp));
}

// Endian modes: 1 swap bytes within halves, 2 reverse bytes, 3 swap halves. Masks avoid Intel Gen9 dynamic-branch bugs.
inline uint MxSwap(uint v, uint endian)
{
  const uint bytes = 0u - uint(endian == 1u || endian == 2u), halves = 0u - uint(endian == 2u || endian == 3u);
  const uint a = (v & ~bytes) | ((((v & 0x00FF00FFu) << 8) | ((v >> 8) & 0x00FF00FFu)) & bytes);
  return (a & ~halves) | (((a << 16) | (a >> 16)) & halves);
}

// Xbox 360 half to float bits (no Inf/NaN), as HalfToFloatBits.
inline uint MxHalf(uint h)
{
  const uint sign = (h & 0x8000u) << 16, a = h & 0x7FFFu;
  if (a >= 0x400u)
    return sign | ((a << 13) + (112u << 23));
  return sign | U_BITS(float(int(a)) * 5.9604644775390625e-8f);
}

// Read source operand with the selected component already swizzled.
inline float MxSrc(MX_REF(MxJob) j, MX_REF(MxState) s, uint w0, uint word, uint comp, bool scalar_const_op)
{
  const uint reg = word & 0xFFu;
  const uint neg = ((word >> 17) & 1u) << 31;
  if (!scalar_const_op && ((word >> 8) & 1u) != 0u)
  {
    const uint t = MxTemp(s, (word >> 9) & 63u, ((word >> 15) & 1u) != 0u);
    const uint abs_mask = ((word >> 16) & 1u) != 0u ? 0x7FFFFFFFu : 0xFFFFFFFFu;
    return F_BITS((U_BITS(s.t[t][comp]) & abs_mask) ^ neg);
  }
  const bool addressed = ((word >> 18) & 1u) != 0u;
  int index = int(reg);
  if (addressed)
    index += ((w0 >> 25) & 1u) != 0u ? s.a0 : MxLoopAddress(s);
  return F_BITS(U_BITS(MxFlush(MxConst(j, index, comp))) ^ neg);
}

inline uint MxSwz(uint word, uint i)
{
  return (word >> (20u + 2u * i)) & 3u;
}

// VectorOp equivalent; true replicates r[0].
)MSL"
                                             R"MSL(
inline bool MxVector(uint op, MX_ARR(float, o, [3][4]), MX_ARR(float, r, [4]), MX_REF(MxState) s)
{
  switch (op)
  {
  case 0u:
    for (int i = 0; i < 4; ++i)
      r[i] = o[0][i] + o[1][i];
    return false;
  case 1u:
    for (int i = 0; i < 4; ++i)
      r[i] = MxMul(o[0][i], o[1][i]);
    return false;
  case 2u:
    for (int i = 0; i < 4; ++i)
      r[i] = o[0][i] >= o[1][i] ? o[0][i] : o[1][i];
    return false;
  case 3u:
    for (int i = 0; i < 4; ++i)
      r[i] = o[0][i] < o[1][i] ? o[0][i] : o[1][i];
    return false;
  case 4u:
    for (int i = 0; i < 4; ++i)
      r[i] = o[0][i] == o[1][i] ? 1.0f : 0.0f;
    return false;
  case 5u:
    for (int i = 0; i < 4; ++i)
      r[i] = o[0][i] > o[1][i] ? 1.0f : 0.0f;
    return false;
  case 6u:
    for (int i = 0; i < 4; ++i)
      r[i] = o[0][i] >= o[1][i] ? 1.0f : 0.0f;
    return false;
  case 7u:
    for (int i = 0; i < 4; ++i)
      r[i] = o[0][i] != o[1][i] ? 1.0f : 0.0f;
    return false;
  case 8u:
    for (int i = 0; i < 4; ++i)
      r[i] = o[0][i] - F_FLOOR(o[0][i]);
    return false;
  case 9u:
    for (int i = 0; i < 4; ++i)
      r[i] = F_TRUNC(o[0][i]);
    return false;
  case 10u:
    for (int i = 0; i < 4; ++i)
      r[i] = F_FLOOR(o[0][i]);
    return false;
  case 11u:
    for (int i = 0; i < 4; ++i)
      r[i] = MxMul(o[0][i], o[1][i]) + o[2][i];
    return false;
  case 12u:
    for (int i = 0; i < 4; ++i)
      r[i] = o[0][i] == 0.0f ? o[1][i] : o[2][i];
    return false;
  case 13u:
    for (int i = 0; i < 4; ++i)
      r[i] = o[0][i] >= 0.0f ? o[1][i] : o[2][i];
    return false;
  case 14u:
    for (int i = 0; i < 4; ++i)
      r[i] = o[0][i] > 0.0f ? o[1][i] : o[2][i];
    return false;
  case 15u:
    r[0] = 0.0f;
    for (int i = 0; i < 4; ++i)
      r[0] += MxMul(o[0][i], o[1][i]);
    return true;
  case 16u:
    r[0] = 0.0f;
    for (int i = 0; i < 3; ++i)
      r[0] += MxMul(o[0][i], o[1][i]);
    return true;
  case 17u:
    r[0] = MxMul(o[0][0], o[1][0]) + MxMul(o[0][1], o[1][1]) + o[2][0];
    return true;
  case 18u:
  {
    const float x = o[0][2], y = o[0][3], z = o[0][0];
    const float ax = x < 0.0f ? -x : x, ay = y < 0.0f ? -y : y, az = z < 0.0f ? -z : z;
    if (az >= ax && az >= ay)
    {
      const bool n = z < 0.0f;
      r[0] = -y;
      r[1] = n ? -x : x;
      r[2] = z;
      r[3] = n ? 5.0f : 4.0f;
    }
    else if (ay >= ax)
    {
      const bool n = y < 0.0f;
      r[0] = n ? -z : z;
      r[1] = x;
      r[2] = y;
      r[3] = n ? 3.0f : 2.0f;
    }
    else
    {
      const bool n = x < 0.0f;
      r[0] = -y;
      r[1] = n ? z : -z;
      r[2] = x;
      r[3] = n ? 1.0f : 0.0f;
    }
    r[2] *= 2.0f;
    return false;
  }
  case 19u:
  {
    if (o[0][0] >= o[0][1] && o[0][0] >= o[0][2] && o[0][0] >= o[0][3])
      r[0] = o[0][0];
    else if (o[0][1] >= o[0][2] && o[0][1] >= o[0][3])
      r[0] = o[0][1];
    else
      r[0] = o[0][2] >= o[0][3] ? o[0][2] : o[0][3];
    return true;
  }
  case 20u:
    s.pred = o[0][3] == 0.0f && o[1][3] == 0.0f;
    r[0] = (o[0][0] == 0.0f && o[1][0] == 0.0f) ? 0.0f : o[0][0] + 1.0f;
    return true;
  case 21u:
    s.pred = o[0][3] == 0.0f && o[1][3] != 0.0f;
    r[0] = (o[0][0] == 0.0f && o[1][0] != 0.0f) ? 0.0f : o[0][0] + 1.0f;
    return true;
  case 22u:
    s.pred = o[0][3] == 0.0f && o[1][3] > 0.0f;
    r[0] = (o[0][0] == 0.0f && o[1][0] > 0.0f) ? 0.0f : o[0][0] + 1.0f;
    return true;
  case 23u:
    s.pred = o[0][3] == 0.0f && o[1][3] >= 0.0f;
    r[0] = (o[0][0] == 0.0f && o[1][0] >= 0.0f) ? 0.0f : o[0][0] + 1.0f;
    return true;
  case 24u:
    r[0] = (o[0][0] == o[1][0] || o[0][1] == o[1][1] || o[0][2] == o[1][2] || o[0][3] == o[1][3]) ? 1.0f : 0.0f;
    return true;
  case 25u:
    r[0] = (o[0][0] > o[1][0] || o[0][1] > o[1][1] || o[0][2] > o[1][2] || o[0][3] > o[1][3]) ? 1.0f : 0.0f;
    return true;
  case 26u:
    r[0] = (o[0][0] >= o[1][0] || o[0][1] >= o[1][1] || o[0][2] >= o[1][2] || o[0][3] >= o[1][3]) ? 1.0f : 0.0f;
    return true;
  case 27u:
    r[0] = (o[0][0] != o[1][0] || o[0][1] != o[1][1] || o[0][2] != o[1][2] || o[0][3] != o[1][3]) ? 1.0f : 0.0f;
    return true;
  case 28u:
    r[0] = 1.0f;
    r[1] = MxMul(o[0][1], o[1][1]);
    r[2] = o[0][2];
    r[3] = o[1][3];
    return false;
  case 29u:
  {
    const float c = o[0][3] < -256.0f ? -256.0f : (o[0][3] > 255.0f ? 255.0f : o[0][3]);
    s.a0 = int(F_FLOOR(c + 0.5f));
    for (int i = 0; i < 4; ++i)
      r[i] = o[0][i] >= o[1][i] ? o[0][i] : o[1][i];
    return false;
  }
  default:
    r[0] = r[1] = r[2] = r[3] = 0.0f;
    return false;
  }
}

)MSL"
                                             R"MSL(
inline float MxInfFix(float r, float neg_inf, float pos_inf)
{
  const uint b = U_BITS(r);
  if (b == 0xFF800000u)
    return neg_inf;
  if (b == 0x7F800000u)
    return pos_inf;
  return r;
}

// ScalarOp equivalent; returns the new previous-scalar value.
inline float MxScalar(uint op, float a, float b, float ps, MX_REF(MxState) s)
{
  switch (op)
  {
  case 0u:
  case 44u:
  case 45u:
    return a + b;
  case 1u:
    return a + ps;
  case 2u:
  case 42u:
  case 43u:
    return MxMul(a, b);
  case 3u:
    return MxMul(a, ps);
  case 4u:
    if (ps == -FLT_MAX_V || !F_ISFINITE(ps) || !F_ISFINITE(b) || b <= 0.0f)
      return -FLT_MAX_V;
    return MxMul(a, ps);
  case 5u:
    return a >= b ? a : b;
  case 6u:
    return a < b ? a : b;
  case 7u:
    return a == 0.0f ? 1.0f : 0.0f;
  case 8u:
    return a > 0.0f ? 1.0f : 0.0f;
  case 9u:
    return a >= 0.0f ? 1.0f : 0.0f;
  case 10u:
    return a != 0.0f ? 1.0f : 0.0f;
  case 11u:
    return a - F_FLOOR(a);
  case 12u:
    return F_TRUNC(a);
  case 13u:
    return F_FLOOR(a);
  case 14u:
    return F_EXP2(a);
  case 15u:
    return MxInfFix(F_LOG2(a), -FLT_MAX_V, F_BITS(0x7F800000u));
  case 16u:
    return F_LOG2(a);
  case 17u:
    return MxInfFix(1.0f / a, -FLT_MAX_V, FLT_MAX_V);
  case 18u:
    return MxInfFix(1.0f / a, -0.0f, 0.0f);
  case 19u:
    return 1.0f / a;
  case 20u:
    return MxInfFix(1.0f / F_SQRT(a), -FLT_MAX_V, FLT_MAX_V);
  case 21u:
    return MxInfFix(1.0f / F_SQRT(a), -0.0f, 0.0f);
  case 22u:
    return 1.0f / F_SQRT(a);
  case 23u:
  {
    const float c = a < -256.0f ? -256.0f : (a > 255.0f ? 255.0f : a);
    s.a0 = int(F_FLOOR(c + 0.5f));
    return a >= b ? a : b;
  }
  case 24u:
  {
    const float c = a < -256.0f ? -256.0f : (a > 255.0f ? 255.0f : a);
    s.a0 = int(F_FLOOR(c));
    return a >= b ? a : b;
  }
  case 25u:
  case 46u:
  case 47u:
    return a - b;
  case 26u:
    return a - ps;
  case 27u:
    s.pred = a == 0.0f;
    return s.pred ? 0.0f : 1.0f;
  case 28u:
    s.pred = a != 0.0f;
    return s.pred ? 0.0f : 1.0f;
  case 29u:
    s.pred = a > 0.0f;
    return s.pred ? 0.0f : 1.0f;
  case 30u:
    s.pred = a >= 0.0f;
    return s.pred ? 0.0f : 1.0f;
  case 31u:
    s.pred = a == 1.0f;
    return s.pred ? 0.0f : (a == 0.0f ? 1.0f : a);
  case 32u:
  {
    const float c = a - 1.0f;
    s.pred = c <= 0.0f;
    return s.pred ? 0.0f : c;
  }
  case 33u:
    s.pred = false;
    return FLT_MAX_V;
  case 34u:
    s.pred = a == 0.0f;
    return s.pred ? 0.0f : a;
  case 35u:
    return a == 0.0f ? 1.0f : 0.0f;
  case 36u:
    return a > 0.0f ? 1.0f : 0.0f;
  case 37u:
    return a >= 0.0f ? 1.0f : 0.0f;
  case 38u:
    return a != 0.0f ? 1.0f : 0.0f;
  case 39u:
    return a == 1.0f ? 1.0f : 0.0f;
  case 40u:
    return F_SQRT(a);
  case 48u:
    return F_SIN(a);
  case 49u:
    return F_COS(a);
  default:
    return ps;
  }
}

)MSL"
                                             R"MSL(
// Decode four vertex components: fast float/half paths, otherwise DecodeElementReference rules.
inline void MxDecodeAt(MX_CADDR src, uint format, uint endian, bool is_signed, bool normalized, bool no_zero, int exp_adjust, MX_ARR(float, c, [4]))
{
  uint w[4];
  uint size = 4u;
  if (format == 26u || format == 32u || format == 34u || format == 37u)
    size = 8u;
  else if (format == 57u)
    size = 12u;
  else if (format == 35u || format == 38u)
    size = 16u;
  for (uint k = 0u; k < 4u; ++k)
    w[k] = k * 4u < size ? MxSwap(MX_LD32(src + 4u * k), endian) : 0u;
  c[0] = c[1] = c[2] = 0.0f;
  c[3] = 0.0f;
  if (format == 36u || format == 37u || format == 57u || format == 38u)
  {
    for (uint k = 0u; k < 4u; ++k)
      c[k] = F_BITS(w[k]);
    if (exp_adjust == 0)
      return;
  }
  else if (format == 31u || format == 32u)
  {
    for (uint k = 0u; k < 4u; ++k)
      c[k] = k < (format == 31u ? 2u : 4u) ? F_BITS(MxHalf((w[k >> 1] >> ((k & 1u) * 16u)) & 0xFFFFu)) : 0.0f;
    if (exp_adjust == 0)
      return;
  }
  else if (format == 33u || format == 34u || format == 35u)
  {
    const uint n = format == 33u ? 1u : (format == 34u ? 2u : 4u);
    for (uint k = 0u; k < 4u; ++k)
    {
      if (k >= n)
        break;
      float v = is_signed ? float(int(w[k])) : float(w[k]);
      if (normalized)
      {
        if (is_signed)
          v = no_zero ? (v + 0.5f) / 2147483647.5f : (v / 2147483647.0f < -1.0f ? -1.0f : v / 2147483647.0f);
        else
          v = v / 4294967295.0f;
      }
      c[k] = v;
    }
  }
  else
  {
    uint widths[4] = {0u, 0u, 0u, 0u}, offsets[4] = {0u, 0u, 0u, 0u}, word_of[4] = {0u, 0u, 0u, 0u};
    uint packed = 0u;
    if (format == 6u)
    {
      packed = 4u;
      widths[0] = widths[1] = widths[2] = widths[3] = 8u;
      offsets[1] = 8u;
      offsets[2] = 16u;
      offsets[3] = 24u;
    }
    else if (format == 7u)
    {
      packed = 4u;
      widths[0] = widths[1] = widths[2] = 10u;
      widths[3] = 2u;
      offsets[1] = 10u;
      offsets[2] = 20u;
      offsets[3] = 30u;
    }
    else if (format == 16u)
    {
      packed = 3u;
      widths[0] = widths[1] = 11u;
      widths[2] = 10u;
      offsets[1] = 11u;
      offsets[2] = 22u;
    }
    else if (format == 17u)
    {
      packed = 3u;
      widths[0] = 10u;
      widths[1] = widths[2] = 11u;
      offsets[1] = 10u;
      offsets[2] = 21u;
    }
    else if (format == 25u)
    {
      packed = 2u;
      widths[0] = widths[1] = 16u;
      offsets[1] = 16u;
    }
    else if (format == 26u)
    {
      packed = 4u;
      widths[0] = widths[1] = widths[2] = widths[3] = 16u;
      offsets[1] = offsets[3] = 16u;
      word_of[2] = word_of[3] = 1u;
    }
    for (uint k = 0u; k < 4u; ++k)
    {
      if (k >= packed)
        break;
      const uint width = widths[k];
      const uint bits = (MxAt4u(w, word_of[k]) >> offsets[k]) & ((1u << width) - 1u);
      float v;
      if (is_signed)
      {
        const int sv = int(bits << (32u - width)) >> (32u - width);
        v = float(sv);
        if (normalized)
        {
          const float scale = float((1u << (width - 1u)) - 1u) + (no_zero ? 0.5f : 0.0f);
          v = no_zero ? (v + 0.5f) / scale : (v / scale < -1.0f ? -1.0f : v / scale);
        }
      }
      else
      {
        v = float(bits);
        if (normalized)
          v = v / float((1u << width) - 1u);
      }
      c[k] = v;
    }
    // Unused components are zero; destination swizzle supplies 1 for w when needed.
    if (packed < 4u)
      c[3] = 0.0f;
  }
  if (exp_adjust != 0)
  {
    const float scale = F_LDEXP1(exp_adjust);
    for (uint k = 0u; k < 4u; ++k)
      c[k] *= scale;
  }
}

inline void MxDecode(MX_REF(MxJob) j, uint format, uint endian, uint at, bool is_signed, bool normalized, bool no_zero, int exp_adjust, MX_ARR(float, c, [4]))
{
  MxDecodeAt(j.src_data + at, format, endian, is_signed, normalized, no_zero, exp_adjust, c);
}

// DecodeElement vertex layout: four words per element (selectors 0-3 component, 4 zero, 5 one). Params: 0 vertices, 1 elements, 2 streams.
// Stream (4 words): first vertex address lo/hi, stride, endian. Element (4 words): stream | format << 8 | signed << 16 | normalized << 17 | no zero << 18 | uint out << 19, offset, exp adjust, selectors (4 bits each).
inline void VdVertex(MX_PARAMS p, MX_WADDR dst, uint v)
{
  const uint ne = MX_PP(p, 1), ns = MX_PP(p, 2);
  for (uint e = 0u; e < ne; ++e)
  {
    const uint we = 3u + 4u * ns + 4u * e;
    const uint w0 = MX_PP(p, we), sel = MX_PP(p, we + 3u);
    const uint sw = 3u + 4u * (w0 & 255u);
    const ulong addr = ulong(MX_PP(p, sw)) | (ulong(MX_PP(p, sw + 1u)) << 32);
    const MX_CADDR src = MX_PTR(addr) + ulong(v) * ulong(MX_PP(p, sw + 2u)) + ulong(MX_PP(p, we + 1u));
    float c[4];
    MxDecodeAt(src, (w0 >> 8) & 63u, MX_PP(p, sw + 3u), ((w0 >> 16) & 1u) != 0u, ((w0 >> 17) & 1u) != 0u, ((w0 >> 18) & 1u) != 0u, int(MX_PP(p, we + 2u)), c);
    const bool as_uint = ((w0 >> 19) & 1u) != 0u;
    for (uint i = 0u; i < 4u; ++i)
    {
      uint k = (sel >> (4u * i)) & 15u;
      const float x = k < 4u ? MxAt4f(c, k) : (k == 5u ? 1.0f : 0.0f);
      MX_ST32(dst, (v * ne + e) * 4u + i, as_uint ? (x <= 0.0f ? 0u : uint(x + 0.5f)) : U_BITS(x));
    }
  }
}

inline void MxStoreFetch(MX_REF(MxState) s, uint dest, bool rel, uint swizzle, MX_ARR(float, v, [4]))
{
  const uint t = MxTemp(s, dest, rel);
  for (uint k = 0u; k < 4u; ++k)
  {
    const uint sel = (swizzle >> (3u * k)) & 7u;
    if (sel <= 3u)
      s.t[t][k] = MxFlush(MxAt4f(v, sel));
    else if (sel == 5u)
      s.t[t][k] = 1.0f;
    else if (sel != 7u)
      s.t[t][k] = 0.0f;
  }
}

inline void MxVfetch(MX_REF(MxJob) j, MX_REF(MxState) s, uint w0, uint w1, uint w2, uint w3, uint w4)
{
  const bool mini = ((w0 >> 4) & 1u) != 0u;
  if (!mini)
  {
    s.full_slot = (w0 >> 13) & 127u;
    const float src = s.t[MxTemp(s, w1 & 63u, ((w0 >> 9) & 1u) != 0u)][(w0 >> 11) & 3u];
    const int index = int(F_FLOOR(src + (((w0 >> 5) & 1u) != 0u ? 0.5f : 0.0f)));
    const uint fc0 = MX_P(j, MX_P(j, 8) + 2u * s.full_slot);
    s.vaddr = w2 * uint(index) + ((fc0 & 0x1FFFFFFCu) >> 2);
  }
  const uint slot = s.full_slot;
  const uint fc0 = MX_P(j, MX_P(j, 8) + 2u * slot), fc1 = MX_P(j, MX_P(j, 8) + 2u * slot + 1u);
  const uint format = (w0 >> 20) & 63u;
  uint bytes = 0u;
  if (format == 6u || format == 7u || format == 16u || format == 17u || format == 25u || format == 31u || format == 33u || format == 36u)
    bytes = 4u;
  else if (format == 26u || format == 32u || format == 34u || format == 37u)
    bytes = 8u;
  else if (format == 57u)
    bytes = 12u;
  else if (format == 35u || format == 38u)
    bytes = 16u;
  float v[4] = {0.0f, 0.0f, 0.0f, 0.0f};
  const uint begin = fc0 & 0x1FFFFFFCu, end = begin + (fc1 & 0x03FFFFFCu);
  // Reject dword addresses beyond 512 MB without wrapping, matching CPU 64-bit checks.
  const uint dword = uint(int(s.vaddr) + int(w3));
  const uint first = dword * 4u;
  // Each slot has its own GPU address: staged, cached or previous output.
  const uint table = MX_P(j, 9) + 4u * (slot < 96u ? slot : 0u);
  const ulong addr = ulong(MX_P(j, table)) | (ulong(MX_P(j, table + 1u)) << 32);
  // Slot 96 (fetch constant 31, select 3) has no entry; prevent unchecked GPU reads.
  const bool valid = bytes != 0u && (fc0 & 3u) == 3u && slot < 96u;
  if (valid && dword < 0x08000000u && first >= begin && first + bytes <= end && first + bytes <= 0x20000000u && addr != ulong(0u) &&
      first + bytes <= MX_P(j, table + 2u) + MX_P(j, table + 3u) && first >= MX_P(j, table + 2u))
  {
    MxDecodeAt(MX_PTR(addr) + (first - MX_P(j, table + 2u)), format, fc1 & 3u, ((w0 >> 6) & 1u) != 0u, ((w0 >> 7) & 1u) != 0u, ((w0 >> 8) & 1u) != 0u, int(w4), v);
  }
  else if (bytes != 0u)
  {
    STAT_ADD(j, 4, 1);
  }
  MxStoreFetch(s, (w1 >> 6) & 63u, ((w0 >> 10) & 1u) != 0u, (w1 >> 12) & 0xFFFu, v);
}

// Flush pending 32-bit float exports; count unsupported formats.
inline void MxFlushExport(MX_REF(MxJob) j, MX_REF(MxState) s)
{
  if (s.written == 0u)
    return;
  const uint written = s.written;
  s.written = 0u;
  if (!s.eA_valid)
  {
    STAT_ADD(j, 1, 1);
    return;
  }
  if ((s.eA[0] >> 30) != 1u || (s.eA[1] >> 23) != 0x96u || (s.eA[2] >> 23) != 0x96u || (s.eA[3] >> 23) != 0x96u)
  {
    STAT_ADD(j, 1, 1);
    return;
  }
  const uint info = s.eA[2];
  const uint index = s.eA[1] & 0x7FFFFFu, count = s.eA[3] & 0x7FFFFFu, base = s.eA[0] << 2;
  const uint endian = info & 7u, format = (info >> 8) & 63u;
  const bool swap_rb = ((info >> 19) & 1u) != 0u;
  if (!((format == 36u || format == 37u || format == 38u) && endian <= 3u && !swap_rb))
  {
    STAT_ADD(j, 8, 1);
    return;
  }
  const uint n = format == 36u ? 1u : (format == 37u ? 2u : 4u);
  const uint out_begin = MX_P(j, 3), out_size = MX_P(j, 4);
  for (uint k = 0u; k < 5u; ++k)
  {
    if (((written >> k) & 1u) == 0u || index + k >= count)
      continue;
    // Reject bases beyond 512 MB before wraparound; export offsets stay below 128 MB.
    const uint address = base + (index + k) * 4u * n;
    if (base >= 0x20000000u || address + 4u * n > 0x20000000u)
    {
      STAT_ADD(j, 2, 1);
      continue;
    }
    if (address < out_begin || address + 4u * n > out_begin + out_size)
    {
      STAT_ADD(j, 7, 1);
      continue;
    }
    const MX_WADDR dst = j.dst_data + (address - out_begin);
    float em[4];
    MxEmRow(s, k, em);
    for (uint c = 0u; c < 4u; ++c)
      if (c < n)
        MX_ST32(dst, c, MxSwap(U_BITS(em[c]), endian));
    STAT_ADD(j, 0, 1);
  }
}

)MSL"
                                             R"MSL(
inline void MxAlu(MX_REF(MxJob) j, MX_REF(MxState) s, uint w0, uint w1, uint w2, uint w3, uint w4, uint w5)
{
  const uint srcw[3] = {w2, w3, w4};
  const uint vop = (w0 >> 14) & 31u, sop = (w0 >> 8) & 63u;
  const uint vused = (w0 >> 19) & 7u;
  const uint vmask = w1 & 15u, smask = (w1 >> 4) & 15u;
  float vr[4] = {0.0f, 0.0f, 0.0f, 0.0f};
  if (vmask != 0u || ((w0 >> 7) & 1u) != 0u)
  {
    float o[3][4];
    for (uint i = 0u; i < 3u; ++i)
      for (uint c = 0u; c < 4u; ++c)
        o[i][c] = ((vused >> i) & 1u) != 0u ? MxSrc(j, s, w0, srcw[i], MxSwz(srcw[i], c), false) : 0.0f;
    if (MxVector(vop, o, vr, s))
      vr[1] = vr[2] = vr[3] = vr[0];
  }
  if (sop != 50u)
  {
    const uint scount = (w0 >> 22) & 3u;
    float a = 0.0f, b = 0.0f;
    if (scount == 1u)
    {
      a = MxSrc(j, s, w0, w4, MxSwz(w4, 3u), false);
      if (((w0 >> 24) & 1u) != 0u)
        b = MxSrc(j, s, w0, w4, MxSwz(w4, 0u), false);
    }
    else if (scount == 2u)
    {
      a = MxSrc(j, s, w0, w4, MxSwz(w4, 3u), true);
      const uint neg = ((w4 >> 17) & 1u) << 31;
      b = F_BITS(U_BITS(MxFlush(s.t[w5 & 63u][MxSwz(w4, 0u)])) ^ neg);
    }
    s.ps = MxScalar(sop, a, b, s.ps, s);
  }
  float sr = 0.0f;
  if (smask != 0u)
    sr = ((w0 >> 6) & 1u) != 0u ? MxSat(s.ps) : s.ps;
  if (((w0 >> 5) & 1u) != 0u)
    for (uint c = 0u; c < 4u; ++c)
      if (((vmask >> c) & 1u) != 0u)
        vr[c] = MxSat(vr[c]);
  if (((w0 >> 4) & 1u) != 0u)
  {
    const uint reg = (w1 >> 16) & 63u;
    const uint c0 = (w1 >> 8) & 15u, c1 = (w1 >> 12) & 15u;
    const uint mask = vmask | smask | c0 | c1;
    float value[4];
    for (uint c = 0u; c < 4u; ++c)
      value[c] = ((vmask >> c) & 1u) != 0u ? vr[c] : (((smask >> c) & 1u) != 0u ? sr : (((c1 >> c) & 1u) != 0u ? 1.0f : 0.0f));
    if (reg == 32u)
    {
      MxFlushExport(j, s);
      for (uint c = 0u; c < 4u; ++c)
        s.eA[c] = U_BITS(value[c]);
      s.eA_valid = true;
    }
    else if (reg >= 33u && reg <= 37u)
    {
      const uint k = reg - 33u;
      for (uint c = 0u; c < 4u; ++c)
        if (((mask >> c) & 1u) != 0u)
          s.eM[k][c] = value[c];
      s.written |= 1u << k;
    }
    return;
  }
  if (vmask != 0u)
  {
    const uint t = MxTemp(s, (w1 >> 16) & 63u, ((w1 >> 22) & 1u) != 0u);
    for (uint c = 0u; c < 4u; ++c)
      if (((vmask >> c) & 1u) != 0u)
        s.t[t][c] = MxFlush(vr[c]);
  }
  if (smask != 0u)
  {
    const uint t = MxTemp(s, (w1 >> 23) & 63u, ((w1 >> 29) & 1u) != 0u);
    for (uint c = 0u; c < 4u; ++c)
      if (((smask >> c) & 1u) != 0u)
        s.t[t][c] = MxFlush(sr);
  }
}

inline void MxInit(MX_REF(MxJob) j, MX_REF(MxState) s, uint vtx)
{
  for (uint r = 0u; r < MX_TEMPS; ++r)
    for (uint c = 0u; c < 4u; ++c)
      s.t[r][c] = 0.0f;
  s.t[0][0] = float(MX_P(j, MX_P(j, 12) + vtx));
  s.ps = 0.0f;
  s.a0 = 0;
  s.pred = false;
  s.loop_depth = 0u;
  s.call_depth = 0u;
  s.vaddr = 0u;
  s.full_slot = 0u;
  s.eA_valid = false;
  s.written = 0u;
  for (uint k = 0u; k < 4u; ++k)
  {
    s.iters[k] = 0u;
    s.call_ret[k] = 0u;
    s.eA[k] = 0u;
    s.loops[k].count = 0u;
    s.loops[k].start = 0;
    s.loops[k].step = 0;
  }
  for (uint k = 0u; k < 5u; ++k)
    for (uint c = 0u; c < 4u; ++c)
      s.eM[k][c] = 0.0f;
}

// Generic kernel control flow interpreter
inline void MxRun(MX_REF(MxJob) j, uint vtx)
{
  MxState s;
  MxInit(j, s, vtx);
  const uint ncf = MX_P(j, 0);
  uint cf = 0u;
  for (uint steps = 0u;; ++steps)
  {
    if (steps >= 4096u || cf >= ncf)
    {
      STAT_ADD(j, 5, 1);
      break;
    }
    const uint e = MX_P(j, 10) + 4u * cf;
    const uint op = MX_P(j, e), a = MX_P(j, e + 1u), b = MX_P(j, e + 2u), f = MX_P(j, e + 3u);
    uint next = cf + 1u;
    if (op == 9u)
    {
      STAT_ADD(j, 5, 1);
      break;
    }
    if (op == 1u)
    {
      const uint kind = (f >> 1) & 3u;
      const bool cond = ((f >> 3) & 1u) != 0u;
      bool run = true;
      if (kind == 1u)
        run = cond == MxBool(j, (f >> 8) & 0xFFu);
      else if (kind == 2u)
        run = cond == s.pred;
      if (run)
      {
        for (uint i = 0u; i < b; ++i)
        {
          const uint ins = MX_P(j, 11) + 8u * (a + i);
          const uint w0 = MX_P(j, ins);
          if (((w0 >> 2) & 1u) != 0u && (((w0 >> 3) & 1u) != 0u) != s.pred)
            continue;
          const uint k = w0 & 3u;
          if (k == 2u)
            MxAlu(j, s, w0, MX_P(j, ins + 1u), MX_P(j, ins + 2u), MX_P(j, ins + 3u), MX_P(j, ins + 4u), MX_P(j, ins + 5u));
          else if (k == 1u)
            MxVfetch(j, s, w0, MX_P(j, ins + 1u), MX_P(j, ins + 2u), MX_P(j, ins + 3u), MX_P(j, ins + 4u));
          else
          {
            float zero[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            MxStoreFetch(s, (MX_P(j, ins + 1u) >> 6) & 63u, ((w0 >> 10) & 1u) != 0u, (MX_P(j, ins + 1u) >> 12) & 0xFFFu, zero);
          }
        }
      }
      if (run && (f & 16u) != 0u)
      {
        STAT_ADD(j, 5, 1);
        break;
      }
      if ((f & 1u) != 0u)
        break;
    }
    else if (op == 2u)
    {
      if (s.loop_depth >= 4u)
      {
        next = a;
      }
      else
      {
        const uint lc = MX_P(j, MX_P(j, 7) + (b & 31u));
        const uint d = s.loop_depth;
        s.loops[d].count = lc & 0xFFu;
        s.loops[d].start = int((lc >> 8) & 0xFFu);
        s.loops[d].step = int(lc << 8) >> 24;
        if (f == 0u)
          s.iters[d] = 0u;
        if (MxAt4u(s.iters, d) >= MxLoopCount(s, d))
          next = a;
        else
          s.loop_depth = d + 1u;
      }
    }
    else if (op == 3u)
    {
      if (s.loop_depth != 0u)
      {
        const uint d = s.loop_depth - 1u;
        const uint it = MxAt4u(s.iters, d) + 1u;
        s.iters[d] = it;
        if (it < MxLoopCount(s, d) && (b == 0u || (f != 0u) != s.pred))
          next = a;
        else
          s.loop_depth = d;
      }
    }
    else if (op == 4u || op == 6u)
    {
      bool take = true;
      if ((f & 1u) == 0u)
      {
        const bool v = ((f >> 1) & 1u) != 0u ? s.pred : MxBool(j, (f >> 8) & 0xFFu);
        take = (((f >> 2) & 1u) != 0u) == v;
      }
      if (take)
      {
        if (op == 4u)
        {
          if (s.call_depth < 4u)
          {
            s.call_ret[s.call_depth] = cf + 1u;
            s.call_depth += 1u;
            next = a;
          }
        }
        else
        {
          next = a;
        }
      }
    }
    else if (op == 5u)
    {
      if (s.call_depth != 0u)
      {
        s.call_depth -= 1u;
        next = MxAt4u(s.call_ret, s.call_depth);
      }
    }
    else if (op == 7u)
    {
      MxFlushExport(j, s);
    }
    cf = next;
  }
  MxFlushExport(j, s);
  STAT_ADD(j, 6, 1);
}
)MSL";

  // Metal entry point
  // Vertex decode entry point
  inline constexpr const char *kVertexDecodeEntry = R"MSL(
kernel void sst_vdecode(device const uint *params [[buffer(0)]], device uint *output [[buffer(1)]], uint v [[thread_position_in_grid]])
{
  if (v >= params[0])
    return;
  VdVertex(params, (device uchar *)output, v);
}
)MSL";

  inline constexpr const char *kVertexDecodeSpirvEntry = R"MSL(
[numthreads(64, 1, 1)]
void sst_vdecode(uint3 id : SV_DispatchThreadID)
{
  if (id.x >= MX_PP(g_push.b[0], 0))
    return;
  VdVertex(g_push.b[0], g_push.b[1], id.x);
}
)MSL";

  inline constexpr const char *kVertexDecodeDxilEntry = R"MSL(
[numthreads(64, 1, 1)]
void sst_vdecode(uint3 id : SV_DispatchThreadID)
{
  if (id.x >= MX_PP(0u, 0))
    return;
  VdVertex(0u, 0u, id.x);
}
)MSL";

  // MX_RUN selects MxRun or specialised MxProgram.
  inline constexpr const char *kKernelMslEntry = R"MSL(
#ifndef MX_RUN
#define MX_RUN MxRun
#endif
kernel void sst_memexport(device const uint *params [[buffer(0)]], device const uchar *input [[buffer(1)]], device uchar *output [[buffer(2)]],
                          device atomic_uint *stats [[buffer(3)]], uint vtx [[thread_position_in_grid]])
{
  if (vtx >= params[2])
    return;
  MxJob j;
  j.p = params;
  j.src_data = input;
  j.dst_data = output;
  for (uint i = 0u; i < 9u; ++i)
    j.counts[i] = 0u;
  MX_RUN(j, vtx);
  for (uint i = 0u; i < 9u; ++i)
  {
    const uint n = simd_sum(j.counts[i]);
    if (simd_is_first() && n != 0u)
      atomic_fetch_add_explicit(&stats[i], n, memory_order_relaxed);
  }
}
)MSL";

  // 64 threads per group; skip indices beyond the vertex count.
  inline constexpr const char *kKernelSpirvEntry = R"MSL(
#ifndef MX_RUN
#define MX_RUN MxRun
#endif
[numthreads(64, 1, 1)]
void sst_memexport(uint3 id : SV_DispatchThreadID)
{
  const uint vtx = id.x;
  if (vtx >= MX_PP(g_push.b[0], 2))
    return;
  MxJob j;
  j.p = g_push.b[0];
  j.src_data = g_push.b[1];
  j.dst_data = g_push.b[2];
  for (uint i = 0u; i < 9u; ++i)
    j.counts[i] = 0u;
  MX_RUN(j, vtx);
  for (uint k = 0u; k < 9u; ++k)
  {
    const uint n = WaveActiveSum(j.counts[k]);
    if (WaveIsFirstLane() && n != 0u)
      InterlockedAdd(vk::BufferPointer<uint, 4>(g_push.b[3] + uint64_t(4u * k)).Get(), n);
  }
}
)MSL";

  inline constexpr const char *kKernelDxilEntry = R"MSL(
#ifndef MX_RUN
#define MX_RUN MxRun
#endif
[numthreads(64, 1, 1)]
void sst_memexport(uint3 id : SV_DispatchThreadID)
{
  const uint vtx = id.x;
  if (vtx >= MX_PP(0u, 2))
    return;
  MxJob j;
  j.p = 0u;
  j.src_data = 0u; // Unused input buffer; slots carry GPU addresses.
  j.dst_data = 0u;
  for (uint i = 0u; i < 9u; ++i)
    j.counts[i] = 0u;
  MX_RUN(j, vtx);
  for (uint k = 0u; k < 9u; ++k)
  {
    const uint n = WaveActiveSum(j.counts[k]);
    if (WaveIsFirstLane() && n != 0u)
    {
      uint before;
      g_stats.InterlockedAdd(4u * k, n, before);
    }
  }
}
)MSL";

  // Startup probe (ProbeParams / CheckProbe): test kernel helpers, then run a two-instruction program with MxRun.
  // Params: 3 output begin, 4 output size, 5 constants (44), 10 CF (48), 11 instructions (52), 12 indices (40); 16-19 data, 20-21 address lo/hi, 22 temp reg, 24-27 floats, 28-31 eA.
  // Params: 23 fetch swizzle, 32-35 / 36-39 ALU (eM0 / r3), 41 selectors. Output: 0-3 loads, 4-7 swaps, 8-11 decode, 12-14 address math, 15-18 temp, 19-22 ALU export, 23-26 ALU temp,
  // 27 MxInit, 28-32 counters, 33-36 swizzled fetch, 37-40 packed decode, 41-44 selectors, 45-48 dynamic endian swaps, 49-54 export row/endian/first word, 64+ exports.
  inline constexpr const char *kProbeBody = R"MSL(
inline void MxProbe(MX_PARAMS p, MX_WADDR res)
{
  const ulong addr = ulong(MX_PP(p, 20)) | (ulong(MX_PP(p, 21)) << 32);
  for (uint k = 0u; k < 4u; ++k)
    MX_ST32(res, k, MX_LD32(MX_PTR(addr) + 4u * k));
  for (uint e = 0u; e < 4u; ++e)
  {
    MX_ST32(res, 4u + e, MxSwap(MX_PP(p, 16), e));
    MX_ST32(res, 45u + e, MxSwap(MX_PP(p, 16), MX_PP(p, 42) + e));
  }
  float c[4] = {0.0f, 0.0f, 0.0f, 0.0f};
  MxDecodeAt(MX_PTR(addr), 38u, 2u, false, false, false, 0, c);
  for (uint k = 0u; k < 4u; ++k)
    MX_ST32(res, 8u + k, U_BITS(c[k]));
  const ulong sum = addr + ulong(0xFFFFFFF0u);
  MX_ST32(res, 12u, uint(addr >> 32) ^ uint(addr));
  MX_ST32(res, 13u, uint(sum >> 32));
  MX_ST32(res, 14u, uint(sum));

  MxJob j;
  j.p = p;
  j.src_data = MX_PTR(addr);
  j.dst_data = res + 256u;
  for (uint i = 0u; i < 9u; ++i)
    j.counts[i] = 0u;
  MxState s;
  MxInit(j, s, 0u);
  MX_ST32(res, 27u, U_BITS(s.t[0][0]));
  float v[4] = {F_BITS(MX_PP(p, 24)), F_BITS(MX_PP(p, 25)), F_BITS(MX_PP(p, 26)), F_BITS(MX_PP(p, 27))};
  const uint reg = MX_PP(p, 22);
  MxStoreFetch(s, reg, false, 0x688u, v);
  for (uint k = 0u; k < 4u; ++k)
    MX_ST32(res, 15u + k, U_BITS(s.t[reg][k]));
  MxStoreFetch(s, 4u, false, MX_PP(p, 23), v);
  for (uint k = 0u; k < 4u; ++k)
    MX_ST32(res, 33u + k, U_BITS(s.t[4][k]));
  float d[4] = {0.0f, 0.0f, 0.0f, 0.0f};
  MxDecodeAt(MX_PTR(addr) + 8u, 26u, 0u, false, false, false, 0, d);
  const uint sel = MX_PP(p, 41);
  for (uint k = 0u; k < 4u; ++k)
  {
    MX_ST32(res, 37u + k, U_BITS(d[k]));
    MX_ST32(res, 41u + k, U_BITS(MxAt4f(d, (sel >> (4u * k)) & 15u)));
  }
  MxStoreFetch(s, 1u, false, 0x688u, v);
  MxStoreFetch(s, 2u, false, 0x688u, v);
  MxAlu(j, s, MX_PP(p, 32), MX_PP(p, 33), MX_PP(p, 34), MX_PP(p, 35), 0u, 0u);
  MxAlu(j, s, MX_PP(p, 36), MX_PP(p, 37), MX_PP(p, 38), MX_PP(p, 39), 0u, 0u);
  for (uint k = 0u; k < 4u; ++k)
  {
    MX_ST32(res, 19u + k, U_BITS(s.eM[0][k]));
    MX_ST32(res, 23u + k, U_BITS(s.t[3][k]));
  }
  for (uint k = 0u; k < 4u; ++k)
    s.eA[k] = MX_PP(p, 28u + k);
  s.eA_valid = true;
  float em[4];
  MxEmRow(s, MX_PP(p, 42), em);
  for (uint k = 0u; k < 4u; ++k)
    MX_ST32(res, 49u + k, U_BITS(em[k]));
  MX_ST32(res, 53u, s.eA[2] & 7u);
  MX_ST32(res, 54u, MxSwap(U_BITS(em[0]), s.eA[2] & 7u));
  MxFlushExport(j, s);
  MX_ST32(res, 28u, j.counts[0]);
  MX_ST32(res, 29u, j.counts[1] + j.counts[2] + j.counts[7] + j.counts[8]);

  for (uint i = 0u; i < 9u; ++i)
    j.counts[i] = 0u;
  MxRun(j, 0u);
  MX_ST32(res, 30u, j.counts[0]);
  MX_ST32(res, 31u, j.counts[1] + j.counts[2] + j.counts[5] + j.counts[7] + j.counts[8]);
  MX_ST32(res, 32u, j.counts[6]);
}
)MSL";

  inline constexpr const char *kProbeSpirvEntry = R"MSL(
[numthreads(64, 1, 1)]
void sst_probe(uint3 id : SV_DispatchThreadID)
{
  if (id.x == 0u)
    MxProbe(g_push.b[0], g_push.b[2]);
}
)MSL";

  inline constexpr const char *kProbeDxilEntry = R"MSL(
[numthreads(64, 1, 1)]
void sst_probe(uint3 id : SV_DispatchThreadID)
{
  if (id.x == 0u)
    MxProbe(0u, 0u);
}
)MSL";
}
// Early object culling before the engine's draw calls.
// Tests mesh bounding spheres against the frustum with a conservative margin.
// Objects near the frustum remain subject to the engine's own tests.

#pragma once

#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace sst::native::object_cull
{
  // Guest addresses for the camera, render globals and plane bias.
  inline constexpr uint32_t kViewCamera = 0x82B6AB10, kRenderGlobals = 0x82DB7FF0, kPlaneBias = 0x82DB83C0;
  // Camera field offsets.
  inline constexpr uint32_t kCamFlags = 0, kCamWorld = 16, kCamView = 208, kCamProjection = 272;
  inline constexpr uint32_t kMaxMeshes = 32;

  inline uint32_t Word(const uint8_t *p)
  {
    uint32_t v;
    std::memcpy(&v, p, 4);
    return std::byteswap(v);
  }

  inline void Floats(float *out, const uint8_t *p, int n)
  {
    uint32_t v[16];
    std::memcpy(v, p, size_t(n) * 4);

    for (int i = 0; i < n; ++i)
      v[i] = std::byteswap(v[i]);

    std::memcpy(out, v, size_t(n) * 4);
  }

  struct Matrix
  {
    float m[4][4];
  };

  // Row-vector matrix multiplication.
  inline void Multiply(Matrix &out, const Matrix &a, const Matrix &b)
  {
    for (int r = 0; r < 4; ++r)
      for (int c = 0; c < 4; ++c)
        out.m[r][c] = a.m[r][0] * b.m[0][c] + a.m[r][1] * b.m[1][c] + a.m[r][2] * b.m[2][c] + a.m[r][3] * b.m[3][c];
  }

  // Per-thread view-projection cache, updated when the camera changes.
  struct ViewProjection
  {
    uint8_t bytes[128] = {};
    Matrix vp = {};
    bool valid = false;

    const Matrix &Get(const uint8_t *camera)
    {
      if (!valid || std::memcmp(bytes, camera + kCamView, 128) != 0)
      {
        std::memcpy(bytes, camera + kCamView, 128);
        Matrix v, p;
        Floats(&v.m[0][0], bytes, 16);
        Floats(&p.m[0][0], bytes + 64, 16);
        Multiply(vp, v, p);
        valid = true;
      }

      return vp;
    }
  };

  // Test an object-space sphere against the clip-space frustum.
  inline bool SphereOutside(const Matrix &m, const float s[4], float bias)
  {
    if (!(s[3] >= 0.0f))
      return false;

    float clip[4], size[4]; // Rounding margin

    for (int c = 0; c < 4; ++c)
    {
      const float x = s[0] * m.m[0][c], y = s[1] * m.m[1][c], z = s[2] * m.m[2][c], w = m.m[3][c];
      clip[c] = x + y + z + w;
      size[c] = std::fabs(x) + std::fabs(y) + std::fabs(z) + std::fabs(w);
    }

    // Six frustum planes: w + x, w - x, w + y, w - y, w - z, z
    static constexpr float kSign[6] = {1, -1, 1, -1, -1, 1};
    static constexpr int kAxis[6] = {0, 0, 1, 1, 2, 2};
    const float reach = s[3] * 1.01f - bias;

    if (!(reach >= 0.0f))
      return false;

    for (int i = 0; i < 6; ++i)
    {
      const int a = kAxis[i];
      const float with_w = i == 5 ? 0.0f : 1.0f, sign = kSign[i];
      const float d = with_w * clip[3] + sign * clip[a] + 8e-6f * (with_w * size[3] + size[a]);

      if (!(d < 0.0f))
        continue;

      const float nx = with_w * m.m[0][3] + sign * m.m[0][a], ny = with_w * m.m[1][3] + sign * m.m[1][a], nz = with_w * m.m[2][3] + sign * m.m[2][a];
      const float n2 = nx * nx + ny * ny + nz * nz;

      if (n2 > 0.0f && d * d > reach * reach * n2)
        return true;
    }

    return false;
  }

  // True if all meshes are outside the frustum. Updates camera state when culled.
  template <typename Ptr>
  bool Outside(uint32_t obj, ViewProjection &view, const Ptr &ptr)
  {
    const uint8_t *o = ptr(obj);
    const uint32_t count = Word(o + 4), list = Word(o + 8);

    if (Word(o + 12) || !count || count > kMaxMeshes || !list)
      return false;

    uint8_t *camera = ptr(kViewCamera);
    const uint32_t globals = Word(ptr(kRenderGlobals));

    if (!globals)
      return false;

    const uint8_t *world = ptr(Word(ptr(globals) + 32) + Word(o) * 64);
    float bias[4];
    Floats(bias, ptr(kPlaneBias), 4);

    for (int i = 1; i < 4; ++i)
      bias[0] = std::fmin(bias[0], bias[i]);

    Matrix w, m;
    Floats(&w.m[0][0], world, 16);
    Multiply(m, w, view.Get(camera));
    const uint8_t *meshes = ptr(list);

    for (uint32_t i = 0; i < count; ++i)
    {
      float sphere[4];
      Floats(sphere, ptr(Word(meshes + i * 4)) + 80, 4);

      if (!SphereOutside(m, sphere, bias[0]))
        return false;
    }

    // Update the world matrix and camera flags.
    std::memmove(camera + kCamWorld, world, 64);
    const uint32_t flags = std::byteswap(Word(camera + kCamFlags) | 0x11u);
    std::memcpy(camera + kCamFlags, &flags, 4);
    return true;
  }
}
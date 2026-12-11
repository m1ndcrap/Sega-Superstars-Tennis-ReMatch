// Scale the superstar cutscene backdrop to fill wide screens.
// Scales around the center without changing depth (sst_superstar_backdrop_fill).

#include "gpu/native/renderer.h"

#include "gpu/native/draw_context.h"
#include "gpu/native/memexport.h"
#include "gpu/native/renderer_internal.h"
#include "menu/touch_menus.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include "platform/cvars.h"
#include <rex/logging/log_category.h>

SST_CVAR(bool, superstar_backdrop_fill, true, "Wide screens: the superstar transformation's backdrop (a plane laid out for 16:9) is scaled up evenly to cover the screen, its top and bottom cropped");

namespace sst::native
{
  using namespace renderer_detail;

  namespace
  {
    // Test coplanarity using Gram-Schmidt on homogeneous positions
    bool OnePlane(const float *p, uint32_t n)
    {
      double basis[3][4];
      int rank = 0;

      auto residual = [&](const float *v, double *out)
      {
        for (int c = 0; c < 4; ++c)
          out[c] = v[c];

        for (int b = 0; b < rank; ++b)
        {
          const double dot = out[0] * basis[b][0] + out[1] * basis[b][1] + out[2] * basis[b][2] + out[3] * basis[b][3];

          for (int c = 0; c < 4; ++c)
            out[c] -= dot * basis[b][c];
        }

        return std::sqrt(out[0] * out[0] + out[1] * out[1] + out[2] * out[2] + out[3] * out[3]);
      };

      auto length = [](const float *v)
      {
        return std::sqrt(double(v[0]) * v[0] + double(v[1]) * v[1] + double(v[2]) * v[2] + double(v[3]) * v[3]);
      };

      // Build the basis from the largest residuals
      for (; rank < 3; ++rank)
      {
        double best = 0, best_r[4] = {};

        for (uint32_t i = 0; i < n; ++i)
        {
          double r[4];
          const double l = residual(&p[4 * size_t(i)], r);

          if (l > best)
          {
            best = l;
            std::copy(r, r + 4, best_r);
          }
        }

        if (best < 1e-6)
          return false; // Reject lines and points

        for (int c = 0; c < 4; ++c)
          basis[rank][c] = best_r[c] / best;
      }

      for (uint32_t i = 0; i < n; ++i)
      {
        double r[4];
        const float *v = &p[4 * size_t(i)];

        if (residual(v, r) > 2e-3 * std::max(1e-6, length(v)))
          return false;
      }

      return true;
    }
  }

  float Renderer::BackdropScale(DrawContext &d)
  {
    const DrawCall &call = d.call;

    if (!sst::cvars::superstar_backdrop_fill.Get() || ui_fit_x_ >= 0.999f || !sst::menu::touch_menus::SuperstarCutscene())
      return 1.0f;

    if (!d.rt_mode || !scene_surfaces_.count(d.rt0) || call.up_data || !d.vs_entry || d.reads_morph || d.computed_fetch || !d.vertex_count || d.vertex_count > 512 || !(d.depthcontrol & 2) ||
        !d.fetch_stream_count || !memexport_)
      return 1.0f;

    const uint32_t vte = Reg(d.base, d.dev, PA_CL_VTE_CNTL);

    if ((vte & 0x300) || !(vte & 0x400))
      return 1.0f;

    const auto t0 = std::chrono::steady_clock::now();
    uint32_t bools[8], fetch[192], loops[32];
    check_constants_.resize(1024);

    if (LoadVsState(d.base, call.device, d.vs_obj, d.vs_entry, check_ucode_, check_constants_.data(), bools, fetch, loops, nullptr))
      return 1.0f;

    VsConstants vc;
    vc.float_constants = check_constants_.data();
    vc.bool_constants = bools;
    vc.loop_constants = loops;
    vc.fetch_constants = fetch;
    const uint32_t n = d.vertex_count;
    check_indices_.resize(n);

    for (uint32_t i = 0; i < n; ++i)
      check_indices_[i] = d.first_vertex + i;

    check_positions_.resize(size_t(n) * 4);
    MemexportStats ignored;
    const bool ran = memexport_->RunPositions(check_ucode_.data(), uint32_t(check_ucode_.size()), vc, check_indices_.data(), n, check_positions_.data(), &ignored);
    backdrop_ms_ += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    ++backdrop_checked_;

    if (!ran)
      return 1.0f;

    float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f;
    bool flat_w = true;

    for (uint32_t v = 0; v < n; ++v)
    {
      const float *p = &check_positions_[4 * size_t(v)];

      // Require valid vertices in front of the camera
      if (!std::isfinite(p[0]) || !std::isfinite(p[1]) || !std::isfinite(p[3]) || p[3] < 1e-3f)
        return 1.0f;

      flat_w = flat_w && std::fabs(p[3] - 1.0f) < 1e-4f;
      x0 = std::min(x0, p[0] / p[3]);
      x1 = std::max(x1, p[0] / p[3]);
      y0 = std::min(y0, p[1] / p[3]);
      y1 = std::max(y1, p[1] / p[3]);
    }

    // Require a centered, full-height 3D backdrop covering most of the 16:9 width.
    // Exclude UI layers (w = 1) and already full-width draws.
    if (flat_w || y0 > -0.97f || y1 < 0.97f || x0 >= -0.05f || x1 <= 0.05f || x1 - x0 < 1.6f * ui_fit_x_ || (x0 <= -0.995f && x1 >= 0.995f))
      return 1.0f;

    if (!OnePlane(check_positions_.data(), n))
      return 1.0f;

    const float s = std::min(1.01f * std::max(-1.0f / x0, 1.0f / x1), 1.3f / ui_fit_x_);

    if (s <= 1.0f)
      return 1.0f;

    ++backdrop_scaled_;

    // Log once per cutscene
    const auto now = std::chrono::steady_clock::now();

    if (now - backdrop_logged_ > std::chrono::seconds(2))
      REXLOG_INFO("[sst-native] superstar backdrop: a flat 3D draw (vs {:016X}, {} vertices) over x {:.3f}..{:.3f}, y {:.3f}..{:.3f} (16:9 frame: +-{:.3f}) scaled up x{:.3f} to cover the screen", d.vs_entry->hash, n, x0, x1, y0, y1,
                  ui_fit_x_, s);

    backdrop_logged_ = now;
    return s;
  }
}
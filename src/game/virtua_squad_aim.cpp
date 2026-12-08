// Virtua Squad touch aiming, based on the Wii pointer controls.
// The Xbox 360 version uses smoothed stick aiming, so touch input overrides
// both the aim and follow positions after the game's update.

#include "input/touch_controls.h"
#include "menu/guest.h"

#include "platform/cvars.h"
#include <rex/logging/log_category.h>
#include <rex/ppc/context.h>
#include <rex/ppc/recompiled_code.h>

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdint>

SST_CVAR(double, vs_aim_scale_x, 1.0, "Touch, Virtua Squad: the game's aim across (-1..1) per the frame's width from the middle (1: its edges are the frame's)");
SST_CVAR(double, vs_aim_scale_y, 1.0, "Touch, Virtua Squad: the game's aim down (-1..1) per the frame's height from the middle");

extern "C" void __imp__sub_8223EF38(PPCContext &__restrict, uint8_t *);

namespace
{
  constexpr uint32_t kAimX = 0x190, kAimY = 0x194, kFollowX = 0x198, kFollowY = 0x19c;
  constexpr float kEdge = 0.999f; // Aim clamp

  void StoreF(uint8_t *base, uint32_t addr, float v) { sst::menu::Store32(base, addr, std::bit_cast<uint32_t>(v)); }

  int64_t NowMs()
  {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
  }
}

extern "C" REX_FUNC(sub_8223EF38)
{
  const uint32_t player = ctx.r3.u32;
  __imp__sub_8223EF38(ctx, base);

  float fx = 0, fy = 0;

  if (!player || !sst::input::touch::PointAim(fx, fy))
    return;

  const float x = std::clamp((fx * 2.0f - 1.0f) * float(sst::cvars::vs_aim_scale_x.Get()), -kEdge, kEdge);
  const float y = std::clamp((fy * 2.0f - 1.0f) * float(sst::cvars::vs_aim_scale_y.Get()), -kEdge, kEdge);
  StoreF(base, player + kAimX, x);
  StoreF(base, player + kAimY, y);
  StoreF(base, player + kFollowX, x);
  StoreF(base, player + kFollowY, y);
}
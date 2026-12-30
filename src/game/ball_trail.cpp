// Extend the ball's trail to meet the ball during rendering
// Restore the original trail history afterward

#include "menu/guest.h"

#include <rex/ppc/context.h>
#include <rex/ppc/recompiled_code.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>

extern "C" void __imp__sub_8220E568(PPCContext &__restrict, uint8_t *);
extern "C" void __imp__sub_8220E6D8(PPCContext &__restrict, uint8_t *);

namespace
{
  using sst::menu::GuestPtr;
  using sst::menu::Load32;
  using sst::menu::Store32;

  // Extend the trail based on ball movement
  constexpr float kLead = 0.22f;
  constexpr float kMinLead = 1.0f;                    // Minimum extension in world units
  constexpr float kMinStep = 0.01f, kMaxStep = 25.0f; // Ignore stationary points and teleports
  constexpr uint32_t kEntries = 60, kPoints = 0x20, kValid = 0x3E0, kNext = 0x41C, kLength = 0x420;
  constexpr uint32_t kLookBack = 6; // Handle repeated points during slow motion

  class TrailLead
  {
  public:
    TrailLead(uint8_t *base, uint32_t trail) : base_(base)
    {
      if (!trail)
        return;

      const uint32_t next = Load32(base, trail + kNext), length = Load32(base, trail + kLength);

      if (next >= kEntries || length < 2)
        return;

      const uint32_t newest = (next + kEntries - 1) % kEntries;

      if (!*GuestPtr(base, trail + kValid + newest))
        return;

      const uint32_t at = trail + kPoints + 16 * newest;

      for (uint32_t back = 1; back <= kLookBack && back < length; ++back)
      {
        const uint32_t i = (newest + kEntries - back) % kEntries;

        if (!*GuestPtr(base, trail + kValid + i))
          return;

        float head[3], step[3], squared = 0;

        for (uint32_t k = 0; k < 3; ++k)
        {
          head[k] = std::bit_cast<float>(Load32(base, at + 4 * k));
          step[k] = head[k] - std::bit_cast<float>(Load32(base, trail + kPoints + 16 * i + 4 * k));
          squared += step[k] * step[k];
        }

        const float distance = std::sqrt(squared);

        if (distance <= kMinStep)
          continue; // Find an earlier point to determine direction

        if (!(distance < kMaxStep))
          return;

        const float lead = std::max(kLead, kMinLead / distance);

        for (uint32_t k = 0; k < 3; ++k)
        {
          saved_[k] = Load32(base, at + 4 * k);
          Store32(base, at + 4 * k, std::bit_cast<uint32_t>(head[k] + step[k] * lead));
        }

        at_ = at;
        return;
      }
    }

    ~TrailLead()
    {
      for (uint32_t k = 0; at_ && k < 3; ++k)
        Store32(base_, at_ + 4 * k, saved_[k]);
    }

    TrailLead(const TrailLead &) = delete;
    TrailLead &operator=(const TrailLead &) = delete;

  private:
    uint8_t *base_;
    uint32_t at_ = 0, saved_[3]{};
  };
}

// 3D trail and ground shadow
extern "C" REX_FUNC(sub_8220E568)
{
  const TrailLead lead(base, ctx.r3.u32);
  __imp__sub_8220E568(ctx, base);
}

// Trail glow layer
extern "C" REX_FUNC(sub_8220E6D8)
{
  const TrailLead lead(base, ctx.r3.u32);
  __imp__sub_8220E6D8(ctx, base);
}
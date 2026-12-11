// Particle effects that outlive their moment

#pragma once

#include <rex/ppc/context.h>

#include <cstdint>

namespace sst::game::effects
{
  // Live particles are cleared (each system at its next update / draw); stop_recent ends recently played effects
  void Reset(bool stop_recent, const char *why);

  // The start of a game tick where a reset's Stops of the effects still playing (we can consider it a safe point)
  void OnTick(PPCContext &ctx, uint8_t *base);
}
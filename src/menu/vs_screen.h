// The VS screen ("loadingscreen") and character select ("charselect", same 3D scene) at ultrawide: characters and labels spread as at 16:9 (sst_vs_spread). Labels move in the scene files (hud::Spread), characters and loading rings here via the scripts' natives.

#pragma once

#include <rex/ppc/context.h>

#include <cstdint>

namespace sst::menu::vs
{
  // A script starts (sub_821CCA28): note the loadingscreen / charselect module
  void OnScriptStart(uint8_t *base, uint32_t front_end, uint32_t script);

  // Around a game native (the dispatcher, sub_821DFBC0): returns the state AfterNative needs
  struct Pending
  {
    uint32_t id = 0, out = 0;
    uint32_t model = 0, locator = 0; // 1:18's arguments (read before the call: the VM reuses its argument slots for the result)
    bool active = false;
  };

  Pending BeforeNative(PPCContext &ctx, uint8_t *base, uint32_t id);
  void AfterNative(uint8_t *base, const Pending &p);
}
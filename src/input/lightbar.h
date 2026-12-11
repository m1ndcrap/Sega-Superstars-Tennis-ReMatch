// PlayStation pad lightbars in the player's colour

#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace sst::input
{
  struct LightbarPad
  {
    uint16_t vendor = 0, product = 0; // USB ids
    uint32_t slot = 0;                // player slot (XInput user index the game reads it as)
    uint32_t number = 0;              // its player number outside a match (0 = 1P)
  };

  // The connected pads; PlayStation ones get their player's colour. Called whenever devices change; in a match the colors follow the game's own players
  void SetLightbars(const std::vector<LightbarPad> &pads);
}
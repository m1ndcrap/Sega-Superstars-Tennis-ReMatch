// Ultrawide HUD: in-match HUD elements anchored to the screen edges (VIDEO > ASPECT RATIO 21:9 / 32:9)

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace sst::menu::hud
{
  // Is `name` (lower-case file name, e.g. "hud.dat") an in-match HUD scene?
  bool IsHudScene(const std::string &name);

  // Is `name` a HUD file of many layouts (bghuds.dat: the mission HUDs) where only elements against a side move? (scattered decorations stay together)
  bool IsEdgeHudScene(const std::string &name);

  // Moves a scene's left / right elements by -shift / +shift (fraction of 1280) when `sides`; off-frame positions move out alike. Returns how many moved; `log` gets a line each. `edge_only`: only ones reaching the outer 15%
  int Anchor(uint8_t *data, size_t size, float shift, std::vector<std::string> *log, bool sides = true, bool edge_only = false);

  // Spreads a scene's elements over the wider screen: each top-level element (not width-spanning) moves by (resting centre - 0.5) x 2 shift; 3D drawn under such layouts spreads alike (menu/vs_screen.cpp). Returns how many moved
  int Spread(uint8_t *data, size_t size, float shift, std::vector<std::string> *log);

  // Phones: moves the score card (and the serve speed beside it) from hud.dat's bottom left to the top left, out of the stick's way. `dx` / `dy` in layout widths / heights (negative = left / up). Returns how many moved
  int MoveScoreCard(uint8_t *data, size_t size, float dx, float dy, std::vector<std::string> *log);

  // The score card's top-level elements in hud.dat (see MoveScoreCard)
  const std::vector<uint32_t> &ScoreCardElements();

  // Elements Anchor leaves in the 16:9 box (this thread, until reset with nullptr): phones keep the score card off the screen edge, where its panels and scissors cross the frame's edge
  void SetKeptInBox(const std::vector<uint32_t> *elements);

  // Is `name` a scene to spread (loading.dat: the VS screen's player labels)?
  bool IsSpreadScene(const std::string &name);

  // The shift for a display aspect (0 when not wider than 16:9)
  inline float ShiftFor(float aspect)
  {
    const float s = aspect / (16.0f / 9.0f);
    return s > 1.0f ? 0.5f * (s - 1.0f) : 0.0f;
  }
}
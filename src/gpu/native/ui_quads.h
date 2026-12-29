// Separate UI quads from edge-aligned layers so they fit the 16:9 area on taller screens.

#pragma once

#include <algorithm>
#include <array>
#include <cstdint>

namespace sst::native::ui_quads
{
  constexpr uint32_t kMax = 16;

  struct Box
  {
    float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f;

    void Add(float x, float y)
    {
      x0 = std::min(x0, x), x1 = std::max(x1, x), y0 = std::min(y0, y), y1 = std::max(y1, y);
    }
  };

  // Bitmask of quads not connected to the top or bottom edge (clip space).
  inline uint32_t Loose(const std::array<Box, kMax> &boxes, uint32_t count)
  {
    constexpr float kEdge = 0.98f, kGap = 0.004f; // Edge and gap tolerances
    count = std::min(count, kMax);
    uint32_t held = 0;

    for (uint32_t i = 0; i < count; ++i)
      if (boxes[i].y0 <= -kEdge || boxes[i].y1 >= kEdge)
        held |= 1u << i;

    for (bool more = held != 0; more;)
    {
      more = false;

      for (uint32_t i = 0; i < count; ++i)
      {
        for (uint32_t k = 0; k < count && !((held >> i) & 1); ++k)
        {
          const Box &a = boxes[i], &b = boxes[k];

          if (((held >> k) & 1) && a.x0 <= b.x1 + kGap && b.x0 <= a.x1 + kGap && a.y0 <= b.y1 + kGap && b.y0 <= a.y1 + kGap)
            held |= 1u << i, more = true;
        }
      }
    }

    return held ? ~held & ((1u << count) - 1) : 0;
  }
}
// Planet Superstar touch map (challengemap, 394ED102).
// Drag to pan, tap logos to open missions, or use a controller to select the nearest logo.
// MapScreenCamera (vtable 821040F8): eye +32, look-at +48, targets +256 / +224 (natives 9:140 / 9:122).
// View +64, projection +128 (sub_82246098). Script slot 3 holds the selected logo.

#pragma once

#include <cstdint>

namespace sst::menu::planet
{
  // Reset tracked objects when the map script starts
  void ScriptStarted(uint32_t module);

  // Track logos and camera points by name hash (native 14:4)
  void ObjectFound(uint32_t module, uint32_t name_hash, uint32_t object);

  // Inject navigation and selection events (native 3:6); true if handled
  bool MapRead(uint8_t *base, uint32_t vm, uint32_t result);

  // Frame coordinates; phase 0: down, 1: move, 2: release.
  // One finger pans or flings; two fingers rotate around their midpoint.
  bool Pan(int finger, float fx, float fy, int phase);

  // Handle map taps (16:9 layout x, frame y); suppress A presses
  bool Tap(float lx, float fy);
}
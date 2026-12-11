#pragma once

#include <cstdint>

// The game's heap frees, for the renderer's late writes where a GPU memexport writeback lands frames later, when the game may have freed and reused that memory
namespace sst::heap
{
  // Counts the frees so far
  uint32_t FreeSerial();

  // A block freed since FreeSerial() returned 'serial' overlaps physical
  bool FreedSince(uint32_t serial, uint32_t phys, uint32_t size);
}
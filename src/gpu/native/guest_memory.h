// Is guest memory there to read? While loading, the game can free a buffer or texture a queued draw still points at; reading a decommitted page faults, so the draw is skipped

#pragma once

#include "platform/guest_space.h"

#include <algorithm>
#include <atomic>
#include <cstdint>

namespace sst::native
{
  namespace detail
  {
    inline rex::kernel::GuestAddressSpace *GuestMemory() { return sst::GuestSpace(); }

    // First and last page only: a freed buffer is released whole, and this keeps the per-draw check cheap
    inline bool RangeReadable(rex::kernel::BaseHeap *heap, uint32_t address, uint32_t size)
    {
      const uint32_t last = address + size - 1;
      return heap && heap->QueryRangeAccess(address, address) != rex::memory::PageAccess::kNoAccess && heap->QueryRangeAccess(last, last) != rex::memory::PageAccess::kNoAccess;
    }
  }

  // Physical address (0 - 0x1FFFFFFF, as in fetch constants), checked in the physical heap every physical view (0xA0000000, 0xC0000000, 0xE0000000) allocates from
  //
  // (a 64 KB block found readable stays known as such until any heap's page table changes - sdk/src/kernel/memory.cpp: the locked lookups were ~5% of the render thread)
  inline bool GuestPhysicalReadable(uint32_t physical, uint32_t size)
  {
    if (!size)
      size = 1;

    if (physical >= 0x20000000u || uint64_t(physical) + size > 0x20000000u)
      return false;

    rex::kernel::GuestAddressSpace *memory = detail::GuestMemory();

    if (!memory)
      return true;

    static std::atomic<uint32_t> s_known[0x20000000u >> 16] = {}; // generation + 1 when the whole block was readable then
    const uint32_t generation = rex::kernel::PageTableGeneration() + 1;
    const uint32_t first = physical >> 16, last = (physical + size - 1) >> 16;
    bool known = true;

    for (uint32_t b = first; b <= last && known; ++b)
      known = s_known[b].load(std::memory_order_relaxed) == generation;

    if (known)
      return true;

    rex::kernel::BaseHeap *heap = memory->GetPhysicalHeap();

    for (uint32_t b = first; b <= last; ++b)
    {
      if (s_known[b].load(std::memory_order_relaxed) == generation)
        continue;

      if (detail::RangeReadable(heap, b << 16, 0x10000))
      {
        s_known[b].store(generation, std::memory_order_relaxed);
        continue;
      }

      // (part of the block: the exact part asked about)
      const uint32_t lo = std::max(physical, b << 16), hi = std::min(physical + size, (b + 1) << 16);

      if (!detail::RangeReadable(heap, lo, hi - lo))
        return false;
    }

    return true;
  }

  // Guest virtual address (a physical view such as 0xA0000000 + physical is checked as physical memory)
  inline bool GuestReadable(uint32_t address, uint32_t size)
  {
    if (!size)
      size = 1;

    if (uint64_t(address) + size - 1 > 0xFFFFFFFFull)
      return false;

    rex::kernel::GuestAddressSpace *memory = detail::GuestMemory();

    if (!memory)
      return true;

    if (address >= 0xA0000000u)
    {
      const uint32_t physical = memory->GetPhysicalAddress(address);
      return physical != UINT32_MAX && GuestPhysicalReadable(physical, size);
    }

    return detail::RangeReadable(memory->LookupHeap(address), address, size);
  }
}
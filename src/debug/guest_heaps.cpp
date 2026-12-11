#include "debug/guest_heaps.h"

#include "platform/guest_space.h"

#include <format>

namespace sst::debug
{
  std::string GuestHeapSummary()
  {
    auto *memory = sst::GuestSpace();

    if (!memory)
      return {};

    std::string out = "guest heaps (reserved / committed MB, the span in use):";

    for (const uint32_t start : {0x00000000u, 0x40000000u, 0x7F000000u, 0x80000000u, 0x90000000u, 0xA0000000u, 0xC0000000u, 0xE0000000u})
    {
      auto *heap = memory->LookupHeap(start);

      if (!heap || heap->GetHeapBase() != start)
        continue;

      const uint64_t end = uint64_t(heap->GetHeapBase()) + heap->GetHeapSize();
      uint64_t reserved = 0, committed = 0;
      uint32_t low = 0, high = 0;
      bool any = false;
      uint64_t address = start;
      int guard = 0;

      while (address < end && ++guard < 1000000)
      {
        rex::kernel::HeapAllocation info = {};

        if (!heap->QueryRegionInfo(uint32_t(address), &info) || !info.region_size)
          break;

        if (info.state)
        {
          if (info.state & rex::kernel::kMemoryAllocationCommit)
            committed += info.region_size;
          else
            reserved += info.region_size;

          if (!any)
            low = uint32_t(address);

          high = uint32_t(std::min<uint64_t>(address + info.region_size, end) - 1);
          any = true;
        }

        address = uint64_t(info.base_address) + info.region_size;
      }

      out += std::format(" {:08X}+{}MB: {} / {}", start, heap->GetHeapSize() >> 20, (reserved + committed) >> 20, committed >> 20);
      out += any ? std::format(" ({:08X}-{:08X});", low, high) : std::string(" (unused);");
    }

    out.pop_back();
    return out;
  }
}
#pragma once

// Summary of the app's address space on Apple platforms: mapped / free, the largest free stretch, the biggest users by VM tag (Metal's memory log line, crash reports)

#if defined(__APPLE__)
#include <mach/mach.h>
#include <mach/vm_map.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>

#include <format>

namespace sst::debug
{
  inline const char *VmTagName(uint32_t tag)
  {
    switch (tag)
    {
    case 0:
      return "untagged (exe, guest arena, mmap)";
    case 1:
      return "malloc";
    case 2:
      return "malloc small";
    case 3:
      return "malloc large";
    case 4:
      return "malloc huge";
    case 7:
      return "malloc tiny";
    case 8:
      return "malloc large reusable";
    case 9:
      return "malloc large reused";
    case 11:
      return "malloc nano";
    case 12:
      return "malloc medium";
    case 30:
      return "stacks";
    case 31:
      return "guard pages";
    case 32:
      return "shared pmap";
    case 33:
      return "dylibs";
    case 60:
      return "dyld";
    case 61:
      return "dyld malloc";
    case 74:
      return "libdispatch";
    default:
      return nullptr;
    }
  }

  // Only the part below task_vm_info's max_address counts while beyond it lie Metal's GPU reservations, which ordinary allocations can't use
  inline std::string AddressSpaceSummary()
  {
    task_vm_info_data_t vi = {};
    mach_msg_type_number_t n = TASK_VM_INFO_COUNT;
    uint64_t top = ~0ull;

    if (task_info(mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&vi), &n) == KERN_SUCCESS && n * sizeof(natural_t) >= offsetof(task_vm_info_data_t, max_address) + sizeof(vi.max_address) && vi.max_address)
      top = vi.max_address;

    struct Region
    {
      uint64_t start, size;
      uint32_t tag;
    };

    Region big[16] = {};
    uint64_t by_tag[256] = {};
    uint32_t count_by_tag[256] = {};
    std::pair<uint64_t, uint32_t> stack_sizes[16] = {};
    uint64_t used = 0, free_total = 0, largest_free = 0, largest_at = 0, prev_end = 0, beyond = 0;
    uint32_t regions = 0;
    vm_address_t address = 0;

    for (;;)
    {
      vm_size_t size = 0;
      natural_t depth = 0;
      vm_region_submap_info_data_64_t info = {};
      mach_msg_type_number_t count = VM_REGION_SUBMAP_INFO_COUNT_64;

      if (vm_region_recurse_64(mach_task_self(), &address, &size, &depth, reinterpret_cast<vm_region_recurse_info_t>(&info), &count) != KERN_SUCCESS)
        break;

      const uint64_t start = address, end = uint64_t(address) + size;

      if (end <= start)
        break;

      if (start >= top)
      {
        beyond += size;
        address = vm_address_t(end);
        continue;
      }

      const uint64_t clipped = std::min(end, top) - start;

      if (prev_end && start > prev_end)
      {
        const uint64_t gap = start - prev_end;
        free_total += gap;

        if (gap > largest_free)
        {
          largest_free = gap;
          largest_at = prev_end;
        }
      }

      used += clipped;
      by_tag[info.user_tag & 255] += clipped;
      ++count_by_tag[info.user_tag & 255];

      if ((info.user_tag & 255) == 30)
      {
        for (auto &[sz, cnt] : stack_sizes)
        {
          if (sz == clipped || !sz)
          {
            sz = clipped;
            ++cnt;
            break;
          }
        }
      }
      prev_end = std::min(end, top);
      ++regions;

      // 16 biggest regions
      Region r{start, clipped, uint32_t(info.user_tag & 255)};

      for (Region &b : big)
      {
        if (r.size > b.size)
          std::swap(r, b);
      }

      address = vm_address_t(end);
    }

    if (top != ~0ull && top > prev_end)
    {
      const uint64_t gap = top - prev_end;
      free_total += gap;

      if (gap > largest_free)
      {
        largest_free = gap;
        largest_at = prev_end;
      }
    }

    std::pair<uint64_t, uint32_t> tags[256];

    for (uint32_t i = 0; i < 256; ++i)
      tags[i] = {by_tag[i], i};

    std::sort(std::begin(tags), std::end(tags), [](const auto &a, const auto &b)
              { return a.first > b.first; });

    auto tag_name = [](uint32_t tag)
    {
      const char *name = VmTagName(tag);
      return name ? std::string(name) : std::format("tag {}", tag);
    };

    std::string out = std::format("address space below {:#x}: {} MB mapped in {} regions, {} MB free (largest free stretch {} MB at {:#x}); {} MB mapped beyond; by tag:", top, used >> 20, regions, free_total >> 20, largest_free >> 20, largest_at, beyond >> 20);

    for (int i = 0; i < 10 && tags[i].first >= (8ull << 20); ++i)
      out += std::format(" {} {} MB in {},", tag_name(tags[i].second), tags[i].first >> 20, count_by_tag[tags[i].second]);

    out.back() = ';';
    out += " stack regions:";

    for (const auto &[sz, cnt] : stack_sizes)
    {
      if (cnt)
        out += std::format(" {} x {} KB,", cnt, sz >> 10);
    }

    out.back() = ';';
    out += " biggest regions:";

    for (const Region &b : big)
    {
      if (b.size)
        out += std::format(" {:#x} {} MB ({}),", b.start, b.size >> 20, tag_name(b.tag));
    }

    if (out.back() == ',')
      out.pop_back();

    return out;
  }
}
#endif
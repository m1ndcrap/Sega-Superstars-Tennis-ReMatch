// Check large allocations (64 KB+) before the game allocator can dereference null. Fall back to physical memory outside the heap if no block fits or the list is broken. Log heap stats for 8 MB+ requests.
// 64-byte block header: +0 next, +4 prev, +8 size, +12 free flag, +16 serial. Heap: +0 first block, +4 end, +12 lowest free, +16 highest free.

#include "menu/guest.h"

#include "game/court_data.h"
#include "game/heap_frees.h"

#include "platform/cvars.h"
#include <rex/logging/log_category.h>
#include <rex/ppc/context.h>
#include <rex/ppc/recompiled_code.h>
#include "platform/guest_space.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>

#include <format>

SST_CVAR(bool, heap_check, true, "Game heap: check the block list after every allocation / free (logs where it first breaks); a free of a block with a broken header is skipped instead of crashing");
SST_CVAR(bool, heap_guard, true, "Game heap: a big allocation (64 KB+) that no free block of the game's heap fits - which crashes the game's allocator - comes from memory outside the heap instead (logged)");

extern "C" void __imp__sub_821503D8(PPCContext &__restrict, uint8_t *);
extern "C" void __imp__sub_821505F8(PPCContext &__restrict, uint8_t *);
extern "C" void __imp__sub_821502A8(PPCContext &__restrict, uint8_t *);
extern "C" void __imp__sub_822C94B8(PPCContext &__restrict, uint8_t *);
extern "C" void __imp__sub_821747F0(PPCContext &__restrict, uint8_t *);

namespace
{
  using sst::menu::GuestPtr;
  using sst::menu::Load32;
  using sst::menu::Store32;

  constexpr uint32_t kCheckMin = 64u << 10; // Smaller requests use small-block pools
  constexpr uint32_t kStatsMin = 8u << 20;
  constexpr uint32_t kMaxSteps = 1u << 20; // Treat longer lists as broken (possible loop)

  struct Block
  {
    uint32_t next, prev, size, free;
  };

  Block Read(uint8_t *base, uint32_t b)
  {
    return {Load32(base, b), Load32(base, b + 4), Load32(base, b + 8), Load32(base, b + 12)};
  }

  struct Range
  {
    uint32_t lo, hi;

    bool Has(uint32_t b) const { return b >= lo && b < hi && hi - b >= 64 && (b & 3) == 0; }
  };

  Range HeapRange(uint8_t *base, uint32_t heap) { return {Load32(base, heap), Load32(base, heap + 4)}; }

  enum class Fit
  {
    kYes,
    kNo,
    kBroken,
  };

  // Bottom-up search (sub_821503D8, alignment > 64)
  Fit FitsBottomUp(uint8_t *base, uint32_t heap, uint32_t size, uint32_t align)
  {
    const Range r = HeapRange(base, heap);
    const uint32_t want = (size + 63) & ~63u;
    uint32_t b = Load32(base, heap + 12);

    for (uint32_t steps = 0; b; ++steps)
    {
      if (!r.Has(b) || steps > kMaxSteps)
        return Fit::kBroken;

      const Block k = Read(base, b);

      if (k.free && k.size >= want)
      {
        const uint32_t data = (b + align + 63) & ~(align - 1);
        const uint32_t lead = data - b - 64;

        if (k.size >= lead + want)
          return Fit::kYes;
      }

      b = k.next;
    }

    return Fit::kNo;
  }

  // Small-alignment search (sub_82150010, alignment <= 64)
  Fit FitsSmallAlign(uint8_t *base, uint32_t heap, uint32_t size)
  {
    const Range r = HeapRange(base, heap);
    const uint32_t want = ((size + 63) & ~63u) + 128;
    uint32_t b = Load32(base, heap + 12);

    for (uint32_t steps = 0; b; ++steps)
    {
      if (!r.Has(b) || steps > kMaxSteps)
        return Fit::kBroken;

      const Block k = Read(base, b);

      if (k.free && k.size >= want)
        return Fit::kYes;

      b = k.next;
    }

    return Fit::kNo;
  }

  // Top-down search (sub_821505F8, alignment > 63)
  Fit FitsTopDown(uint8_t *base, uint32_t heap, uint32_t size, uint32_t align)
  {
    const Range r = HeapRange(base, heap);
    const uint32_t want = (size + 63) & ~63u;
    uint32_t b = Load32(base, heap + 16);

    for (uint32_t steps = 0; b; ++steps)
    {
      if (!r.Has(b) || steps > kMaxSteps)
        return Fit::kBroken;

      const Block k = Read(base, b);

      if (k.free && k.size >= want)
      {
        const uint32_t end = k.next ? k.next : r.hi;
        const uint32_t start = ((end - want) & ~(align - 1)) - 64;

        if (b + 64 < start)
          return Fit::kYes;
      }

      b = k.prev;
    }

    return Fit::kNo;
  }

  struct Stats
  {
    uint32_t blocks = 0, free_blocks = 0, largest = 0;
    uint64_t free = 0, used = 0;
    uint32_t last = 0; // Last block
    uint32_t gaps = 0; // Noncontiguous blocks
    uint32_t first_gap = 0;
    bool broken = false;
  };

  Stats Walk(uint8_t *base, uint32_t heap)
  {
    Stats s;
    const Range r = HeapRange(base, heap);

    for (uint32_t b = r.lo; b; ++s.blocks)
    {
      if (!r.Has(b) || s.blocks > kMaxSteps)
      {
        s.broken = true;
        break;
      }

      const Block k = Read(base, b);
      s.last = b;

      if (k.free)
      {
        ++s.free_blocks;
        s.free += k.size;
        s.largest = std::max(s.largest, k.size);
      }
      else
      {
        s.used += k.size;
      }

      // Check that adjacent blocks are contiguous
      if (k.next && k.next != b + 64 + k.size && !s.gaps++)
        s.first_gap = b;

      b = k.next;
    }

    return s;
  }

  std::string Callers(uint8_t *base, const PPCContext &ctx)
  {
    // Stack back chain at SP; saved caller LR at previous frame - 8
    std::string out = std::format("{:08X}", uint32_t(ctx.lr));
    uint32_t sp = ctx.r1.u32;

    for (int i = 0; i < 5; ++i)
    {
      if (sp < 0x70000000u || sp >= 0x80000000u)
        break;

      const uint32_t prev = Load32(base, sp);

      if (prev <= sp || prev >= 0x80000000u)
        break;

      out += std::format(" < {:08X}", Load32(base, prev - 8));
      sp = prev;
    }

    return out;
  }

  std::string StatsText(const Stats &s)
  {
    return std::format("{:.1f} MB free in {} blocks (largest {:.1f} MB), {:.1f} MB used in {} blocks{}{}", double(s.free) / (1 << 20), s.free_blocks, double(s.largest) / (1 << 20), double(s.used) / (1 << 20), s.blocks - s.free_blocks, s.gaps ? std::format(", {} not followed by the next (first {:08X})", s.gaps, s.first_gap) : "", s.broken ? std::format("; the block list is BROKEN after {:08X}", s.last) : "");
  }

  // External allocations: data address -> allocated region
  std::mutex g_mutex;
  std::unordered_map<uint32_t, uint32_t> g_outside;
  std::atomic<uint32_t> g_outside_count{0};
  std::atomic<uint32_t> g_logged{0};

  uint32_t AllocOutside(uint8_t *base, uint32_t size, uint32_t align)
  {
    auto *memory = sst::GuestSpace();

    if (!memory)
      return 0;

    // Align data and leave room for the header
    const uint32_t lead = std::max(align, 64u);
    const uint32_t total = (lead + size + 4095) & ~4095u;
    uint32_t region = 0;

    for (const uint32_t page : {4096u, 64u << 10})
    {
      auto *heap = memory->LookupHeapByType(true, page);

      if (heap && heap->Alloc((total + page - 1) & ~(page - 1), std::max(align, page), rex::kernel::kMemoryAllocationReserve | rex::kernel::kMemoryAllocationCommit, rex::kernel::kMemoryProtectRead | rex::kernel::kMemoryProtectWrite, false, &region) && region)
        break;

      region = 0;
    }

    if (!region)
      return 0;

    const uint32_t data = region + lead;
    std::memset(GuestPtr(base, data - 64), 0, 64);
    Store32(base, data - 64 + 8, (size + 63) & ~63u);

    {
      std::lock_guard lock(g_mutex);
      g_outside[data] = region;
    }

    g_outside_count.fetch_add(1);
    return data;
  }

  // False if not an external allocation
  bool FreeOutside(uint32_t data)
  {
    if (!g_outside_count.load(std::memory_order_relaxed))
      return false;

    uint32_t region;

    {
      std::lock_guard lock(g_mutex);
      auto it = g_outside.find(data);

      if (it == g_outside.end())
        return false;

      region = it->second;
      g_outside.erase(it);
    }

    g_outside_count.fetch_sub(1);

    if (auto *memory = sst::GuestSpace())
    {
      if (auto *heap = memory->LookupHeap(region))
        heap->Release(region);
    }

    return true;
  }

  // Detect corrupted block headers after allocator operations.
  // Log the first break and surrounding operations; leak invalid blocks rather than crash on free.

  std::string HeaderText(uint8_t *base, uint32_t h)
  {
    std::string t = std::format("{:08X}:", h);

    for (int i = 0; i < 8; ++i)
      t += std::format(" {:08X}", Load32(base, h + 4 * i));

    const std::string file = sst::court::GpuFileAt(h & 0x1FFFFFFFu), before = sst::court::GpuFileAt((h - 4) & 0x1FFFFFFFu);
    return t + (file.empty() ? "" : std::format(" (in {}'s GPU data)", file)) + (!before.empty() && before != file ? std::format(" (just after {}'s GPU data)", before) : "");
  }

  struct HeapCheck
  {
    std::string last_op;
    bool broken = false;
    uint32_t reports = 0;
    std::string ops[16]; // Recent operations
    uint32_t op_count = 0, skipped = 0;
  };

  std::mutex g_check_mutex;
  std::unordered_map<uint32_t, HeapCheck> g_checks;

  void Check(uint8_t *base, uint32_t heap, std::string op)
  {
    if (!sst::cvars::heap_check.Get() || !heap)
      return;

    std::lock_guard lock(g_check_mutex);
    HeapCheck &c = g_checks[heap];

    // Recheck broken lists every 256 operations to limit traversal cost
    if (c.broken && (++c.skipped & 255))
    {
      c.ops[c.op_count++ % 16] = op;
      c.last_op = std::move(op);
      return;
    }

    const Stats st = Walk(base, heap);
    const bool bad = st.broken || st.gaps;

    if (bad && !c.broken && c.reports < 8)
    {
      ++c.reports;
      std::string recent;

      for (uint32_t i = c.op_count > 16 ? c.op_count - 16 : 0; i < c.op_count; ++i)
        recent += "; " + c.ops[i % 16];

      REXLOG_WARN("[sst-heap] heap {:08X}: the block list BROKE between \"{}\" and \"{}\": {}. Last block reached {}{}. Operations before{}", heap, c.last_op, op, StatsText(st), HeaderText(base, st.last), st.gaps ? std::format(", first block not followed by its next {}", HeaderText(base, st.first_gap)) : std::string(), recent);
    }
    else if (!bad && c.broken)
    {
      REXLOG_INFO("[sst-heap] heap {:08X}: the block list is whole again after \"{}\"", heap, op);
    }

    c.broken = bad;
    c.ops[c.op_count++ % 16] = op;
    c.last_op = std::move(op);
  }

  // Validate allocated header and reciprocal links within the heap
  bool HeaderSane(uint8_t *base, uint32_t heap, uint32_t h)
  {
    const Range r = HeapRange(base, heap);

    if (!r.Has(h))
      return true; // Outside this heap; let the game handle it

    const Block k = Read(base, h);

    if (k.free || (k.prev && (!r.Has(k.prev) || Load32(base, k.prev) != h)) || (k.next && (!r.Has(k.next) || Load32(base, k.next + 4) != h)))
      return false;

    return !k.next || k.next == h + 64 + k.size;
  }

  // Small-block pools (sub_821502A8): 20-byte records from [heap + 0x3024] to [+0x3028], starting with begin and end.
  bool InPool(uint8_t *base, uint32_t heap, uint32_t p)
  {
    const uint32_t b = Load32(base, heap + 0x3024), e = Load32(base, heap + 0x3028);

    for (uint32_t r = b, n = 0; r && r < e && n < 4096; r += 20, ++n)
    {
      if (p >= Load32(base, r) && p < Load32(base, r + 4))
        return true;
    }

    return false;
  }

  // Last 8192 frees, including pools: physical [begin, end) by serial (heap_frees.h)
  struct Freed
  {
    uint32_t serial, begin, end;
  };

  std::mutex g_freed_mutex;
  constexpr uint32_t kFreedKept = 8192;
  Freed g_freed[kFreedKept] = {};
  std::atomic<uint32_t> g_free_serial{0};

  void NoteFree(uint32_t data, uint32_t size)
  {
    std::lock_guard lock(g_freed_mutex);
    const uint32_t serial = g_free_serial.load(std::memory_order_relaxed) + 1;
    const uint32_t phys = (data - 64) & 0x1FFFFFFFu;
    g_freed[serial % kFreedKept] = {serial, phys, phys + 64 + size};
    g_free_serial.store(serial, std::memory_order_release);
  }

  // Record freed pool range [p, p + chunk size)
  void NotePoolFree(uint32_t p, uint32_t chunk)
  {
    std::lock_guard lock(g_freed_mutex);
    const uint32_t serial = g_free_serial.load(std::memory_order_relaxed) + 1;
    const uint32_t phys = p & 0x1FFFFFFFu;
    g_freed[serial % kFreedKept] = {serial, phys, phys + std::max(chunk, 4u)};
    g_free_serial.store(serial, std::memory_order_release);
  }

  // Pool chunk size (0 if not pooled)
  uint32_t PoolChunk(uint8_t *base, uint32_t heap, uint32_t p)
  {
    const uint32_t b = Load32(base, heap + 0x3024), e = Load32(base, heap + 0x3028);

    for (uint32_t r = b, n = 0; r && r < e && n < 4096; r += 20, ++n)
    {
      if (p >= Load32(base, r) && p < Load32(base, r + 4))
        return Load32(base, r + 8);
    }

    return 0;
  }

  // True if fallback allocation succeeded (ctx.r3 set)
  bool Guard(PPCContext &ctx, uint8_t *base, Fit (*fits)(uint8_t *, uint32_t, uint32_t, uint32_t), const char *which)
  {
    const uint32_t heap = ctx.r3.u32, size = ctx.r4.u32, align = ctx.r5.u32;

    if (!sst::cvars::heap_guard.Get() || size < kCheckMin || !heap)
      return false;

    if (size >= kStatsMin && g_logged.load() < 64)
    {
      g_logged.fetch_add(1);
      REXLOG_INFO("[sst-heap] heap {:08X}: {:.1f} MB asked for (alignment {:X}, {}; callers {}); {}", heap, double(size) / (1 << 20), align, which, Callers(base, ctx), StatsText(Walk(base, heap)));
    }

    const Fit fit = fits(base, heap, size, align);

    if (fit == Fit::kYes)
      return false;

    const uint32_t data = AllocOutside(base, size, align);

    REXLOG_WARN("[sst-heap] heap {:08X}: {} for {:.2f} MB (alignment {:X}, callers {}); {}; {}", heap, fit == Fit::kNo ? "no free block is big enough" : "the block list is broken", double(size) / (1 << 20), align, Callers(base, ctx), StatsText(Walk(base, heap)), data ? std::format("given {:08X} from outside the heap ({} such blocks held)", data, g_outside_count.load()) : std::string("no memory outside the heap either - the game's allocator will crash"));

    if (!data)
      return false;

    ctx.r3.u64 = data;
    return true;
  }
}

extern "C" REX_FUNC(sub_821503D8)
{
  const uint32_t size = ctx.r4.u32, heap = ctx.r3.u32, lr = uint32_t(ctx.lr);
  struct After
  {
    uint8_t *base;
    PPCContext &ctx;
    uint32_t heap, size, lr;
    ~After()
    {
      if (ctx.r3.u32 && sst::cvars::heap_check.Get() && !InPool(base, heap, ctx.r3.u32))
        Check(base, heap, std::format("alloc {:X} bytes -> {:08X} (from {:08X})", size, ctx.r3.u32, lr));
    }
  } after{base, ctx, heap, size, lr};

  // Use sub_82150010 search for alignment <= 64
  if (ctx.r5.u32 <= 64 ? Guard(ctx, base, [](uint8_t *b, uint32_t h, uint32_t s, uint32_t)
                               { return FitsSmallAlign(b, h, s); }, "bottom up")
                       : Guard(ctx, base, FitsBottomUp, "bottom up"))
  {
    sst::court::NoteAllocation(size, ctx.r3.u32);
    return;
  }

  __imp__sub_821503D8(ctx, base);
  sst::court::NoteAllocation(size, ctx.r3.u32); // Track court .gog GPU data allocation
}

extern "C" REX_FUNC(sub_821505F8)
{
  // Alignment <= 63 uses sub_821500F8 (unchecked)
  const uint32_t size = ctx.r4.u32, heap = ctx.r3.u32, lr = uint32_t(ctx.lr);
  struct After
  {
    uint8_t *base;
    PPCContext &ctx;
    uint32_t heap, size, lr;
    ~After()
    {
      if (ctx.r3.u32 && sst::cvars::heap_check.Get() && !InPool(base, heap, ctx.r3.u32))
        Check(base, heap, std::format("alloc {:X} bytes from the top -> {:08X} (from {:08X})", size, ctx.r3.u32, lr));
    }
  } after{base, ctx, heap, size, lr};

  if (ctx.r5.u32 > 63 && Guard(ctx, base, FitsTopDown, "top down"))
  {
    sst::court::NoteAllocation(size, ctx.r3.u32);
    return;
  }

  __imp__sub_821505F8(ctx, base);
  sst::court::NoteAllocation(size, ctx.r3.u32);
}

extern "C" REX_FUNC(sub_821502A8)
{
  if (ctx.r4.u32 && FreeOutside(ctx.r4.u32))
  {
    ctx.r3.u64 = 1;
    return;
  }

  const uint32_t heap = ctx.r3.u32, p = ctx.r4.u32, lr = uint32_t(ctx.lr);

  if (sst::cvars::heap_check.Get() && heap && p && !InPool(base, heap, p) && !HeaderSane(base, heap, p - 64))
  {
    static std::atomic<int> s_logged{0};

    if (s_logged.fetch_add(1) < 16)
      REXLOG_WARN("[sst-heap] heap {:08X}: free of {:08X} (from {:08X}) skipped - its header is broken ({}); the block is leaked instead of crashing the game's free", heap, p, lr, HeaderText(base, p - 64));

    ctx.r3.u64 = 1;
    return;
  }

  const bool pooled = !heap || !p || InPool(base, heap, p);

  if (!pooled)
  {
    NoteFree(p, Load32(base, p - 64 + 8));
    sst::court::NoteGpuBlockFreed(p & 0x1FFFFFFFu); // Track freed GPU file data
  }
  else if (heap && p >= 0xA0000000u) // Physical pool chunks may hold memexport output
    NotePoolFree(p, PoolChunk(base, heap, p));

  __imp__sub_821502A8(ctx, base);

  if (!pooled && sst::cvars::heap_check.Get())
    Check(base, heap, std::format("free {:08X} (from {:08X})", p, lr));
}

// Intercept XMemFree(pointer, attributes) for external heap allocations.
extern "C" REX_FUNC(sub_822C94B8)
{
  if (ctx.r3.u32 && FreeOutside(ctx.r3.u32))
    return;

  __imp__sub_822C94B8(ctx, base);
}

uint32_t sst::heap::FreeSerial()
{
  return g_free_serial.load(std::memory_order_acquire);
}

bool sst::heap::FreedSince(uint32_t serial, uint32_t phys, uint32_t size)
{
  std::lock_guard lock(g_freed_mutex);
  const uint32_t now = g_free_serial.load(std::memory_order_relaxed);

  if (now == serial)
    return false;

  if (now - serial > kFreedKept)
    return true;

  for (uint32_t s = serial + 1; s - serial <= now - serial; ++s)
  {
    const Freed &f = g_freed[s % kFreedKept];

    if (f.serial == s && phys < f.end && f.begin < phys + size)
      return true;
  }

  return false;
}

// Pool allocator sub_821747F0(pools, size, alignment): 20-byte records with +0 begin, +4 end, +8 chunk size, +16 free list head. Truncate and log lists with out-of-pool heads or links before allocation.
namespace
{
  uint32_t g_pool_repairs = 0;

  bool InRecord(uint32_t p, uint32_t begin, uint32_t end, uint32_t size)
  {
    return p >= begin && p < end && (p & 3) == 0 && (!size || end - p >= size);
  }

  void RepairPools(uint8_t *base, uint32_t pools)
  {
    if (!pools || pools < 0x10000 || !Load32(base, pools + 8))
      return;

    const uint32_t first = Load32(base, pools), last = Load32(base, pools + 4);

    for (uint32_t r = first, n = 0; r && r < last && n < 4096; r += 20, ++n)
    {
      const uint32_t begin = Load32(base, r), end = Load32(base, r + 4), size = Load32(base, r + 8), head = Load32(base, r + 16);

      if (!head || end <= begin)
        continue;

      const char *what = nullptr;
      uint32_t at = 0;

      if (!InRecord(head, begin, end, size))
      {
        what = "its free list's head is outside the pool";
        at = r + 16;
      }
      else if (const uint32_t next = Load32(base, head); next && !InRecord(next, begin, end, size))
      {
        what = "a free chunk's link points outside the pool";
        at = head;
      }

      if (!what)
        continue;

      if (g_pool_repairs++ < 16)
      {
        std::string bytes;

        if (InRecord(head, begin, end, size))
        {
          for (uint32_t i = 0; i < 32; i += 4)
            bytes += std::format(" {:08X}", Load32(base, head + i));
        }

        REXLOG_WARN("[sst-heap] pools {:08X}: the {}-byte pool {:08X}-{:08X}: {} (head {:08X}, link {:08X}{}) - its free list ends there (the rest of its free chunks unused); first bytes of the head chunk:{}",
                    pools, size, begin, end, what, head, InRecord(head, begin, end, size) ? Load32(base, head) : 0, "", bytes.empty() ? " (not readable)" : bytes);
      }

      Store32(base, at, 0);
    }
  }
}

extern "C" REX_FUNC(sub_821747F0)
{
  if (sst::cvars::heap_check.Get())
    RepairPools(base, ctx.r3.u32);

  __imp__sub_821747F0(ctx, base);
}
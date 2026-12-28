// Skip excluded shadow casters before issuing draws (shadow_skip.h)

#include "gpu/native/shadow_skip.h"

#include "game/court_data.h"
#include "game/mode.h"
#include "gpu/native/guest_memory.h"
#include "gpu/native/object_cull.h"

#include "platform/cvars.h"
#include <rex/logging/log_category.h>
#include <rex/ppc/context.h>
#include "platform/guest_space.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>
#include <format>
#include <mutex>
#include <unordered_map>
#include <vector>

SST_CVAR(bool, shadow_skip, true, "Battery: shadow casters the renderer leaves out (SHADOWS LOW / MEDIUM: the court's) aren't issued at all - dropped before capture and before D3D's own draw, and an engine object draw that issued only those is skipped whole the next time");
SST_CVAR(bool, shadow_skip_objects, true, "Battery, with sst_shadow_skip: skip the engine's whole object draw (its constants, matrices, streams) when it issued only left-out court casters last time");
SST_CVAR(bool, shadow_skip_skinned_objects, true, "Battery, with sst_shadow_skip_objects: also skip whole the object draws that issued only left-out skinned casters (the crowd with SHADOWS LOW, OutRun's crowd, tree pieces)");
SST_CVAR(bool, shadow_skip_d3d, true, "Battery, with sst_shadow_skip: a dropped draw skips D3D's own DrawIndexedVertices too (the command buffer it writes isn't drawn by the native renderer)");
SST_CVAR(bool, crowd_cull, true, "Battery: the engine's skinned-object draws (crowds, animated scenery) get the view test its static ones have - wholly off the screen, not drawn");
SST_CVAR(bool, object_cull, true, "Before the engine's object draw: skip it when every mesh is outside the view. The engine finds that out itself, but builds the view's planes for each object first");
SST_CVAR(double, crowd_cull_margin, 1.5, "Battery, sst_crowd_cull: the object's bounding sphere's radius is taken this many times larger for the test (its animation may reach past the sphere it was given)");
SST_CVAR_DECLARE(int32_t, shadow_quality);

// Engine functions for world matrix, frustum, bounding sphere, transform and visibility test
extern "C" void sub_822D0F48(PPCContext &__restrict, uint8_t *);
extern "C" void sub_82123B20(PPCContext &__restrict, uint8_t *);
extern "C" void sub_8212B480(PPCContext &__restrict, uint8_t *);
extern "C" void sub_8212B340(PPCContext &__restrict, uint8_t *);
extern "C" void sub_82174B70(PPCContext &__restrict, uint8_t *);

namespace sst::native::shadow_skip
{
  namespace
  {
    // D3D bound objects (renderer_internal.h kDev*)
    constexpr uint32_t kDevIndices = 0x3094, kDevRT0 = 0x3098, kDevDepth = 0x30A8, kDevVS = 0x3198;

    inline const uint8_t *GuestPtr(const uint8_t *base, uint32_t addr)
    {
      return base + addr + rex::memory::detail::PhysicalHostOffset(addr);
    }

    inline uint32_t Be32(const uint8_t *base, uint32_t addr)
    {
      uint32_t v;
      std::memcpy(&v, GuestPtr(base, addr), 4);
      return std::byteswap(v);
    }

    inline uint64_t Mix(uint64_t h, uint64_t v)
    {
      h ^= v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
      h ^= h >> 31;
      h *= 0xBF58476D1CE4E5B9ull;
      h ^= h >> 29;
      return h;
    }

    // Open addressing: one writer (render: draws, game: objects), lock-free readers. Clear at 75% capacity. Tag sets bit 2 and clears bits 0-1; bit 0 stores skinned flag.
    template <size_t N>
    struct KeyTable
    {
      std::array<std::atomic<uint64_t>, N> slots{};
      size_t used = 0; // Writer only

      static uint64_t Tag(uint64_t key) { return (key | 4) & ~uint64_t(3); }

      void Insert(uint64_t key, bool flag)
      {
        const uint64_t tag = Tag(key);

        if (used >= N * 3 / 4)
        {
          for (auto &s : slots)
            s.store(0, std::memory_order_relaxed);

          used = 0;
        }

        for (size_t i = 0, at = size_t(key >> 17) & (N - 1); i < 32; ++i, at = (at + 1) & (N - 1))
        {
          const uint64_t cur = slots[at].load(std::memory_order_relaxed);

          if ((cur & ~uint64_t(3)) == tag)
            return;

          if (!cur)
          {
            slots[at].store(tag | (flag ? 1 : 0), std::memory_order_release);
            ++used;
            return;
          }
        }
      }

      // 0 if absent, otherwise stored value
      uint64_t Find(uint64_t key) const
      {
        const uint64_t tag = Tag(key);

        for (size_t i = 0, at = size_t(key >> 17) & (N - 1); i < 32; ++i, at = (at + 1) & (N - 1))
        {
          const uint64_t cur = slots[at].load(std::memory_order_acquire);

          if (!cur)
            return 0;

          if ((cur & ~uint64_t(3)) == tag)
            return cur;
        }

        return 0;
      }
    };

    KeyTable<16384> g_draws;  // Excluded casters (render thread)
    KeyTable<8192> g_objects; // Skipped objects (game thread)

    std::atomic<uint32_t> g_device{0}, g_shadow_rt0{0}, g_shadow_target{0}, g_shadow_depth{0};
    std::atomic<uint64_t> g_outside{0}, g_outside_asked{0};
    std::atomic<uint64_t> g_cull_ns{0}, g_cull_checked{0}, g_cull_culled{0}, g_cull_shadow_pass{0}, g_cull_other{0};

    // Guest addresses from sub_8212B550 / 8212B6E8: render globals (sphere transform +36), camera, identity matrix and frustum
    constexpr uint32_t kRenderGlobals = 0x82DB7FF0, kViewCamera = 0x82B6AB10, kIdentity = 0x82F72880, kFrustum = 0x82DB8820;

    // Game thread writes; stats thread reads and resets
    std::atomic<uint64_t> g_dropped{0}, g_dropped_skinned{0}, g_checked{0}, g_objects_skipped{0}, g_objects_published{0}, g_object_calls{0};
    std::atomic<uint64_t> g_shadow_ns{0}, g_other_ns{0}, g_shadow_calls{0}, g_other_calls{0};

    // Active object draw (game render thread)
    struct Frame
    {
      uint32_t fn = 0, rt0 = 0;
      uint64_t key = 0;
      uint32_t dropped = 0, dropped_skinned = 0, kept = 0;
      std::chrono::steady_clock::time_point t0;
      bool tracked = false, timed = false;
    };

    constexpr int kMaxDepth = 8;
    thread_local Frame t_frames[kMaxDepth];
    thread_local int t_depth = 0;
  }

  uint64_t Generation()
  {
    uint64_t h = Mix(0x5AD0, sst::court::CourtLoads());
    h = Mix(h, (uint64_t(sst::game::MissionMode()) << 1) | uint64_t(sst::game::PlanetMap()));
    return Mix(h, uint64_t(uint32_t(sst::cvars::shadow_quality.Get())));
  }

  bool Enabled()
  {
    // LOW / MEDIUM exclude court casters; OFF uses another path, HIGH excludes none
    const int q = sst::cvars::shadow_quality.Get();
    return sst::cvars::shadow_skip.Get() && q >= 1 && q <= 2;
  }

  uint64_t DrawKey(uint32_t rt0, uint32_t depth, uint32_t indices, uint32_t vs, uint32_t prim, uint32_t base_vertex, uint32_t start, uint32_t count, uint64_t generation)
  {
    uint64_t h = Mix(generation, (uint64_t(rt0) << 32) | depth);
    h = Mix(h, (uint64_t(indices) << 32) | vs);
    h = Mix(h, (uint64_t(prim) << 32) | base_vertex);
    return Mix(h, (uint64_t(start) << 32) | count);
  }

  void PublishDraw(uint64_t key, bool skinned)
  {
    g_draws.Insert(key, skinned);
  }

  bool DropDraw(const uint8_t *base, uint32_t device, uint32_t prim, uint32_t base_vertex, uint32_t start, uint32_t count, [[maybe_unused]] const PPCContext &ctx)
  {
    g_device.store(device, std::memory_order_relaxed);

    if (!Enabled() || device < 0x40000000u)
      return false;

    const uint32_t rt0 = Be32(base, device + kDevRT0);
    const uint64_t key = DrawKey(rt0, Be32(base, device + kDevDepth), Be32(base, device + kDevIndices), Be32(base, device + kDevVS), prim, base_vertex, start, count, Generation());
    g_checked.fetch_add(1, std::memory_order_relaxed);
    const uint64_t found = g_draws.Find(key);

    if (!found)
    {
      return false;
    }

    const bool skinned = found & 1;
    g_shadow_rt0.store(rt0, std::memory_order_relaxed);
    g_dropped.fetch_add(1, std::memory_order_relaxed);

    if (skinned)
      g_dropped_skinned.fetch_add(1, std::memory_order_relaxed);

    if (t_depth > 0)
      ++(skinned ? t_frames[t_depth - 1].dropped_skinned : t_frames[t_depth - 1].dropped);

    return true;
  }

  void NoteIssued()
  {
    if (t_depth > 0)
      ++t_frames[t_depth - 1].kept;
  }

  bool Enter(uint32_t fn, const PPCContext &ctx, const uint8_t *base)
  {
    if (t_depth >= kMaxDepth)
    {
      ++t_depth; // Beyond tracking depth; Exit only decrements
      return true;
    }

    Frame &f = t_frames[t_depth++];
    f = {};
    f.fn = fn;
    static thread_local uint32_t t_calls = 0;
    f.timed = (++t_calls & 15) == 0; // (one in 16: the clock is read twice)

    if (f.timed)
      f.t0 = std::chrono::steady_clock::now();

    f.tracked = true;
    g_object_calls.fetch_add(1, std::memory_order_relaxed);
    const uint32_t device = g_device.load(std::memory_order_relaxed);

    if (!Enabled() || device < 0x40000000u)
      return true;

    // Key: function, object address and first 16 bytes, arguments and bound target
    const uint32_t obj = ctx.r3.u32;
    f.rt0 = Be32(base, device + kDevRT0);
    uint64_t h = Mix(Generation(), (uint64_t(fn) << 32) | f.rt0);
    h = Mix(h, (uint64_t(obj) << 32) | ctx.r4.u32);
    h = Mix(h, (uint64_t(ctx.r5.u32) << 32) | ctx.r6.u32);

    if (obj >= 0x40000000u && !(obj & 3) && GuestReadable(obj, 16))
    {
      h = Mix(h, (uint64_t(Be32(base, obj)) << 32) | Be32(base, obj + 4));
      h = Mix(h, (uint64_t(Be32(base, obj + 8)) << 32) | Be32(base, obj + 12));
    }
    else
      return true; // Unknown object: do not skip

    f.key = h;

    if (sst::cvars::shadow_skip_objects.Get() && g_objects.Find(h))
    {
      // Count skipped object as a dropped draw for its caller
      g_objects_skipped.fetch_add(1, std::memory_order_relaxed);
      --t_depth;

      if (t_depth > 0)
        ++t_frames[t_depth - 1].dropped;

      return false;
    }

    return true;
  }

  void Exit()
  {
    if (t_depth <= 0)
      return;

    if (t_depth > kMaxDepth)
    {
      --t_depth;
      return;
    }

    Frame &f = t_frames[--t_depth];

    if (!f.tracked)
      return;

    const uint64_t ns = f.timed ? 16 * uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - f.t0).count()) : 0;
    const uint32_t shadow_rt0 = g_shadow_rt0.load(std::memory_order_relaxed);

    // Time only outermost object draws, grouped by target
    bool outer = true;

    for (int i = 0; i < t_depth; ++i)
      outer = outer && !t_frames[i].tracked;

    if (outer)
    {
      if (shadow_rt0 && f.rt0 == shadow_rt0)
      {
        g_shadow_ns.fetch_add(ns, std::memory_order_relaxed);
        g_shadow_calls.fetch_add(1, std::memory_order_relaxed);
      }
      else
      {
        g_other_ns.fetch_add(ns, std::memory_order_relaxed);
        g_other_calls.fetch_add(1, std::memory_order_relaxed);
      }
    }

    // Cache objects that issue only dropped casters; kept draws or memexports disqualify them
    if (f.key && (f.dropped || f.dropped_skinned) && !f.kept && (!f.dropped_skinned || sst::cvars::shadow_skip_skinned_objects.Get()))
    {
      g_objects.Insert(f.key, false);
      g_objects_published.fetch_add(1, std::memory_order_relaxed);
    }

    if (t_depth > 0)
    {
      Frame &p = t_frames[t_depth - 1];
      p.dropped += f.dropped;
      p.dropped_skinned += f.dropped_skinned;
      p.kept += f.kept;
    }
  }

  void NoteShadowTarget(uint32_t rt0, uint32_t depth)
  {
    g_shadow_target.store(rt0, std::memory_order_relaxed);
    g_shadow_depth.store(depth, std::memory_order_relaxed);
  }

  bool WhollyOutside(const PPCContext &ctx, uint8_t *base)
  {
    const uint32_t obj = ctx.r3.u32;

    if (!sst::cvars::object_cull.Get() || obj < 0x40000000u || (obj & 3))
      return false;

    static thread_local object_cull::ViewProjection view;
    const auto ptr = [base](uint32_t a)
    { return base + a + rex::memory::detail::PhysicalHostOffset(a); };
    g_outside_asked.fetch_add(1, std::memory_order_relaxed);

    if (!object_cull::Outside(obj, view, ptr))
      return false;

    g_outside.fetch_add(1, std::memory_order_relaxed);
    return true;
  }

  bool OutsideView(PPCContext &ctx, uint8_t *base)
  {
    if (!sst::cvars::crowd_cull.Get())
      return false;

    // View-tested branch of sub_8212B6E8 / sub_8212B550 (object +12 set)
    const uint32_t obj = ctx.r3.u32;

    if (obj < 0x40000000u || (obj & 3) || !GuestReadable(obj, 48) || !Be32(base, obj + 12))
    {
      g_cull_other.fetch_add(1, std::memory_order_relaxed);
      return false;
    }

    // Keep off-screen casters in the shadow pass
    const uint32_t device = g_device.load(std::memory_order_relaxed);

    if (device < 0x40000000u)
      return false;

    const uint32_t rt0 = Be32(base, device + kDevRT0), ds = Be32(base, device + kDevDepth);
    const uint32_t st = g_shadow_target.load(std::memory_order_relaxed), sd = g_shadow_depth.load(std::memory_order_relaxed);

    if ((rt0 && (rt0 == st || rt0 == g_shadow_rt0.load(std::memory_order_relaxed))) || (ds && ds == sd))
    {
      g_cull_shadow_pass.fetch_add(1, std::memory_order_relaxed);
      return false;
    }

    const uint32_t g = Be32(base, kRenderGlobals);

    if (g < 0x40000000u || !GuestReadable(g, 68))
      return false;

    g_cull_checked.fetch_add(1, std::memory_order_relaxed);

    // Run sub_8212B550's view test on a separate stack frame; restore r3-r6, SP, LR and vector saturation flag
    const auto t0 = std::chrono::steady_clock::now();
    struct Saved
    {
      PPCRegister r1, r3, r4, r5, r6;
      uint64_t lr;
      uint8_t vscr_sat;
    };
    const Saved saved_regs = {ctx.r1, ctx.r3, ctx.r4, ctx.r5, ctx.r6, ctx.lr, ctx.vscr.sat};
    const auto restore = [&]
    {
      ctx.r1 = saved_regs.r1;
      ctx.r3 = saved_regs.r3;
      ctx.r4 = saved_regs.r4;
      ctx.r5 = saved_regs.r5;
      ctx.r6 = saved_regs.r6;
      ctx.lr = saved_regs.lr;
      ctx.vscr.sat = saved_regs.vscr_sat;
      g_cull_ns.fetch_add(uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count()), std::memory_order_relaxed);
    };
    const uint32_t sp = (ctx.r1.u32 - 1024) & ~15u, sphere = sp + 80, moved = sp + 96;
    ctx.r1.u64 = sp;
    ctx.r3.u64 = kViewCamera;
    ctx.r4.u64 = kIdentity;
    sub_822D0F48(ctx, base);
    sub_82123B20(ctx, base);
    ctx.r3.u64 = sphere;
    ctx.r4.u64 = obj;
    ctx.r5.u64 = g;
    sub_8212B480(ctx, base);

    if (const uint32_t m = Be32(base, g + 36))
    {
      ctx.r3.u64 = moved;
      ctx.r4.u64 = m;
      ctx.r5.u64 = sphere;
      sub_8212B340(ctx, base);
      std::memmove(const_cast<uint8_t *>(GuestPtr(base, sphere)), GuestPtr(base, moved), 16);
    }

    // Scale sphere radius (big-endian float at +12)
    {
      uint8_t *r = const_cast<uint8_t *>(GuestPtr(base, sphere + 12));
      uint32_t bits;
      std::memcpy(&bits, r, 4);
      float radius = std::bit_cast<float>(std::byteswap(bits));
      radius *= float(std::max(1.0, sst::cvars::crowd_cull_margin.Get()));
      bits = std::byteswap(std::bit_cast<uint32_t>(radius));
      std::memcpy(r, &bits, 4);

      if (!std::isfinite(radius))
      {
        restore();
        return false;
      }
    }

    ctx.r3.u64 = kFrustum;
    ctx.r4.u64 = sphere;
    sub_82174B70(ctx, base);
    const bool inside = (ctx.r3.u32 & 0xFF) != 0;
    restore();

    if (!inside)
      g_cull_culled.fetch_add(1, std::memory_order_relaxed);

    return !inside;
  }

  std::string TakeReport()
  {
    const uint64_t dropped = g_dropped.exchange(0), skinned = g_dropped_skinned.exchange(0), checked = g_checked.exchange(0);
    const uint64_t skipped = g_objects_skipped.exchange(0), published = g_objects_published.exchange(0), calls = g_object_calls.exchange(0);
    const uint64_t sns = g_shadow_ns.exchange(0), ons = g_other_ns.exchange(0), sc = g_shadow_calls.exchange(0), oc = g_other_calls.exchange(0);
    const uint64_t cull_checked = g_cull_checked.exchange(0), culled = g_cull_culled.exchange(0), cull_shadow = g_cull_shadow_pass.exchange(0), cull_other = g_cull_other.exchange(0), cull_ns = g_cull_ns.exchange(0);
    std::string out = std::format("[sst-native]   shadow casters not issued ({}): {} draws dropped before capture and D3D ({} skinned: characters / NPCs / tree pieces), of {} checked; "
                                  "engine object draws: {} calls, {} skipped whole (their draws not even set up), {} newly known as only left-out casters; game thread in object draws: "
                                  "{:.2f} s into the shadow map ({} calls), {:.2f} s elsewhere ({} calls)",
                                  Enabled() ? "on" : "off", dropped, skinned, checked, calls, skipped, published, double(sns) * 1e-9, sc, double(ons) * 1e-9, oc);
    out += std::format("\n[sst-native]   skinned objects (crowds, animated scenery) view-tested ({}): {} tested ({:.3f} s of the game thread for the tests), {} wholly off the screen and not drawn; not tested: {} in the shadow map's pass, {} on the engine's other path", sst::cvars::crowd_cull.Get() ? std::format("on, radius x{:.2f}", sst::cvars::crowd_cull_margin.Get()) : std::string("off"), cull_checked, double(cull_ns) * 1e-9, culled, cull_shadow, cull_other);

    const uint64_t asked = g_outside_asked.exchange(0), outside = g_outside.exchange(0);
    out += std::format("\n[sst-native]   engine objects checked before their draw (sst_object_cull {}): {} of {} wholly outside, left out", sst::cvars::object_cull.Get() ? "on" : "off", outside, asked);
    return out;
  }
}
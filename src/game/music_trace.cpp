// Retry court intro music that fails to start after RETRY (original game bug).
//
// Music internals:
// - Sound manager: [[0x82DB7F08] + 116] + 56; +4 music player, +8 jingle player.
// - Player: +8/+12 fade-in/out times, +16 fade clock, +20 attenuation (3000 = silent), +24 fade (1 out, 2 in), +28..+36 queue, +40 track hash, +44 status (0 idle, 1 starting, 2 playing, 7 done), +52 startup frames, +56 category.
// - Natives: 7:3 queue (sub_82287F60), 7:4 play (sub_8215C9D8), 7:5 stop (sub_8215CC20 / sub_8215CD28), 7:7 clear queue (sub_822880A8).
// - sub_8215C7C8: update fades/status each frame, allow 60 startup frames, then advance tracks (sub_8215CA58). Play requires idle status.
// - mainhud intro (02ec1): stop, clear, queue C317A25C, play. Retry (05c5f) restarts intro.

#include "game/music_trace.h"
#include "menu/guest.h"
#include "menu/touch_menus.h"

#include "platform/cvars.h"
#include <rex/logging/log_category.h>
#include <rex/ppc/context.h>
#include <rex/ppc/recompiled_code.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>

#include <format>

SST_CVAR(bool, music_trace, false, "Log the game's music players (court intro music after a retry)");
SST_CVAR(bool, music_start_retry, true, "A music track that doesn't start is asked again (the court intro's music after RETRY from the results menu: a bug of the original game)");

extern "C" void __imp__sub_8215C9D8(PPCContext &__restrict, uint8_t *);
extern "C" void __imp__sub_8215CC20(PPCContext &__restrict, uint8_t *);
extern "C" void __imp__sub_8215CA58(PPCContext &__restrict, uint8_t *);
extern "C" void __imp__sub_8215CD28(PPCContext &__restrict, uint8_t *);
extern "C" void __imp__sub_8215C7C8(PPCContext &__restrict, uint8_t *);
extern "C" void __imp__sub_8215D500(PPCContext &__restrict, uint8_t *);
extern "C" void __imp__sub_8215D790(PPCContext &__restrict, uint8_t *);
extern "C" void __imp__sub_8215DB40(PPCContext &__restrict, uint8_t *);

namespace
{
  using sst::menu::GuestPtr;
  using sst::menu::Load32;

  int64_t NowMs()
  {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
  }

  std::atomic<int> g_lines{0};
  constexpr int kMaxLines = 3000;

  bool Ok(uint32_t a) { return a >= 0x10000u && a < 0xFFFF0000u; }

  bool Allowed()
  {
    return sst::cvars::music_trace.Get() && g_lines.fetch_add(1, std::memory_order_relaxed) < kMaxLines;
  }

  uint16_t Load16(uint8_t *base, uint32_t a)
  {
    const uint8_t *p = GuestPtr(base, a);
    return uint16_t((p[0] << 8) | p[1]);
  }

  // Find the sound manager and identify the player
  uint32_t Manager(uint8_t *base)
  {
    const uint32_t game = Load32(base, 0x82DB7F08u);

    if (!Ok(game))
      return 0;

    const uint32_t audio = Load32(base, game + 116);
    return Ok(audio) ? Load32(base, audio + 56) : 0;
  }

  std::string Which(uint8_t *base, uint32_t player)
  {
    const uint32_t m = Manager(base);

    if (Ok(m) && Load32(base, m + 4) == player)
      return "music";

    if (Ok(m) && Load32(base, m + 8) == player)
      return "jingles";

    return std::format("player {:08X}", player);
  }

  struct State
  {
    uint32_t fade = 0, status = 0, track = 0, count = 0, first = 0, att = 0, stop = 0, flags = 0;

    bool operator==(const State &) const = default;
  };

  State Read(uint8_t *base, uint32_t p)
  {
    State s;

    if (!Ok(p))
      return s;

    s.fade = Load32(base, p + 24);
    s.status = Load32(base, p + 44);
    s.track = Load32(base, p + 40);
    s.count = Load32(base, p + 36);
    const uint32_t q = Load32(base, p + 32);
    s.first = s.count && Ok(q) ? Load32(base, q) : 0;
    s.att = Load16(base, p + 20);
    s.stop = *GuestPtr(base, p + 22);
    s.flags = (uint32_t(*GuestPtr(base, p + 48)) << 16) | (uint32_t(*GuestPtr(base, p + 49)) << 8) | *GuestPtr(base, p + 50);
    return s;
  }

  std::string Describe(const State &s)
  {
    return std::format("status {}, fade {}, track {:08X}, queue {} (first {:08X}), attenuation {}, stop-when-faded {}, flags {:06X}", s.status, s.fade, s.track, s.count, s.first, s.att, s.stop, s.flags);
  }

  // Log retry-related script global changes
  struct Global
  {
    uint32_t hash;
    const char *name;
    uint32_t last;
    bool seen;
  };

  Global g_globals[] = {{0x9FD755DFu, "g_retry", 0, false}, {0xF2C32A79u, "g_resultsretry", 0, false}, {0x07B56733u, "g_resultsstarted", 0, false}, {0xDD2A1C04u, "g_resultsfinished", 0, false}, {0xB21B145Fu, "g_displayhud", 0, false}, {0xB35D3E77u, "g_ingame", 0, false}};

  void PollGlobals(uint8_t *base)
  {
    static int64_t s_last = 0;
    const int64_t now = NowMs();

    if (now - s_last < 30)
      return;

    s_last = now;

    for (Global &g : g_globals)
    {
      uint32_t v = 0;

      if (!sst::menu::touch_menus::ReadScriptGlobal(base, g.hash, v))
        continue;

      if (g.seen && v != g.last && Allowed())
        REXLOG_INFO("[sst-music] global {}: {} -> {}", g.name, int32_t(g.last), int32_t(v));

      g.last = v;
      g.seen = true;
    }
  }

  void LogCall(uint8_t *base, const char *what, uint32_t player, const std::string &args, uint32_t lr, const State &before)
  {
    if (!Allowed())
      return;

    const State after = Read(base, player);
    REXLOG_INFO("[sst-music] {} {}({}) from {:08X}: {}{}", Which(base, player), what, args, lr, Describe(before), after == before ? std::string() : " -> " + Describe(after));
  }
}

void sst::game::music::OnNative(uint8_t *base, uint32_t id, uint32_t vm, uint32_t args, uint32_t types, uint32_t count)
{
  if (!sst::cvars::music_trace.Get() || (id >> 8) != 7 || (id & 0xFF) == 1 || !Allowed())
    return;

  std::string list;

  for (uint32_t i = 0; i < count && i < 4 && Ok(args); ++i)
  {
    const uint32_t raw = Load32(base, args + 4 * i);
    const bool is_float = Ok(types) && *GuestPtr(base, types + i) == sst::menu::kFloat;
    float f;
    std::memcpy(&f, &raw, 4);
    list += i ? ", " : "";
    list += is_float ? std::format("{:.2f}", f) : std::format("{:08X}", raw);
  }

  const uint32_t module = Ok(vm) ? Load32(base, vm + 8) : 0;
  const uint32_t pc = Ok(vm) ? Load32(base, vm + 4) - module : 0;
  REXLOG_INFO("[sst-music] native 7:{}({}) from module {:08X} pc {:05X}", id & 0xFF, list, module, pc);
}

// Play (r3: player, f1: fade-in time)
extern "C" REX_FUNC(sub_8215C9D8)
{
  const uint32_t p = ctx.r3.u32, lr = uint32_t(ctx.lr);
  const double fade = ctx.f1.f64;
  const State before = Read(base, p);
  __imp__sub_8215C9D8(ctx, base);
  LogCall(base, "play", p, std::format("fade {:.2f}", fade), lr, before);
}

// Stop (r3: player, f1: fade-out time, 0: immediate)
extern "C" REX_FUNC(sub_8215CC20)
{
  const uint32_t p = ctx.r3.u32, lr = uint32_t(ctx.lr);
  const double fade = ctx.f1.f64;
  const State before = Read(base, p);
  __imp__sub_8215CC20(ctx, base);
  LogCall(base, "stop", p, std::format("fade {:.2f}", fade), lr, before);
}

// Start the next queued track
extern "C" REX_FUNC(sub_8215CA58)
{
  const uint32_t p = ctx.r3.u32, lr = uint32_t(ctx.lr);
  const State before = Read(base, p);
  __imp__sub_8215CA58(ctx, base);
  LogCall(base, "start next", p, "", lr, before);
}

// Stop all tracks immediately
extern "C" REX_FUNC(sub_8215CD28)
{
  const uint32_t p = ctx.r3.u32, lr = uint32_t(ctx.lr);
  const State before = Read(base, p);
  __imp__sub_8215CD28(ctx, base);
  LogCall(base, "stop all", p, "", lr, before);
}

// Requeue tracks still starting after 12 frames, up to 10 retries (sub_8215CA58)
namespace
{
  constexpr uint32_t kRetryFrames = 12;
  constexpr int kMaxRetries = 10;

  void RetryStart(PPCContext &ctx, uint8_t *base, uint32_t p)
  {
    static uint32_t s_player = 0, s_track = 0;
    static int s_retries = 0;

    const uint32_t status = Load32(base, p + 44), track = Load32(base, p + 40), frames = Load32(base, p + 52);

    if (status != 1 || !track)
    {
      if (p == s_player && s_retries && status == 2 && Allowed())
        REXLOG_INFO("[sst-music] {} track {:08X} plays after {} start(s) asked again", Which(base, p), s_track, s_retries);

      if (p == s_player)
        s_player = 0, s_track = 0, s_retries = 0;

      return;
    }

    if (p != s_player || track != s_track)
      s_player = p, s_track = track, s_retries = 0;

    if (frames < kRetryFrames || s_retries >= kMaxRetries)
      return;

    const uint32_t capacity = Load32(base, p + 28), count = Load32(base, p + 36), queue = Load32(base, p + 32);

    if (!Ok(queue) || count >= capacity)
      return;

    for (uint32_t i = count; i > 0; --i)
      sst::menu::Store32(base, queue + 4 * i, Load32(base, queue + 4 * (i - 1)));

    sst::menu::Store32(base, queue, track);
    sst::menu::Store32(base, p + 36, count + 1);
    ++s_retries;

    REXLOG_INFO("[sst-music] {} track {:08X} not playing after {} frames: started again ({} of {})", Which(base, p), track, frames, s_retries, kMaxRetries);

    PPCContext c = ctx;
    c.r3.u64 = p;
    __imp__sub_8215CA58(c, base);
  }
}

// Track player state changes each frame
extern "C" REX_FUNC(sub_8215C7C8)
{
  const uint32_t p = ctx.r3.u32;
  const State before = Read(base, p);
  PPCContext saved = ctx;
  __imp__sub_8215C7C8(ctx, base);

  if (sst::cvars::music_start_retry.Get())
    RetryStart(saved, base, p);

  if (!sst::cvars::music_trace.Get())
    return;

  PollGlobals(base);
  const State after = Read(base, p);

  // Ignore intermediate fade attenuation changes
  State b = before, a = after;

  if (b.fade && a.fade == b.fade)
    a.att = b.att;

  if (!(a == b) && Allowed())
    REXLOG_INFO("[sst-music] {} update: {} -> {}", Which(base, p), Describe(before), Describe(after));
}

// Category attenuation (r3: manager, r4: category, f1: attenuation)
extern "C" REX_FUNC(sub_8215D500)
{
  const uint32_t category = ctx.r4.u32, lr = uint32_t(ctx.lr);
  const double v = ctx.f1.f64;
  __imp__sub_8215D500(ctx, base);

  static double s_last = -1;
  static uint32_t s_last_category = 0;

  // Log fade endpoints and the first change in a run
  if ((v == 0 || v >= 3000 || s_last == 0 || s_last >= 3000 || category != s_last_category) && Allowed())
    REXLOG_INFO("[sst-music] category {:08X} attenuation {:.0f} from {:08X}", category, v, lr);

  s_last = v;
  s_last_category = category;
}

// Stop sound by hash (r3: manager, r4: hash)
extern "C" REX_FUNC(sub_8215D790)
{
  const uint32_t hash = ctx.r4.u32, lr = uint32_t(ctx.lr);
  __imp__sub_8215D790(ctx, base);

  if (sst::cvars::music_trace.Get() && Allowed())
    REXLOG_INFO("[sst-music] sound {:08X} stopped from {:08X}", hash, lr);
}

// Restore sound after music ends (r3: manager, r4: hash, r5: level)
extern "C" REX_FUNC(sub_8215DB40)
{
  const uint32_t hash = ctx.r4.u32, level = ctx.r5.u32, lr = uint32_t(ctx.lr);
  __imp__sub_8215DB40(ctx, base);

  if (sst::cvars::music_trace.Get() && Allowed())
    REXLOG_INFO("[sst-music] sound {:08X} restored ({}) from {:08X}", hash, level, lr);
}
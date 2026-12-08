// Touch menus: character select

#include "menu/touch/touch_menus_internal.h"

namespace sst::menu::touch_menus::detail
{
  CharJump g_jump;

  constexpr float kCharSpots[16][2] = {
      {0.151f, 0.586f},
      {0.234f, 0.586f},
      {0.318f, 0.586f},
      {0.401f, 0.586f},
      {0.484f, 0.586f},
      {0.568f, 0.586f},
      {0.651f, 0.586f},
      {0.734f, 0.586f},
      {0.128f, 0.710f},
      {0.211f, 0.710f},
      {0.294f, 0.710f},
      {0.378f, 0.710f},
      {0.461f, 0.710f},
      {0.544f, 0.710f},
      {0.628f, 0.710f},
      {0.711f, 0.710f},
  };

  constexpr float kCharW = 0.104f, kCharH = 0.123f;
  int64_t g_char_tick = 0;
  std::atomic<uint32_t> g_char_module{0}; // character select's module (its natives are checked without the lock)

  // Each player's portrait (its highlight, played every frame), when last played and last changed. The player picking now (1P, then 1P's partner / the COM) is the one whose highlight changed last
  int g_char_hover[4] = {-1, -1, -1, -1};
  int64_t g_char_hover_ms[4] = {}, g_char_change_ms[4] = {};
  int g_char_active = -1;
  bool g_char_picked[4] = {};         // players picked with a tap here (their highlight stays on their character)
  std::vector<int> g_char_pick_order; // (Back un-picks the last one)

  bool CharHit(float x, float y, Job &job)
  {
    for (int i = 0; i < 16; ++i)
    {
      // (phones: the portraits are bigger about the strip's bottom - charselect::Scale)
      const float x0 = charselect::MapX(kCharSpots[i][0]), y0 = charselect::MapY(kCharSpots[i][1]);
      const float w = kCharW * charselect::Scale(), h = kCharH * charselect::Scale();

      if (x >= x0 - 0.005f && x <= x0 + w + 0.005f && y >= y0 - 0.005f && y <= y0 + h + 0.005f)
      {
        job.kind = Kind::kCharacter;
        job.target = i;
        return true;
      }
    }

    return false;
  }

  // Character select's per-player script arrays: 31 player in, 32 portrait last frame, 33 portrait now, 34 confirmed; 3 the unpickable portraits. A jump writes 33[p] right after p's input function (05db1), so the game takes it as a move
  constexpr int16_t kCharIn = 31, kCharNow = 33, kCharPicked = 34, kCharBlocked = 3; // (32: the portrait last frame)
  constexpr uint32_t kNativeIsHuman = 0x931, kNativeSound = 0x701;

  // The player picking now: in, and not confirmed yet (1P first, then the ones 1P picks for)
  int CharPicker(uint8_t *base, uint32_t vm)
  {
    for (int k = 0; k < 4; ++k)
    {
      if (!ArrayElem(base, vm, kCharIn, k))
        break;

      if (ArrayTrue(base, vm, kCharIn, k) && !ArrayTrue(base, vm, kCharPicked, k))
        return k;
    }

    return -1;
  }

  int g_char_handler = -1; // the player whose input function runs (its 9:49)
  int g_char_armed = -1;   // the player whose input function has read input this frame (its 3:6)

  // Every native character select calls (script thread, under g_mutex): the jump goes in right after its player's input function (the first native after its 3:6 but its own move sound)
  void CharNative(uint8_t *base, uint32_t vm, uint32_t id, uint32_t args, uint32_t count)
  {
    if (id == kNativeInput)
    {
      g_char_armed = g_char_handler;
      return;
    }

    if (id == kNativeSound)
      return;

    if (g_char_armed >= 0 && g_char_armed == g_jump.player && !g_jump.done)
    {
      if (const uint32_t e = ArrayElem(base, vm, kCharNow, g_jump.player); e && Load32(base, e + 4) == 2)
      {
        Store32(base, e, uint32_t(g_jump.target));
        REXLOG_INFO("[sst-touch] character select: player {} jumped to portrait {}", g_jump.player + 1, g_jump.target);
      }

      g_jump.done = true;
    }

    g_char_armed = -1;

    if (id == kNativeIsHuman && args && count >= 1)
    {
      const uint32_t p = Load32(base, args);
      g_char_handler = p < 4 ? int(p) : -1;
    }
  }

  void CharStep(PPCContext &ctx, uint8_t *base, uint32_t vm)
  {
    const int64_t now = NowMs();

    if (touch::PressesPending() || now < g_job.next_ms)
      return;

    if (g_job.kind == Kind::kBack)
    {
      touch::QueuePress(rex::hid::kPadB);
      return Done("Back");
    }

    if (g_job.kind != Kind::kCharacter)
      return Done(nullptr);

    if (g_job.steps == 0 && g_job.next_ms == 0)
    {
      g_job.player = CharPicker(base, vm);
      REXLOG_INFO("[sst-touch] character select: player {} on portrait {}, target {}", g_job.player + 1, g_job.player >= 0 ? ArrayInt(base, vm, kCharNow, g_job.player) : -1, g_job.target);
      g_job.next_ms = 1;
    }

    const int player = g_job.player;
    const int place = player >= 0 ? ArrayInt(base, vm, kCharNow, player) : -1;

    if (place < 0)
      return Done("no player picking");

    // A tap picks its portrait: a highlighted one at once, any other after the jump there has taken
    if (place == g_job.target)
    {
      touch::QueuePress(rex::hid::kPadA);
      return Done(g_job.steps > 0 ? "moved and selected" : "selected");
    }

    if (g_job.steps > 0)
    {
      if (now - g_job.moved_ms > 1500)
        Done("the jump didn't take");

      g_job.next_ms = now + 30;
      return;
    }

    if (ArrayInt(base, vm, kCharBlocked, g_job.target) == 1)
      return Done("that portrait can't be picked");

    g_jump = {player, g_job.target, false};
    g_job.steps = 1;
    g_job.moved_ms = now;
    g_job.next_ms = now + 30;
  }

  // BeforeNative on character select: its frames carry out taps (true: done, return p)
  bool CharSelectBeforeNative(PPCContext &ctx, uint8_t *base, uint32_t id, Pending &p)
  {
    {
      const uint32_t vm = ctx.r4.u32, module = g_char_module.load(std::memory_order_relaxed);

      if (module && vm && Load32(base, vm + kVmModule) == module)
      {
        {
          std::lock_guard lock(g_mutex);
          CharNative(base, vm, id, ctx.r8.u32, ctx.r10.u32);
        }

        p.id = id;
        p.vm = vm;
        p.screen = kCharSelect;

        if (id != kNativeShow && id != kNativeHide && id != kNativePlay)
          return true;
      }
      else if (id != kNativeInput && id != kNativePlayerInput && id != kNativeChannelInput && id != kNativeResultsGate && id != kNativeShow && id != kNativeHide && id != kNativePlay)
      {
        if ((id >> 8) == 3 && vm && sst::cvars::touch_trace_unknown.Get())
        {
          const uint32_t args = ctx.r8.u32, count = ctx.r10.u32;
          p.id = id;
          p.result = ctx.r3.u32;
          p.vm = vm;
          p.arg0 = args && count >= 1 ? Load32(base, args) : 0;
          p.arg1 = args && count >= 2 ? Load32(base, args + 4) : 0;
          p.trace_only = true;
        }

        return true;
      }
    }

    return false;
  }
}
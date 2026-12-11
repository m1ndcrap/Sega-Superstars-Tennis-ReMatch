// HUD scene patches for phones and ultrawide displays

#include "menu/scene_files_internal.h"

#include "menu/achievements.h"
#include "menu/be_bytes.h"
#include "menu/port_text.h"
#include "menu/guest.h"
#include "menu/hud_anchor.h"
#include "menu/main_menu_quit.h"
#include "menu/menu_internal.h"
#include "menu/pause_patch.h"
#include "menu/scene_format.h"
#include "menu/scene_patches.h"
#include "menu/video_settings.h"
#include "input/touch_controls.h"

#include "platform/cvars.h"
#include <rex/logging/log_category.h>
#include <rex/ppc/recompiled_code.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace sst::menu::scene_files
{
  // Ultrawide: anchor HUD elements and move off-screen objects beyond the edges
  void AnchorHud(const Scene &s, const std::string &dat_name)
  {
    const float shift = sst::cvars::hud_anchor.Get() ? hud::ShiftFor(CameraAspect()) : 0.0f;

    if (shift <= 0.0f)
      return;

    std::vector<std::string> log;
    const bool edge_only = hud::IsEdgeHudScene(dat_name);
    const bool sides = edge_only || hud::IsHudScene(dat_name);
    const int moved = hud::Anchor(s.Dat(), s.dat_size, shift, sides ? &log : nullptr, sides, edge_only);

    // Spread VS and character select labels with the characters (vs_screen.cpp)
    if (hud::IsSpreadScene(dat_name) && sst::cvars::vs_spread.Get())
    {
      std::vector<std::string> spread_log;
      const int spread = hud::Spread(s.Dat(), s.dat_size, shift, &spread_log);
      REXLOG_INFO("[sst-menu] {}: {} elements spread across the screen (shift {:.3f})", dat_name, spread, shift);

      for (const std::string &line : spread_log)
        REXLOG_INFO("[sst-menu]   {}", line);
    }

    if (!sides)
      return;

    REXLOG_INFO("[sst-menu] {}: {} HUD elements to the screen edges (shift {:.3f})", dat_name, moved, shift);

    for (const std::string &line : log)
      REXLOG_INFO("[sst-menu]   {}", line);
  }

  // Phones: scale the nameentry.dat keyboard and cursors (sst_name_entry_scale); panels 43A52550 / 9136D29F, bounds x 0.099-0.475, y 0.188-0.769
  void ScaleNameEntry(Scene &s)
  {
    const float scale = float(std::clamp(sst::cvars::name_entry_scale.Get(), 1.0, 1.4));

    if (scale <= 1.0f)
      return;

    Bytes d, r;
    std::string error;
    int panels = 0, cursors = 0;

    if (!s.ReplaceIfFits(scenes::ScaleObjects(s.Dat(), s.dat_size, s.Rel(), s.rel_size, {0x43A52550u, 0x9136D29Fu}, scale, 0.287f, 0.478f, true, d, r, error, panels), d, r, error))
    {
      REXLOG_ERROR("[sst-menu] nameentry.dat: keyboard not scaled ({})", error.empty() ? std::string("too large") : error);
      return;
    }

    error.clear();
    s.ReplaceIfFits(scenes::ScaleObjects(s.Dat(), s.dat_size, s.Rel(), s.rel_size, {0x84B3C74Au, 0x02B2E1BAu, 0x6D95936Du, 0xAC058F6Eu, 0xB165CA6Fu, 0x443BFD10u, 0x59F4B3B8u, 0x85FFFD4Au}, scale, 0, 0, false, d, r, error, cursors), d, r, error);
    REXLOG_INFO("[sst-menu] nameentry.dat: keyboard x{:.2f} ({} panels, {} cursor pieces)", scale, panels, cursors);
  }

  // Phones: shrink Puyo's fever meter (bghuds.dat page 6C98195C) around its top right to clear touch buttons (sst_puyo_meter_scale)
  void ScalePuyoMeter(Scene &s)
  {
    const float scale = float(std::clamp(sst::cvars::puyo_meter_scale.Get(), 0.6, 1.0));

    if (scale >= 1.0f)
      return;

    const float shift = hud::ShiftFor(CameraAspect()); // Horizontal HUD anchor offset
    Bytes d, r;
    std::string error;
    int scaled = 0;

    // Rewrite keys in place without growing the files
    const std::vector<uint32_t> pieces = {0x19EF847Bu, 0x3949BF81u, 0x7A5117C3u, 0x801E54A5u, 0xCDB48C66u, 0xE1F11890u, 0xE5B06DB9u, 0xFD6F75B3u};
    bool ok = scenes::ScaleObjects(s.Dat(), s.dat_size, s.Rel(), s.rel_size, pieces, scale, 0.92f + shift, 0.10f, false, d, r, error, scaled) && d.size() == s.dat_size && r.size() == s.rel_size;

    if (ok)
    {
      std::memcpy(s.Dat(), d.data(), d.size());
      std::memcpy(s.Rel(), r.data(), r.size());
    }

    // Shift all eight top-level groups below the pause button
    if (const float dy = float(std::clamp(sst::cvars::puyo_meter_dy.Get(), 0.0, 0.3)); ok && dy > 0)
    {
      int moved = 0;
      ok = scenes::ShiftObjectsY(s.Dat(), s.dat_size, s.Rel(), s.rel_size, pieces, dy, d, r, error, moved) && d.size() == s.dat_size && r.size() == s.rel_size;

      if (ok)
      {
        std::memcpy(s.Dat(), d.data(), d.size());
        std::memcpy(s.Rel(), r.data(), r.size());
      }
    }

    if (ok)
      REXLOG_INFO("[sst-menu] bghuds.dat: Puyo fever meter x{:.2f} ({} pieces)", scale, scaled);
    else
      REXLOG_ERROR("[sst-menu] bghuds.dat: Puyo fever meter not scaled ({})", error.empty() ? std::string("its files changed size") : error);
  }

  // Phones: move Sonic's lives (page 3385E425: F4E9BB6F / B429F509) below ring counter 9DDCB304 (y 0.072-0.148)
  void MoveSonicLives(Scene &s)
  {
    Bytes d, r;
    std::string error;
    int moved = 0;
    const bool ok = scenes::ShiftObjectsY(s.Dat(), s.dat_size, s.Rel(), s.rel_size, {0xF4E9BB6Fu, 0xB429F509u}, -0.655f, d, r, error, moved) && d.size() == s.dat_size && r.size() == s.rel_size;

    if (ok)
    {
      std::memcpy(s.Dat(), d.data(), d.size());
      std::memcpy(s.Rel(), r.data(), r.size());
      REXLOG_INFO("[sst-menu] bghuds.dat: Sonic's lives under the ring counter ({} groups)", moved);
    }
    else
      REXLOG_ERROR("[sst-menu] bghuds.dat: Sonic's lives not moved ({})", error.empty() ? std::string("its files changed size") : error);
  }

  // Inset shared PTEX edges by half a texel (2048). Entries: 40 bytes, big-endian; hash, UV TL/TR/BR/BL, page.
  void InsetSharedTextureEdges(uint8_t *dat, size_t size, const std::string &name)
  {
    const auto rd = [](const uint8_t *p)
    { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; };
    const auto rf = [&](const uint8_t *p)
    { return std::bit_cast<float>(rd(p)); };
    const auto wf = [](uint8_t *p, float f)
    {
      const uint32_t v = std::bit_cast<uint32_t>(f);
      p[0] = uint8_t(v >> 24), p[1] = uint8_t(v >> 16), p[2] = uint8_t(v >> 8), p[3] = uint8_t(v);
    };

    for (size_t o = 0; o + 16 <= size;)
    {
      const uint32_t tag = rd(dat + o), csize = rd(dat + o + 4), dsize = rd(dat + o + 8);

      if (!tag || csize < 16 || o + 16 + dsize > size)
        return;

      if (tag != 0x50544558u) // 'PTEX'
      {
        o += csize;
        continue;
      }

      uint8_t *d = dat + o + 16;
      const uint32_t n = dsize >= 12 ? rd(d) : 0;

      if (12 + 40 * size_t(n) > dsize)
        return;

      struct Rect
      {
        float u0, v0, u1, v1;
        uint32_t page;
      };

      std::vector<Rect> rects(n);

      for (uint32_t i = 0; i < n; ++i)
      {
        const uint8_t *e = d + 12 + 40 * i;
        rects[i] = {rf(e + 4), rf(e + 8), rf(e + 12), rf(e + 24), rd(e + 36)}; // TL u v, TR u, BR v
      }

      constexpr float kHalf = 0.5f / 2048.0f, kEps = 1e-5f;
      int moved = 0;

      for (uint32_t i = 0; i < n; ++i)
      {
        const Rect a = rects[i];
        bool left = false, right = false, top = false, bottom = false;

        for (uint32_t j = 0; j < n; ++j)
        {
          const Rect b = rects[j];

          if (i == j || a.page != b.page)
            continue;

          const bool rows = a.v0 < b.v1 - kEps && b.v0 < a.v1 - kEps, cols = a.u0 < b.u1 - kEps && b.u0 < a.u1 - kEps;
          left = left || (rows && std::fabs(a.u0 - b.u1) < kEps);
          right = right || (rows && std::fabs(a.u1 - b.u0) < kEps);
          top = top || (cols && std::fabs(a.v0 - b.v1) < kEps);
          bottom = bottom || (cols && std::fabs(a.v1 - b.v0) < kEps);
        }

        if (!(left || right || top || bottom))
          continue;

        uint8_t *e = d + 12 + 40 * i;
        const float u0 = a.u0 + (left ? kHalf : 0), u1 = a.u1 - (right ? kHalf : 0), v0 = a.v0 + (top ? kHalf : 0), v1 = a.v1 - (bottom ? kHalf : 0);
        wf(e + 4, u0), wf(e + 8, v0), wf(e + 12, u1), wf(e + 16, v0), wf(e + 20, u1), wf(e + 24, v1), wf(e + 28, u0), wf(e + 32, v1);
        ++moved;
      }

      if (moved)
        REXLOG_INFO("[sst-menu] {}: {} pictures' edges against a neighbour on their texture page moved half a texel in", name, moved);

      return;
    }
  }

  // Move bghuds.dat objects in place by (dx, dy) in frame units; log failures
  bool MoveHudObjects(Scene &s, const char *what, const std::vector<uint32_t> &objects, float dx, float dy)
  {
    Bytes d, r;
    std::string error;
    int moved = 0;
    bool ok = true;

    if (dx != 0)
    {
      ok = scenes::ShiftObjects(s.Dat(), s.dat_size, s.Rel(), s.rel_size, objects, dx, d, r, error, moved) && d.size() == s.dat_size && r.size() == s.rel_size;

      if (ok)
      {
        std::memcpy(s.Dat(), d.data(), d.size());
        std::memcpy(s.Rel(), r.data(), r.size());
      }
    }

    if (ok && dy != 0)
    {
      ok = scenes::ShiftObjectsY(s.Dat(), s.dat_size, s.Rel(), s.rel_size, objects, dy, d, r, error, moved) && d.size() == s.dat_size && r.size() == s.rel_size;

      if (ok)
      {
        std::memcpy(s.Dat(), d.data(), d.size());
        std::memcpy(s.Rel(), r.data(), r.size());
      }
    }

    if (ok)
      REXLOG_INFO("[sst-menu] bghuds.dat: {} moved", what);
    else
      REXLOG_ERROR("[sst-menu] bghuds.dat: {} not moved ({})", what, error.empty() ? std::string("its files changed size") : error);

    return ok;
  }

  // Phones: move Monkey Ball counter BAF84E05 (page 6C4FEFE3) below SCORE F7C5D27C; Curien lamps 993CA92E (page 8B6CAB6C) below 1P score
  void MoveBallCounters(Scene &s)
  {
    // HUD anchoring shifts the counter right and SCORE bar left
    const float shift = sst::cvars::hud_anchor.Get() ? hud::ShiftFor(CameraAspect()) : 0.0f;

    // Nudge SCORE bar middle C7DFC907 outside the 16:9 edge fit threshold (+-0.01)
    float bar_dx = 0.0f;

    if (const float x0 = 0.110f - shift; std::fabs(x0) < 0.012f)
    {
      bar_dx = -0.012f - x0;
      MoveHudObjects(s, "Super Monkey Ball's SCORE bar (off the frame's edge)", {0xF7C5D27Cu}, bar_dx, 0.0f);
    }

    MoveHudObjects(s, "Super Monkey Ball's ball counter under the score", {0xBAF84E05u}, (0.085f - shift + bar_dx) - (0.759f + shift), 0.19f - 0.789f);

    // Move mission timers AADAA29C / B297D149 below the GOAL counter, clear of shot buttons
    MoveHudObjects(s, "Super Monkey Ball's timer under the score", {0xAADAA29Cu}, (0.085f - shift + bar_dx) - (0.759f + shift), 0.19f - 0.789f);
    MoveHudObjects(s, "Super Monkey Ball's timer (twin) under the score", {0xB297D149u}, (0.085f - shift + bar_dx) - (0.759f + shift), 0.19f - 0.798f);

    // ChuChu Rocket (page A2D87916): shrink rocket column 7A3CD1A5 (panel 04C9E2AF) and text C5CAB746; align counters 73AC9617 / 593DF815 beside timer
    constexpr float kChuChuScale = 0.78f;

    {
      Bytes d, r;
      std::string error;
      int scaled = 0;
      // Local top-left pivots: (0.066, 0.062) for 7A3CD1A5; (0.068, 0.062) for C5CAB746
      bool ok = scenes::ScaleObjects(s.Dat(), s.dat_size, s.Rel(), s.rel_size, {0x7A3CD1A5u}, kChuChuScale, 0.066f, 0.062f, true, d, r, error, scaled) && d.size() == s.dat_size && r.size() == s.rel_size;

      if (ok)
      {
        std::memcpy(s.Dat(), d.data(), d.size());
        std::memcpy(s.Rel(), r.data(), r.size());
        // Scale text in place, then move from (0.125, 0.169) to the scaled ring centre about (0.080, 0.077)
        ok = scenes::ScaleObjects(s.Dat(), s.dat_size, s.Rel(), s.rel_size, {0xC5CAB746u}, kChuChuScale, 0.012f - shift, 0.015f, false, d, r, error, scaled) && d.size() == s.dat_size && r.size() == s.rel_size;

        if (ok)
        {
          std::memcpy(s.Dat(), d.data(), d.size());
          std::memcpy(s.Rel(), r.data(), r.size());
          const float tx = 0.080f + kChuChuScale * (0.125f - 0.080f), ty = 0.077f + kChuChuScale * (0.169f - 0.077f);
          ok = MoveHudObjects(s, "ChuChu Rocket's timer text into its ring", {0xC5CAB746u}, tx - 0.125f, ty - 0.169f);
        }
      }

      if (ok)
        REXLOG_INFO("[sst-menu] bghuds.dat: ChuChu Rocket's timer x{:.2f}", kChuChuScale); // Changes already applied
      else
        REXLOG_ERROR("[sst-menu] bghuds.dat: ChuChu Rocket's timer not scaled ({})", error.empty() ? std::string("its files changed size") : error);
    }

    // Slightly overlap the counter with the scaled panel and centre it vertically
    const float panel_right = 0.080f + 0.098f * kChuChuScale, timer_mid = 0.077f + 0.5f * 0.153f * kChuChuScale;
    MoveHudObjects(s, "ChuChu Rocket's counter against the timer", {0x73AC9617u, 0x593DF815u}, (panel_right - 0.004f) - 0.075f, (timer_mid - 0.036f) - 0.856f);
    MoveHudObjects(s, "Curien Mansion's lamps under the score", {0x993CA92Eu}, 0.0f, -0.66f);

    // Move Puyo timer 99A5340C (text AF4547ED) below 1P: digit top y 0.185, three-digit left margin 0.01
    MoveHudObjects(s, "Puyo Pop Fever's timer under the 1P counter", {0x99A5340Cu}, (0.074f - shift + 0.065f) - 0.856f, 0.318f - 0.887f);

    // Move Curien timer 7A3B6F5C (text 80CFB9A1, group 09F55645) beside pause button, centred at y 0.105 with x offset -0.017
    MoveHudObjects(s, "Curien Mansion's timer beside the pause button", {0x7A3B6F5Cu}, -0.017f, (0.105f + 0.5f * 0.127f) - 0.896f);

    // Space Harrier (page 20E07C9D): timer F9C328F7 (group 47B0F64E) beside pause; lives A28F3089 0.02 below GOAL 2BE90E6F
    MoveHudObjects(s, "Space Harrier's timer beside the pause button", {0xF9C328F7u}, -0.017f, (0.105f + 0.5f * 0.127f) - 0.896f);
    MoveHudObjects(s, "Space Harrier's lives under the GOAL box", {0xA28F3089u}, 0.0f, (0.075f + 0.069f + 0.02f) - 0.833f);

    // Virtua Squad (page F1C23D8F): timer 5E28D15E beside pause (right x 0.900, centre y 0.105); lives 363B43CE (frame 5D66B33D) 0.015 below GOAL C655D38B
    MoveHudObjects(s, "Virtua Squad's timer beside the pause button", {0x5E28D15Eu}, 0.900f - 0.916f, 0.105f - 0.5f * (0.739f + 0.912f));
    MoveHudObjects(s, "Virtua Squad's lives under the goal box", {0x789F885Cu}, 0.0f, (0.210f + 0.015f) - (0.825f - 0.013f));
  }

  // Track Monkey Ball timer key y values and guest addresses to raise the timer when GOAL is hidden
  void FindTimerKeys(Scene &s)
  {
    balltimer::g_keys.clear();
    const uint8_t *d = s.Dat();
    size_t o = 0;

    while (o + 16 <= s.dat_size)
    {
      const uint32_t tag = Rd32(d + o), csize = Rd32(d + o + 4), dsize = Rd32(d + o + 8);

      if (!tag || csize < 16 || o + 16 + dsize > s.dat_size)
        break;

      if (tag == Tag("KFRM"))
      {
        const size_t start = o + 16;
        const uint32_t n = Rd32(d + start);

        for (uint32_t i = 0; i < n && start + 4 + size_t(i + 1) * 0x14 <= s.dat_size; ++i)
        {
          const uint8_t *e = d + start + 4 + 0x14 * i;
          const uint32_t hash = Rd32(e);

          if (hash != 0xAADAA29Cu && hash != 0xB297D149u)
            continue;

          const uint16_t count = Rd16(e + 8), kind = Rd16(e + 10);
          const size_t key_size = kind == 2 ? 0x38 : kind == 1 ? 0x64
                                                               : 0x28;

          for (uint16_t k = 0; k < count; ++k)
          {
            const size_t at = start + Rd32(e + 4) + k * key_size + 0x10;

            if (at + 4 <= s.dat_size)
              balltimer::g_keys.push_back({hash, s.dat + uint32_t(at), RdF(d + at)});
          }
        }

        break;
      }

      o += csize;
    }

    REXLOG_INFO("[sst-menu] bghuds.dat: Super Monkey Ball's timer keys found: {}", balltimer::g_keys.size());
  }

  // Phones: move Jet Set Radio paint cans 33B122D7 (page 0F5955F6) from under the stick to below score 91D33218
  void MoveJsrPaint(Scene &s)
  {
    Bytes d, r;
    std::string error;
    int moved = 0;
    const bool ok = scenes::ShiftObjectsY(s.Dat(), s.dat_size, s.Rel(), s.rel_size, {0x33B122D7u}, -0.575f, d, r, error, moved) && d.size() == s.dat_size && r.size() == s.rel_size;

    if (ok)
    {
      std::memcpy(s.Dat(), d.data(), d.size());
      std::memcpy(s.Rel(), r.data(), r.size());
      REXLOG_INFO("[sst-menu] bghuds.dat: Jet Set Radio's paint cans under the score");
    }
    else
      REXLOG_ERROR("[sst-menu] bghuds.dat: Jet Set Radio's paint cans not moved ({})", error.empty() ? std::string("its files changed size") : error);
  }
}
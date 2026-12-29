// Menu scene patches: main menu, pause menu, VIDEO lists and wide layouts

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
#include "menu/settings_row.h"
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
  constexpr uint32_t kCaretColour = 0x183E8C00u; // VIDEO list arrows (RGB in upper 24 bits)

  // Add QUIT / QUICK PLAY before widening the layout
  void AddQuitRow(Scene &s)
  {
    const scenes::MainMenuRow row{quit::kParent, quit::kRow, quit::kHighlight, quit::kFirstChild, quit::kTextLabel, quit::kBarLabel, quit::kOptionsFrom, quit::kOptionsTo, 0.0f, QuickPlayRow()};
    Bytes d, r;
    std::string error;
    const bool ok = s.ReplaceIfFits(scenes::AddMainMenuRow(s.Dat(), s.dat_size, s.Rel(), s.rel_size, row, d, r, error), d, r, error);
    SetQuitSceneOk(ok);

    if (ok)
      REXLOG_INFO("[sst-menu] sstmainmenu.dat: {} row added{}", QuickPlayRow() ? "QUICK PLAY" : "QUIT", QuickPlayRow() ? " (below MATCH)" : "");
    else
      REXLOG_ERROR("[sst-menu] sstmainmenu.dat: QUIT row not added ({})", error.empty() ? std::string("too large") : error);
  }

  // How much of a 19.5:9 phone's extra width this screen has (1 = all of it, 0 = none: 16:9 or taller, a 16:10 tablet)
  float PhoneRoom()
  {
    return std::clamp(hud::ShiftFor(CameraAspect()) / 0.109f, 0.0f, 1.0f);
  }

  // Phone swoosh horizontal offset. A screen without the extra width (16:10) no longer moves it further right (0.03 in a9 and 0.01 in a10 opened a gap at the panel's top; the 10% smaller labels clear it)
  float SwooshDx()
  {
    return float(std::clamp(sst::cvars::main_menu_swoosh_dx.Get(), 0.0, 0.05)) + 0.0f * (1.0f - PhoneRoom());
  }

  // The labels' row scissors reach this much further right: the labels' own extra shift (0.045 on 16:10) on top
  float ScissorDx()
  {
    return kMainMenuScissorDx + 0.045f * (1.0f - PhoneRoom());
  }

  // Phone label and cursor shift left. kMainMenuTextDx fits a 19.5:9 phone, whose screen reaches 0.109 past the 16:9 box on each side; a screen with no such room (a 16:10 tablet) gets 0.045 less, so the cursor's ball stays on the screen
  float MainMenuTextDx()
  {
    return kMainMenuTextDx - 0.045f * (1.0f - PhoneRoom());
  }

  // Diagnostics: where the main menu's rows and the cursor's bar, arrow and ball are at each of their keys
  void LogMainMenuCursor(Scene &s, const char *when)
  {
    scene::Scene parsed;
    std::string error;

    if (!scene::Parse(s.Dat(), s.dat_size, parsed, error))
      return;

    auto describe = [&](uint32_t h, const char *what)
    {
      const auto t = parsed.tracks.find(h);
      const auto p = parsed.parent.find(h);
      std::string text = std::format("{:08X} {} (in {:08X})", h, what, p == parsed.parent.end() ? 0 : p->second);

      if (t == parsed.tracks.end())
        text += " no keys";
      else
        for (int k = 0; k < t->second.count && k < 40; ++k)
        {
          const uint8_t *key = t->second.Key(k);
          text += std::format(" [{:08X} f{} x{:.3f} y{:.4f} s{:.2f}/{:.2f}]", Rd32(key), Rd32(key + 4), RdF(key + 0xC), RdF(key + 0x10), RdF(key + 0x14), RdF(key + 0x18));
        }

      REXLOG_INFO("[sst-menu] cursor, {}: {}", when, text);
    };

    describe(kMainMenuBall, "ball");

    for (uint32_t h = kMainMenuBall, i = 0; i < 3; ++i)
    {
      const auto p = parsed.parent.find(h);

      if (p == parsed.parent.end())
        break;

      describe(h = p->second, "ball's group");
    }

    // Everything in the bar's and the arrow's groups (one of them may bounce)
    std::function<void(uint32_t, int)> tree = [&](uint32_t h, int depth)
    {
      const auto o = parsed.objects.find(h);

      if (o == parsed.objects.end() || depth > 4)
        return;

      const uint32_t t = o->second.type;
      describe(h, std::format("{}part, type {}{}{}{}", std::string(size_t(depth), '-'), char(t >> 24), char(t >> 16), char(t >> 8), char(t)).c_str());

      for (uint32_t c : o->second.children)
        tree(c, depth + 1);
    };

    tree(0x67B9D635u, 0);
    tree(0xE516A484u, 0);

    for (uint32_t h : {0xB8D5494Fu, 0x64A6FB1Bu, quit::kParent, 0x4158933Fu, 0x512FBE5Bu, 0x244E79C8u, 0xADD85F3Fu})
    {
      describe(h, "row");

      if (const auto o = parsed.objects.find(h); o != parsed.objects.end())
        for (uint32_t c : o->second.children)
          describe(c, " part");
    }
  }

  // Phones: enlarge and shift labels left (B7644FB8, 501460C2); move swoosh (52CB841F, ED29880F) and movie to the right edge.
  void ShiftSwoosh(Scene &s);

  void ZoomMainMenu(Scene &s)
  {
    LogMainMenuCursor(s, "before");
    ShiftSwoosh(s);
    // (10% smaller on a screen without a phone's extra width, so TOURNAMENT / ONLINE PLAY clear the swoosh)
    const float zoom = std::max(1.0f, float(std::clamp(sst::cvars::main_menu_zoom.Get(), 1.0, 1.4)) * (1.0f - 0.10f * (1.0f - PhoneRoom())));
    Bytes d, r;
    std::string error;
    int scaled = 0;
    const bool ok = s.ReplaceIfFits(scenes::ScaleTexts(s.Dat(), s.dat_size, s.Rel(), s.rel_size, kMainMenuPage, {0xB7644FB8u, 0x501460C2u}, zoom, -MainMenuTextDx(), d, r, error, scaled), d, r, error);

    if (ok)
      REXLOG_INFO("[sst-menu] sstmainmenu.dat: {} main menu labels x{:.2f}, {:.3f} left", scaled, zoom, MainMenuTextDx());
    else
      REXLOG_ERROR("[sst-menu] sstmainmenu.dat: main menu labels not enlarged ({})", error.empty() ? std::string("too large") : error);

    // Move cursor with labels; widen row scissors (x 0.44) and bars to fit the swoosh.
    error.clear();
    int moved = 0;

    if (!s.ReplaceIfFits(scenes::ShiftObjects(s.Dat(), s.dat_size, s.Rel(), s.rel_size, {kMainMenuBall, 0x84467194u}, -MainMenuTextDx(), d, r, error, moved), d, r, error))
      REXLOG_ERROR("[sst-menu] sstmainmenu.dat: the cursor's ball not moved ({})", error.empty() ? std::string("too large") : error);

    error.clear();
    int stretched = 0;

    if (s.ReplaceIfFits(scenes::StretchRight(s.Dat(), s.dat_size, s.Rel(), s.rel_size, {kMainMenuPage}, 0.44f, 0.56f, SwooshDx(), ScissorDx(), d, r, error, stretched), d, r, error))
      REXLOG_INFO("[sst-menu] sstmainmenu.dat: {} main menu bars / scissors reach further right ({:.3f} / {:.3f})", stretched, SwooshDx(), ScissorDx());
    else
      REXLOG_ERROR("[sst-menu] sstmainmenu.dat: main menu bars not stretched ({})", error.empty() ? std::string("too large") : error);

    error.clear();

    if (SwooshDx() > 0.0f && !s.ReplaceIfFits(scenes::StretchRight(s.Dat(), s.dat_size, s.Rel(), s.rel_size, {kMainMenuCategoryPage}, 0.44f, 0.56f, SwooshDx(), 0.0f, d, r, error, stretched), d, r, error))
      REXLOG_ERROR("[sst-menu] sstmainmenu.dat: category page bars not stretched ({})", error.empty() ? std::string("too large") : error);

    // Increase vertical spacing for larger labels, cursor and description.
    const float spacing = float(std::clamp(sst::cvars::main_menu_spacing.Get(), 1.0, 1.25));
    error.clear();

    if (spacing > 1.0f && s.ReplaceIfFits(scenes::SpacePage(s.Dat(), s.dat_size, s.Rel(), s.rel_size, kMainMenuPage, spacing, kMainMenuZoomPivotY, d, r, error), d, r, error))
    {
      SetMainMenuSpacing(spacing);
      REXLOG_INFO("[sst-menu] sstmainmenu.dat: main menu rows spread x{:.2f}", spacing);

      // Stretch the yellow description band (26622923) to meet the white line (4141F220).
      int scaled = 0;
      error.clear();

      if (s.ReplaceIfFits(scenes::ScaleHeights(s.Dat(), s.dat_size, s.Rel(), s.rel_size, {0x26622923u}, spacing * 1.01f, d, r, error, scaled), d, r, error))
        REXLOG_INFO("[sst-menu] sstmainmenu.dat: the description's yellow band x{:.2f} taller, up to the line above it", spacing * 1.01f);
      else
        REXLOG_ERROR("[sst-menu] sstmainmenu.dat: the description's band not made taller ({})", error.empty() ? std::string("too large") : error);
    }
    else if (spacing > 1.0f)
      REXLOG_ERROR("[sst-menu] sstmainmenu.dat: main menu rows not spread ({})", error.empty() ? std::string("too large") : error);

    LogMainMenuCursor(s, "after");
  }

  // Shift swoosh after widening so its tails move too (1DD3F6FF / 52CB841F, BF3C75CD / ED29880F). Match bars and movie to it.
  constexpr uint32_t kSwooshGroups[2] = {0x1DD3F6FFu, 0xBF3C75CDu};

  void ShiftSwoosh(Scene &s)
  {
    // Stretch vertically to fill the bottom 1% of the screen.
    if (const float sy = float(std::clamp(sst::cvars::main_menu_swoosh_sy.Get(), 1.0, 1.1)); sy > 1.0f)
    {
      Bytes d, r;
      std::string error;
      int stretched = 0;

      if (s.ReplaceIfFits(scenes::StretchChildrenY(s.Dat(), s.dat_size, s.Rel(), s.rel_size, {kSwooshGroups[0], kSwooshGroups[1]}, sy, d, r, error, stretched), d, r, error))
        REXLOG_INFO("[sst-menu] sstmainmenu.dat: swoosh x{:.2f} taller ({} pieces)", sy, stretched);
      else
        REXLOG_ERROR("[sst-menu] sstmainmenu.dat: swoosh not stretched ({})", error.empty() ? std::string("too large") : error);
    }

    const float shift = SwooshDx();

    if (shift <= 0.0f)
      return;

    Bytes d, r;
    std::string error;
    int moved = 0;

    if (s.ReplaceIfFits(scenes::ShiftObjects(s.Dat(), s.dat_size, s.Rel(), s.rel_size, {kSwooshGroups[0], kSwooshGroups[1]}, shift, d, r, error, moved), d, r, error))
      REXLOG_INFO("[sst-menu] sstmainmenu.dat: swoosh moved {:.3f} right ({} objects)", shift, moved);
    else
      REXLOG_ERROR("[sst-menu] sstmainmenu.dat: swoosh not moved ({})", error.empty() ? std::string("too large") : error);
  }

  // VIDEO / KEY BINDINGS list arrows (video_page.cpp)
  void AddListArrows(Scene &s)
  {
    const scenes::ListCarets carets{kCaretUp, kCaretDown, kCaretHide, kCaretShow, kCaretColour};
    Bytes d, r;
    std::string error;

    if (s.ReplaceIfFits(scenes::AddListCarets(s.Dat(), s.dat_size, s.Rel(), s.rel_size, carets, d, r, error), d, r, error))
      REXLOG_INFO("[sst-menu] sstmainmenu.dat: list arrows added");
    else
      REXLOG_WARN("[sst-menu] sstmainmenu.dat: list arrows not added ({})", error.empty() ? std::string("too large") : error);
  }

  // Settings > GENERAL: fifth row (LANGUAGE; video_page.cpp)
  std::atomic<bool> g_general_row{false};

  void AddGeneralRow(Scene &s)
  {
    const scenes::GeneralRow row{kGeneralBar, kGeneralValues, kGeneralLabel, kGeneralValue, kGeneralCursorFrom, kGeneralCursorTo};
    Bytes d, r;
    std::string error;
    const bool ok = s.ReplaceIfFits(scenes::AddGeneralRow(s.Dat(), s.dat_size, s.Rel(), s.rel_size, row, d, r, error), d, r, error);
    g_general_row = ok;

    if (ok)
      REXLOG_INFO("[sst-menu] sstmainmenu.dat: GENERAL fifth row added");
    else
      REXLOG_WARN("[sst-menu] sstmainmenu.dat: GENERAL fifth row not added ({}); the list scrolls", error.empty() ? std::string("too large") : error);
  }

  // Desktop: seventh Settings row, EXTRAS above SAVE / LOAD (settings_row.h).
  void AddSettingsExtrasRow(Scene &s)
  {
    namespace sr = settings_row;
    const scenes::SettingsRow row{sr::kRow, sr::kBar, sr::kLabel, sr::kTextLabel, sr::kDownFrom, sr::kDownTo, sr::kWrapFrom, sr::kWrapTo, sr::kChooseFrom, sr::kChooseTo};
    Bytes d, r;
    std::string error;
    const bool ok = s.ReplaceIfFits(scenes::AddSettingsRow(s.Dat(), s.dat_size, s.Rel(), s.rel_size, row, d, r, error), d, r, error);
    SetSettingsSceneOk(ok);

    if (ok)
      REXLOG_INFO("[sst-menu] sstmainmenu.dat: Settings EXTRAS row added (above SAVE / LOAD)");
    else
      REXLOG_ERROR("[sst-menu] sstmainmenu.dat: Settings EXTRAS row not added ({})", error.empty() ? std::string("too large") : error);
  }

  // Achievements list (RECORDS) and unlock popup (MsgBox)
  void AddAchievements(Scene &s)
  {
    Bytes d, r;
    bool ok = false;

    if (sst::ach::BuildScene(s.name, s.Dat(), s.dat_size, s.Rel(), s.rel_size, d, r))
    {
      ok = s.Fits(d, r);

      if (ok)
        s.Replace(d, r);
      else
        REXLOG_ERROR("[sst-ach] {}: patched scene too large for its buffer ({} / {}, {} / {})", s.name, d.size(), s.dat_room, r.size(), s.rel_room);
    }

    sst::ach::SceneReady(s.name, ok);
  }

  // Apply ultrawide layout
  void AddWideLayout(Scene &s)
  {
    const float shift = hud::ShiftFor(CameraAspect());
    Bytes d, r;
    scenes::Stats stats;
    std::vector<std::string> log;
    std::string error;
    const uint32_t old_dat = s.dat_size, old_rel = s.rel_size;

    if (!scenes::Widen(s.name, s.Dat(), s.dat_size, s.Rel(), s.rel_size, shift, d, r, stats, &log, error))
    {
      REXLOG_WARN("[sst-menu] {}: no wide layout ({})", s.name, error);
      return;
    }

    if (!stats.Total())
      return;

    if (!s.Fits(d, r))
    {
      REXLOG_WARN("[sst-menu] {}: wide layout too large for its buffer ({} / {})", s.name, d.size(), s.dat_room);
      return;
    }

    s.Replace(d, r);
    REXLOG_INFO("[sst-menu] {}: wide layout (shift {:.3f}): {} bars, {} mirrored strips, {} cropped backgrounds, {} swoosh, {} stars (DAT {} -> {}, REL {} -> {} bytes)", s.name, shift, stats.bars, stats.strips, stats.cropped, stats.swoosh, stats.stars, old_dat, d.size(), old_rel, r.size());

    for (const std::string &line : log)
      REXLOG_INFO("[sst-menu]   {}", line);
  }

  // Add pause VIDEO row and scrollbar; patch DAT and REL together.
  void ZoomPauseMenu(Scene &s);

  void AddPauseVideoRow(Scene &s)
  {
    Bytes d(s.Dat(), s.Dat() + s.dat_size), r(s.Rel(), s.Rel() + s.rel_size);
    std::string error;

    // Scroll thumb texture from the yellow 3P tag
    uint32_t thumb_tex = pause::kYellowTag;

    {
      Bytes sd, sr;

      if (scenes::AddSubTexture(d.data(), d.size(), r.data(), r.size(), pause::kYellowTag, pause::kThumbTex, 0.4f, 0.6f, 0.5f, 0.85f, sd, sr, error))
      {
        d = std::move(sd);
        r = std::move(sr);
        thumb_tex = pause::kThumbTex;
      }
      else
      {
        REXLOG_WARN("[sst-menu] pause scroll thumb texture: {}", error);
        error.clear();
      }
    }

    pause::Relocs relocs;
    const auto new_dat = pause::PatchDat(d.data(), d.size(), relocs, error, thumb_tex);
    const auto new_rel = new_dat ? pause::PatchRel(r.data(), r.size(), relocs, error) : std::nullopt;
    const uint32_t old_dat = s.dat_size, old_rel = s.rel_size;
    const bool ok = new_dat && new_rel && s.Fits(*new_dat, *new_rel);
    SetPauseSceneOk(ok);

    if (!ok)
    {
      REXLOG_ERROR("[sst-menu] PauseMenu scene not patched: {}", error.empty() ? std::string("too large") : error);
      return;
    }

    s.Replace(*new_dat, *new_rel);
    REXLOG_INFO("[sst-menu] PauseMenu scene patched: VIDEO row (DAT {} -> {}, REL {} -> {} bytes)", old_dat, s.dat_size, old_rel, s.rel_size);

    if (video::kPhone && sst::cvars::pause_zoom.Get())
      ZoomPauseMenu(s);
  }

  // Phones: scale pause menu around panel 26F7E3DD (default 1.25).
  void ZoomPauseMenu(Scene &s)
  {
    constexpr float kX0 = 0.244f, kX1 = 0.757f, kY0 = 0.247f, kY1 = 0.664f;
    const float zoom = float(std::clamp(sst::cvars::pause_zoom_scale.Get(), 1.0, 2.2));

    if (zoom <= 1.01f)
      return;

    const float px = 0.5f * (kX0 + kX1), py = 0.5f * (kY0 + kY1);
    Bytes d, r;
    std::string error;

    // Widen YES / NO message scissors (835A96FE, 9646C3F9) to the inner box edges (x 0.252-0.754).
    {
      int n = 0;

      if (s.ReplaceIfFits(scenes::WidenObjectsX(s.Dat(), s.dat_size, s.Rel(), s.rel_size, {0x835A96FEu, 0x9646C3F9u}, 1.09f, 0.503f, d, r, error, n), d, r, error))
        REXLOG_INFO("[sst-menu] PauseMenu scene: the YES / NO boxes' message clip widened ({} scissors)", n);
      else
        REXLOG_ERROR("[sst-menu] PauseMenu scene: the YES / NO boxes' message clip not widened ({})", error.empty() ? std::string("too large") : error);

      error.clear();

      // Wrap message at clip width / zoom because the game measures text at scale 1.
      g_pause_message_wrap.store(zoom, std::memory_order_relaxed);
      REXLOG_INFO("[sst-menu] PauseMenu scene: the YES / NO boxes' message the rows' size (x{:.2f}), wrapped to its clip / {:.2f}", zoom, zoom);
    }

    if (s.ReplaceIfFits(scenes::ScalePage(s.Dat(), s.dat_size, s.Rel(), s.rel_size, kPausePage, kPauseZoomGroup, zoom, px, py, d, r, error), d, r, error))
    {
      SetPauseZoom(zoom, px, py);
      REXLOG_INFO("[sst-menu] PauseMenu scene: the pause menu x{:.2f} (about {:.3f}, {:.3f})", zoom, px, py);
    }
    else
      REXLOG_ERROR("[sst-menu] PauseMenu scene: the pause menu not scaled up ({})", error.empty() ? std::string("too large") : error);
  }
}
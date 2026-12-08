// Script start hook (sub_821CCA28: r4 name hash, r5 argument); redirect modules via FindScriptNode (guest.h).
// - "video": VIDEO page (tools/gen_graphics_script.py)
// - "splash": skippable intro (tools/gen_intro_script.py)
// - "pausemenu_match": VIDEO row (pause_patch.cpp); requires patched PauseMenu scene
// - "mainmenu": QUIT row (main_menu_quit.cpp); requires patched main menu scene
// - "options_general": GENERAL list with LANGUAGE
//
// Track title, menu and match state for input.

#include "game/effects_reset.h"
#include "game/mode.h"
#include "input/controls.h"
#include "input/touch_controls.h"
#include "menu/achievements.h"
#include "menu/main_menu_quit.h"
#include "menu/menu_internal.h"
#include "menu/pause_patch.h"
#include "menu/settings_row.h"
#include "menu/video_settings.h"
#include "menu/touch_menus.h"
#include "menu/vs_screen.h"

#include <rex/logging/log_category.h>
#include <rex/ppc/recompiled_code.h>

#include <algorithm>
#include <atomic>
#include <optional>
#include <unordered_map>
#include <vector>

extern "C" void __imp__sub_821CCA28(PPCContext &__restrict, uint8_t *);

namespace sst::menu
{
  namespace
  {
#include "menu/graphics_script.inc"
#include "menu/intro_script.inc"

    // Match scripts (Esc pauses): mainhud, ballgamehuds, tvhud
    constexpr uint32_t kMatchScripts[] = {0x2AF836AB, 0x8A7D60F5, 0x4D80CE71};

    // Menu scripts (Esc goes back): mainmenu, startscreen, charselect, posselect, results_*, challengemap, challengetourntree, tournament_*, tournresultsrankandscore, trophy_sequence*, onlinemenu, options_settings, awards, credits, nameentry, waitbeforespecialmatch, challengeinit
    constexpr uint32_t kMenuScripts[] = {0x9E754704, 0x1187AE2B, 0x4BC618A9, 0x2EC0986E, 0x1CC9C24A, 0x0BE84691, 0xB504251A, 0xF40FB5E4, 0x394ED102, 0x93F12D2E, 0x7BC4731A, 0x63C234A3, 0x5B3870AF, 0x5C03314A, 0x1F4FCE03, 0x96420D5C, 0x6552C391, 0x962D4940, 0xDD7C9C15, 0x10701090, 0xE33D3780, 0xCF7FABD5, 0x2EDF05C6, 0x104664B1, 0xC85542DA, 0xAA7B77F8, 0xC46F3B7A, 0x00D48D36};

    // Module debug strings offset at +28; allow a 0x400-byte tail.
    constexpr uint32_t kModuleDebugStrings = 28, kModuleTail = 0x400;

    using PatchFn = std::optional<std::vector<uint8_t>> (*)(const uint8_t *module, size_t size, std::string &error);

    // Cached script patches (0: failed) and required scene status
    struct PatchedScript
    {
      uint32_t hash;
      PatchFn patch;
      const char *feature;                           // Log label
      std::unordered_map<uint32_t, uint32_t> copies; // Original module -> patched copy
      bool scene_failed = false;
    };

    std::mutex g_mutex; // Protects patched scripts
    PatchedScript g_pause_script{pause::kScriptHash, pause::PatchScript, "pause menu VIDEO row"};

    // Phones: QUICK PLAY after MATCH
    std::optional<std::vector<uint8_t>> PatchMainMenu(const uint8_t *module, size_t size, std::string &error)
    {
      return quit::PatchScript(module, size, error, QuickPlayRow());
    }

    PatchedScript g_main_menu_script{quit::kScriptHash, PatchMainMenu, "QUIT"};

    // Desktop: EXTRAS row; requires patched Settings scene
    PatchedScript g_settings_script{kSettingsScript, settings_row::PatchScript, "Settings EXTRAS row", {}, true};

    template <size_t N>
    bool In(const uint32_t (&list)[N], uint32_t h)
    {
      return std::find(std::begin(list), std::end(list), h) != std::end(list);
    }

    // Redirect the script directory entry
    bool Redirect(uint8_t *base, uint32_t front_end, uint32_t hash, uint32_t module)
    {
      const uint32_t node = FindScriptNode(base, front_end, hash);

      if (!node)
        return false;

      if (Load32(base, node + kNodeModule) != module)
      {
        Store32(base, node + kNodeModule, module);
        REXLOG_INFO("[sst-menu] script {:08X} -> the port's version", hash);
      }

      return true;
    }

    // Cache a patched module once (0: failure); requires g_mutex.
    uint32_t PatchedCopy(uint8_t *base, PatchedScript &p, uint32_t module)
    {
      if (auto it = p.copies.find(module); it != p.copies.end())
        return it->second;

      p.copies[module] = 0; // No retry on failure
      const uint32_t debug = Load32(base, module + kModuleDebugStrings);

      if (debug < 0x20 || debug > 0x100000)
        return 0;

      std::vector<uint8_t> bytes(debug + kModuleTail);
      std::memcpy(bytes.data(), GuestPtr(base, module), bytes.size());
      std::string error;
      const auto out = p.patch(bytes.data(), bytes.size(), error);

      if (!out)
      {
        REXLOG_WARN("[sst-menu] {} disabled (script: {})", p.feature, error);
        return 0;
      }

      const uint32_t copy = CopyToGuest(base, out->data(), uint32_t(out->size()));

      if (copy)
        REXLOG_INFO("[sst-menu] {:08X} patched: {} ({} bytes at {:08X})", p.hash, p.feature, out->size(), copy);

      p.copies[module] = copy;
      return copy;
    }

    // Use patched module if enabled and scene is ready; otherwise restore original.
    void RedirectPatched(uint8_t *base, uint32_t front_end, PatchedScript &p, bool usable)
    {
      const uint32_t node = FindScriptNode(base, front_end, p.hash);

      if (!node)
        return;

      const uint32_t module = Load32(base, node + kNodeModule);
      std::lock_guard lock(g_mutex);
      usable = usable && !p.scene_failed;

      for (auto &[original, copy] : p.copies)
      {
        if (copy && module == copy)
        {
          if (!usable)
            Store32(base, node + kNodeModule, original);

          return;
        }
      }

      if (!usable)
        return;

      if (const uint32_t copy = PatchedCopy(base, p, module))
        Store32(base, node + kNodeModule, copy);
    }

    // Copy custom module to guest memory once
    uint32_t OwnModule(uint8_t *base, const uint8_t *script, uint32_t size, uint32_t &module, std::once_flag &once)
    {
      std::call_once(once, [&]
                     { module = CopyToGuest(base, script, size); });

      return module;
    }

    void RedirectToOwn(uint8_t *base, uint32_t front_end, uint32_t hash, uint32_t module, const char *name)
    {
      if (module && !Redirect(base, front_end, hash, module))
        REXLOG_WARN("[sst-menu] \"{}\" not found in the script directory", name);
    }

    // Screen state for input
    std::atomic<bool> g_mission_mode{false};
    std::atomic<bool> g_planet_map{false};

    void TrackScreens(uint32_t script)
    {
      // Mission mode: challengemap, challengeipselect or ballgamehuds until main menu
      if (script == 0x394ED102 || script == 0xC46F3B7A || script == 0x8A7D60F5)
      {
        if (!g_mission_mode.exchange(true))
          REXLOG_INFO("[sst-menu] missions / ball games: their objects cast shadows at SHADOWS LOW / MEDIUM too");
      }
      else if (script == quit::kScriptHash)
        g_mission_mode = false;

      // Map active until mission list, main menu or loading screen
      if (script == 0x394ED102)
        g_planet_map = true;
      else if (script == 0xC46F3B7A || script == quit::kScriptHash || script == 0xD052E6D9)
        g_planet_map = false;

      // Title screen: Start assigns player 1
      static bool title = false;

      // Touch: intro / title taps act as Start, then menu input
      if (script == kSplashScript || script == kStartScreenScript)
        sst::input::touch::SetScreen(sst::input::touch::Screen::kBoot);
      else if (script == quit::kScriptHash)
        sst::input::touch::SetScreen(sst::input::touch::Screen::kMenu);

      if (script == kStartScreenScript)
      {
        title = true;
        sst::input::SetTitleScreen(true);
      }
      else if (script == quit::kScriptHash && title)
      {
        title = false;
        sst::input::SetTitleScreen(false);
        sst::input::MarkGameStarted();
      }

      // Esc pauses matches and backs out of menus
      if (In(kMatchScripts, script))
        sst::input::SetInMatch(true);
      else if (In(kMenuScripts, script))
        sst::input::SetInMatch(false);
    }
  }

  bool IsPauseMenuModule(uint32_t module)
  {
    if (!module)
      return false;

    std::lock_guard lock(g_mutex);

    for (auto &[original, copy] : g_pause_script.copies)
    {
      if (module == original || module == copy)
        return true;
    }

    return false;
  }

  void SetPauseSceneOk(bool ok)
  {
    std::lock_guard lock(g_mutex);
    g_pause_script.scene_failed = !ok;
  }

  void SetQuitSceneOk(bool ok)
  {
    std::lock_guard lock(g_mutex);
    g_main_menu_script.scene_failed = !ok;
  }

  void SetSettingsSceneOk(bool ok)
  {
    std::lock_guard lock(g_mutex);
    g_settings_script.scene_failed = !ok;
  }
}

using namespace sst::menu;

extern "C" REX_FUNC(sub_821CCA28)
{
  const uint32_t front_end = ctx.r3.u32;
  ApplyCameraAspect(base);

  // Close KEY BINDINGS when its destination script starts
  if (ctx.r4.u32 == kControllerScript || ctx.r4.u32 == kSettingsScript)
    page::KeyBindingsClosed();

  // CONTROLS: Y opens KEY BINDINGS via the VIDEO script
  if (ctx.r4.u32 == kSettingsScript && controls::TakeOpenKeyBindings())
  {
    page::OpenKeyBindingsNext();
    ctx.r4.u64 = kVideoScript;
  }

  // Phones: replace CONTROLLER with TOUCH CONTROLS
  if (ctx.r4.u32 == kControllerScript && video::kPhone && sst::cvars::graphics_menu.Get() && sst::input::touch::Supported())
  {
    page::OpenTouchControlsNext();
    ctx.r4.u64 = kVideoScript;
  }

  // Phones: replace SAVE / LOAD with EXTRAS (autosave)
  if (ctx.r4.u32 == kSaveLoadScript && video::kPhone && sst::cvars::graphics_menu.Get() && sst::cvars::extras_menu.Get())
  {
    page::OpenExtrasNext();
    ctx.r4.u64 = kVideoScript;
  }

  // GENERAL uses the VIDEO script with the LANGUAGE row
  if (ctx.r4.u32 == kGeneralScript && sst::cvars::graphics_menu.Get() && sst::cvars::language_menu.Get())
  {
    page::OpenGeneralNext();
    ctx.r4.u64 = kVideoScript;
  }

  const uint32_t script = ctx.r4.u32;
  TrackScreens(script);
  vs::OnScriptStart(base, front_end, script);

  if (sst::cvars::graphics_menu.Get())
  {
    if (script == pause::kScriptHash)
    {
      RedirectPatched(base, front_end, g_pause_script, true);
      page::PauseMenuStarted();
    }

    if (script == quit::kScriptHash)
      RedirectPatched(base, front_end, g_main_menu_script, ExtraMainMenuRow());

    if (script == kSettingsScript)
      RedirectPatched(base, front_end, g_settings_script, !video::kPhone && sst::cvars::extras_menu.Get());

    if (script == kVideoScript)
    {
      static uint32_t module = 0;
      static std::once_flag once;
      RedirectToOwn(base, front_end, kVideoScript, OwnModule(base, kGraphicsScript, sizeof(kGraphicsScript), module, once), "video");
    }
  }

  if (script == kSplashScript && sst::cvars::skip_intro.Get())
  {
    static uint32_t module = 0;
    static std::once_flag once;
    RedirectToOwn(base, front_end, kSplashScript, OwnModule(base, kIntroScript, sizeof(kIntroScript), module, once), "splash");
  }

  // Options > ACHIEVEMENTS / RECORDS (achievements.cpp)
  sst::ach::OnScriptStart(ctx, base, front_end, script);

  // Reset particles and stop recent emitters on results or loading screens (effects_reset.cpp).
  if (script == 0xF40FB5E4u || script == 0x0BE84691u)
    sst::game::effects::Reset(true, "a results screen");
  else if (script == 0xD052E6D9u)
    sst::game::effects::Reset(true, "a loading screen");

  __imp__sub_821CCA28(ctx, base);

  // Track the running module for touch menus after script start
  static std::once_flag touch_once;
  std::call_once(touch_once, touch_menus::Install);
  touch_menus::OnScriptStarted(base, front_end, script);
}

bool sst::game::MissionMode()
{
  return sst::menu::g_mission_mode.load(std::memory_order_relaxed);
}

bool sst::game::PlanetMap()
{
  return sst::menu::g_planet_map.load(std::memory_order_relaxed);
}
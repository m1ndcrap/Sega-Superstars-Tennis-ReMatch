// Texts the port adds or renames: the text lookup hook (sub_82594AD0) answers the port's own ids from a guest pool and swaps a few of the game's while a port dialog borrows a message box.

#include "input/controls.h"
#include "input/touch_controls.h"
#include "menu/video_settings.h"
#include "menu/main_menu_quit.h"
#include "menu/achievements.h"
#include "menu/menu_internal.h"
#include "menu/pause_patch.h"
#include "menu/port_text.h"
#include "menu/restart.h"
#include "menu/settings_row.h"

#include <rex/logging/log_category.h>
#include <rex/ppc/recompiled_code.h>

#include <algorithm>
#include <atomic>
#include <unordered_map>

namespace sst::menu
{
  namespace
  {
    constexpr uint32_t kPoolSize = 0x10000;
    constexpr uint32_t kTextIdBase = 0x53540000;       // the port's ids: kTextIdBase + n (made on demand) and a few fixed ones
    constexpr uint32_t kTextQuitQuestion = 0x5354FF12; // QUIT dialog body

    // The game's texts the port renames: "CONTROLLER" (Settings title and item - same id as the page's layer hash -, pause row) and "Xbox LIVE" (the main menu item and its header)
    constexpr uint32_t kTextController[] = {0x2E29AD95, 0xABB4502D, 0x193DCBAD};
    constexpr uint32_t kTextXboxLive[] = {0xA1B21EAB, 0x2815E3A5};

    // (phones, touch) The title screen's autosave notice (MCMsgs: "This game uses auto save ...") and the save messages' OK (a tap anywhere answers them: touch_menus MsgBoxTap)
    constexpr uint32_t kTextAutosaveNotice = 0x74A6362F;
    constexpr uint32_t kTextSaveOk[] = {0x0764577A, 0x0A9F2DCC, 0x2965471E, 0x29837216, 0x3E098855, 0x55055849, 0x63C25493, 0x6B443EDE, 0x72BC8940, 0x796D7FC8, 0x9505DD81, 0x956606D9, 0x95F4223B, 0x9A785D80, 0x9F63A8CE, 0xA2DA9BF6, 0xB5DB3E22, 0xBD63ECA4, 0xBF08E682, 0xC8DCF2E6, 0xF18D64E3, 0xF49CF1A6};

    // The restart dialog: the game's one-button (OK) message "NO CHANNELS FOUND" with other texts
    constexpr uint32_t kRestartBody = 0x84D43E5B;  // "Unable to find any Superstars Channels"
    constexpr uint32_t kRestartTitle = 0xEDDAB5CE; // "NO CHANNELS FOUND"

    struct Pool
    {
      std::mutex mutex;
      uint32_t base = 0, used = 0; // guest block
      bool tried = false;
      std::unordered_map<std::string, uint32_t> ids; // string -> text id
      std::unordered_map<uint32_t, uint32_t> texts;  // text id -> guest string (the fixed ids too)
    } g_pool;

    std::atomic<bool> g_restart_dialog{false}, g_quit_dialog{false};

    // A string in the pool; 0 when full. Under g_pool.mutex
    uint32_t Put(uint8_t *base, const std::string &text)
    {
      const uint32_t n = uint32_t(text.size()) + 1;

      if (!g_pool.base || g_pool.used + n > kPoolSize)
        return 0;

      const uint32_t at = g_pool.base + g_pool.used;
      std::memcpy(GuestPtr(base, at), text.c_str(), n);
      g_pool.used += n;
      return at;
    }

    // The pool and the fixed ids the patched scenes use (once). Under g_pool.mutex
    bool EnsurePool(uint8_t *base)
    {
      if (g_pool.tried)
        return g_pool.base != 0;

      g_pool.tried = true;
      g_pool.base = GuestAlloc(kPoolSize);

      if (!g_pool.base)
      {
        REXLOG_ERROR("[sst-menu] could not allocate guest memory for the port's texts");
        return false;
      }

      const std::pair<uint32_t, const char *> fixed[] = {
          {pause::kTextBlank, " "},
          {pause::kTextVideo, "VIDEO"},
          {quit::kTextLabel, "QUIT"},
          {quit::kTextDescription, "Close the game and return to the desktop."},
          {kTextQuitQuestion, "Are you sure you want to quit to the desktop?"},
      };

      for (auto [id, text] : fixed)
        g_pool.texts.emplace(id, Put(base, text));

      return true;
    }

    // Under g_pool.mutex
    uint32_t MakeId(uint8_t *base, const std::string &text)
    {
      if (auto it = g_pool.ids.find(text); it != g_pool.ids.end())
        return it->second;

      if (!EnsurePool(base))
        return 0;

      const uint32_t at = Put(base, text);

      if (!at)
        return 0;

      const uint32_t id = kTextIdBase + uint32_t(g_pool.ids.size());
      g_pool.ids.emplace(text, id);
      g_pool.texts.emplace(id, at);
      return id;
    }

    // The guest string for one of the port's ids; 0 if unknown. Under g_pool.mutex
    uint32_t Find(uint8_t *base, uint32_t id)
    {
      EnsurePool(base);
      const auto it = g_pool.texts.find(id);
      return it != g_pool.texts.end() ? it->second : 0;
    }

    // `english` in the game's language and in the characters of the fonts of scene `stem` (port_text.h). Under g_pool.mutex
    uint32_t Localized(uint8_t *base, const char *english, std::string_view stem)
    {
      return Find(base, MakeId(base, sst::text::Fit(base, sst::text::Tr(english), stem)));
    }

    // What the port shows instead of the game's text `id` (0: the game's)
    uint32_t Replacement(uint8_t *base, uint32_t id)
    {
      auto in = [id](const auto &list)
      { return std::find(std::begin(list), std::end(list), id) != std::end(list); };

      std::lock_guard lock(g_pool.mutex);

      // (the message box's texts: MsgBox's fonts). The restart dialog borrows the YES / NO message the QUIT dialog uses
      if (g_restart_dialog && (id == quit::kMessageBody || id == kRestartBody))
        return Localized(base,
                         RestartCloses() ? "The game needs to restart to apply the new settings. The app will now close and you will need to reopen. Close now?" : "The game needs to restart to apply the new settings. Restart now?",
                         "msgbox"); // iOS closes, the player reopens it

      if (g_restart_dialog && (id == quit::kMessageTitle || id == kRestartTitle))
        return Localized(base, "RESTART REQUIRED", "msgbox");

      // QUIT dialog: the game's "RETURN TO ONLINE MENU" YES / NO message
      if (g_quit_dialog && (id == quit::kMessageBody || id == quit::kMessageTitle))
        return Localized(base, id == quit::kMessageBody ? "Are you sure you want to quit to the desktop?" : "QUIT", "msgbox");

      // The title screen's PRESS START (its three forms): blank with touch controls - the overlay draws TOUCH SCREEN there (the title font has no C or H)
      if ((id == 0xB1871B44u || id == 0xE9F4569Du || id == 0xF90819DBu) && sst::input::touch::Active() && video::kPhone)
        return Find(base, pause::kTextBlank);

      // Phones with touch: the autosave notice without storage devices, and its OK as what to do
      if (id == kTextAutosaveNotice && sst::input::touch::Active() && video::kPhone)
        return Localized(base, "This game saves your progress automatically. Do not close the app or turn off your device while the game is saving.", "msgbox");

      if (in(kTextSaveOk) && sst::input::touch::Active() && video::kPhone)
        return Localized(base, "TOUCH SCREEN TO CONTINUE", "msgbox");

      // The main menu's QUIT row and its description (phones: QUICK PLAY)
      if (id == quit::kTextLabel)
        return Localized(base, QuickPlayRow() ? "QUICK PLAY" : "QUIT", "sstmainmenu");

      if (id == quit::kTextDescription)
        return Localized(base, QuickPlayRow() ? "Jump straight into a match." : "Close the game and return to the desktop.", "sstmainmenu");

      // Desktop: the Settings list's EXTRAS row (above SAVE / LOAD)
      if (id == settings_row::kTextLabel)
        return Localized(base, "EXTRAS", "sstmainmenu");

      // Phones: the Settings list's SAVE / LOAD row is EXTRAS (sst_extras_menu)
      if (id == 0xE7A4701Cu && video::kPhone && sst::cvars::extras_menu.Get() && sst::cvars::graphics_menu.Get())
        return Localized(base, "EXTRAS", "sstmainmenu");

      // (the pause menu's CONTROLLER row: its fonts have few letters)
      if (in(kTextController) && sst::cvars::controls_name.Get())
        return Localized(base, "CONTROLS", id == kTextController[2] ? "pausemenu" : "sstmainmenu");

      if (in(kTextXboxLive) && sst::cvars::online_play_name.Get())
        return Localized(base, "ONLINE PLAY", "sstmainmenu");

      if ((id & 0xFFFF0000u) == kTextIdBase)
        return Find(base, id);

      return 0;
    }
  }

  uint32_t TextId(uint8_t *base, const std::string &text)
  {
    std::lock_guard lock(g_pool.mutex);
    return MakeId(base, sst::text::Tr(text)); // (the port's menu texts: translations in plain A-Z, port_text.cpp)
  }

  void SetRestartDialogUp(bool up)
  {
    g_restart_dialog = up;
    sst::input::SetDialogUp(up); // (a YES / NO box: Esc = B = NO)
  }
  void SetQuitDialogUp(bool up) { g_quit_dialog = up; }
  bool QuitDialogUp() { return g_quit_dialog; }
}

using namespace sst::menu;

extern "C" void __imp__sub_82594AD0(PPCContext &__restrict, uint8_t *);

// SumoTool: text tables r3, text id r4 -> string (0 if not found)
extern "C" REX_FUNC(sub_82594AD0)
{
  uint32_t text = 0;

  if (sst::ach::ResolveText(base, ctx.r4.u32, text))
  {
    ctx.r3.u32 = text;
    return;
  }

  if (const uint32_t replaced = Replacement(base, ctx.r4.u32))
  {
    ctx.r3.u32 = replaced;
    return;
  }

  __imp__sub_82594AD0(ctx, base);
}
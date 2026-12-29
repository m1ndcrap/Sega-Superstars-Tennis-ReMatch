// Touch menu navigation on phones. Taps arrive on the SDL thread and run on the script thread.
// Main menu and match setup use native 3:6 events; character select uses 3:5 pad presses.
// Hit tests use animated scene positions; cursor positions use script slots or highlights.

#pragma once

#include <rex/ppc/context.h>

#include <cstdint>

namespace sst::menu::touch_menus
{
  // Register the tap handler
  void Install();

  // Track screen modules after script start (sub_821CCA28)
  void OnScriptStarted(uint8_t *base, uint32_t front_end, uint32_t script);

  // Hide the main menu category highlight until touch or controller input
  bool MainMenuHideCursor(uint8_t *base, uint32_t vm, uint32_t &row, uint32_t &highlight);

  // Diagnostics: where the cursor's ball is next to the row it stands on, once the list has settled
  void MainMenuCursorSample(PPCContext &ctx, uint8_t *base, uint32_t vm, int level);

  // Main menu category list (level 0) before the first tap
  bool IsMainMenuVm(uint8_t *base, uint32_t vm);

  // Native call state (sub_821DFBC0)
  struct Pending
  {
    uint32_t id = 0;
    uint32_t result = 0; // Native result {value, type}
    uint32_t vm = 0;
    uint32_t arg0 = 0;       // 3:6 input channel
    uint32_t arg1 = 0;       // 3:5 event / channel
    int screen = -1;         // Screen ID (-1: unhandled)
    bool flip_y = false;     // Phone HUD fade Y coordinate
    bool ball_timer = false; // Ball game timer (9:28), stopped during previews
    bool singles = false;    // Singles check (9:38), PARTNER / camera
    bool music = false;      // Court intro music navigation (3:18)
    bool superstar = false;  // Superstar activation (9:61)
    int list = 0;            // Scrollable list: RECORDS (1), ACHIEVEMENTS (2)
    uint32_t list_vm = 0, list_result = 0;
    int show_navbar = 0;      // Restore navbar on controller input (1: buttons, 2: strip)
    bool trace_only = false;  // Log unhandled screen input
    bool hide_navbar = false; // Hide navbar during touch input
  };

  // Replace navbar with the touch Back button
  bool HideNavbar();

  Pending BeforeNative(PPCContext &ctx, uint8_t *base, uint32_t id);

  // Read a script global (false: not found). Game thread only
  bool ReadScriptGlobal(uint8_t *base, uint32_t hash, uint32_t &value);
  void AfterNative(PPCContext &ctx, uint8_t *base, const Pending &p);

  // Restore mission cursor after scroll sound (7:1)
  void SoundPlayed(uint8_t *base, uint32_t vm);

  // Track pause menu player and vibration value (9:147)
  void VibrationRead(uint8_t *base, uint32_t player, uint32_t result);

  // Superstar cutscene active within 300 ms (touch only, any thread)
  bool SuperstarCutscene();
}
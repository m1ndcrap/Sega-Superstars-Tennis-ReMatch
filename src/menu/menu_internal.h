// Menu source files:
// - graphics_menu.cpp: startup, settings and feature cvars
// - video_settings.cpp: VIDEO rows, presets and sst_settings.ini
// - video_page.cpp: VIDEO, KEY BINDINGS and pause VIDEO natives
// - natives.cpp: script VM hooks and custom natives (group 0x53)
// - controls_page.cpp: controller diagrams, KEY BINDINGS and vibration
// - script_start.cpp: replacement menu and intro scripts
// - scene_files.cpp: scene loading, custom rows, arrows and wide layouts
// - menu_texts.cpp: custom text; camera_aspect.cpp: camera aspect ratio

#pragma once

#include "menu/guest.h"

#include "platform/cvars.h"

#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

SST_CVAR_DECLARE(bool, graphics_menu);
SST_CVAR_DECLARE(bool, skip_intro);
SST_CVAR_DECLARE(bool, online_play_name);
SST_CVAR_DECLARE(bool, quit_item);

namespace sst::menu
{
  // Phones: QUICK PLAY replaces QUIT (graphics_menu.cpp)
  bool QuickPlayRow();

  // Extra main menu row (QUIT or QUICK PLAY)
  inline bool ExtraMainMenuRow()
  {
    return sst::cvars::quit_item.Get() || QuickPlayRow();
  }
}

SST_CVAR_DECLARE(bool, language_menu);
SST_CVAR_DECLARE(bool, extras_menu); // EXTRAS: replaces SAVE / LOAD on phones, above it on desktop
SST_CVAR_DECLARE(bool, controls_name);
SST_CVAR_DECLARE(bool, controller_diagram);
SST_CVAR_DECLARE(bool, wide_layouts);

// Scene natives (manager 0x82DB4370): r3 result, r5 values, r6 types, r7 count
extern "C" void sub_82282BB8(PPCContext &__restrict, uint8_t *); // 4:4 show (object)
extern "C" void sub_82282C28(PPCContext &__restrict, uint8_t *); // 4:5 hide (object)
extern "C" void sub_82282AA0(PPCContext &__restrict, uint8_t *); // 4:10 animate (object, from label, to label, flags)
extern "C" void sub_82283318(PPCContext &__restrict, uint8_t *); // 4:18 alpha (object, 0-255)
extern "C" void sub_8227DBB8(PPCContext &__restrict, uint8_t *); // 9:85 get main pad vibration (pad +76)
extern "C" void sub_8227DC70(PPCContext &__restrict, uint8_t *); // 9:86 set vibration and saved value
extern "C" void sub_82582110(PPCContext &__restrict, uint8_t *); // Scene manager 0x82DB4370: hash -> object (+0xB: alpha)

namespace sst::menu
{
  // Script name hashes (lookup2)
  constexpr uint32_t kVideoScript = 0x4B585196;       // "video": replaced VIDEO page
  constexpr uint32_t kSettingsScript = 0x10701090;    // "options_settings": Settings list
  constexpr uint32_t kControllerScript = 0x5ABCAE69;  // "controller": Settings > CONTROLLER
  constexpr uint32_t kSplashScript = 0x0ED21739;      // "splash": boot intro
  constexpr uint32_t kStartScreenScript = 0x1187AE2B; // "startscreen": title screen
  constexpr uint32_t kSaveLoadScript = 0xECCE342A;    // "saveload": SAVE / LOAD (EXTRAS on phones)
  constexpr uint32_t kGeneralScript = 0x0EF38D57;     // "options_general": replaced GENERAL page

  // GENERAL fifth row: bar, values, text and cursor keys (scene_rows.cpp / scene_files.cpp)
  constexpr uint32_t kGeneralBar = 0x53474E01, kGeneralValues = 0x53474E02, kGeneralLabel = 0x53474E03, kGeneralValue = 0x53474E04;
  constexpr uint32_t kGeneralCursorFrom = 0x53474E10, kGeneralCursorTo = 0x53474E11;

  // Settings list arrow objects and keys (scene_files.cpp / video_page.cpp)
  constexpr uint32_t kCaretUp = 0x53564301, kCaretDown = 0x53564302, kCaretHide = 0x53564310, kCaretShow = 0x53564311;

  // Custom script natives (group 0x53)
  constexpr uint32_t kNativeGroup = 0x53;

  enum Native : uint32_t
  {
    // VIDEO / KEY BINDINGS page (tools/gen_graphics_script.py)
    kBegin = 0,
    kEvent = 1, // (list event)
    kLabel = 2, // (visible row 0-3) -> text id
    kValue = 3, // (visible row 0-3) -> text id

    kResult = 4,

    // Pause VIDEO page (pause_patch.h)
    kPauseEvent = 5,
    kPauseBegin = 6,
    kPauseLabel = 7,
    kPauseValue = 8,
    kRestart = 9, // Restart confirmed
    kPauseStep = 10,

    // Boot intro (tools/gen_intro_script.py)
    kIntroBegin = 11, // Clear earlier Start / A presses
    kIntroSkip = 12,  // (ms) -> 1 on new Start / A or timer expiry (ms > 0)
    kIntroTimer = 13, // Start hold timer

    // QUIT (main_menu_quit.h)
    kQuitDialogBegin = 14,
    kQuitDialogEnd = 15,
    kQuit = 16,
    kQuitEscape = 17,

    // Shared VIDEO / KEY BINDINGS hooks (tools/gen_graphics_script.py)
    kPageTitle = 18,        // -> title text id
    kPageFrame = 19,        // every frame -> 1: redraw
    kPageReturnCursor = 20, // Return Settings cursor + 1
    kPageReturnScript = 21, // Return script on exit
    kPageRows = 22,         // Visible rows (4, or 5 for GENERAL if available)
    kPageCursorKey = 23,    // Cursor keys: 0 from, 1 to, 2 current row at start
    kRestartCancel = 24,    // Cancel restart: restore current-run settings and stay on page

    // QUICK PLAY on phones (main_menu_quit.h)
    kQuickPlay = 30, // 1: queue QUICK PLAY for next input read; 0: QUIT
    kMainStepUp = 31,
    kMainStepDown = 32, // Next category by visual order (QUICK PLAY after MATCH)

    // Pause CONTROLS on phones (pause_patch.h)
    kPauseTouchNext = 33, // Open TOUCH CONTROLS next
    kPausePageRow = 34,   // Return row (CONTROLS 2, VIDEO 6)

    // Settings > EXTRAS on desktop (settings_row.h)
    kSettingsExtrasNext = 35, // Open EXTRAS next
  };

  // graphics_menu.cpp:
  // Guards VIDEO settings and page state
  std::mutex &MenuMutex();

  // Quit or exit after launching a restarted copy
  void RequestQuit();

  // menu_texts.cpp:
  // Cached guest text ID (0: pool full)
  uint32_t TextId(uint8_t *base, const std::string &text);

  // Replace active dialog text with port text
  void SetRestartDialogUp(bool up);
  void SetQuitDialogUp(bool up);
  bool QuitDialogUp();

  // video_page.cpp:
  namespace page
  {
    // Handle page natives (true if handled)
    bool HandleNative(PPCContext &ctx, const NativeCall &call, uint32_t index);

    // Scene animations queued until the native returns
    struct Anim
    {
      uint32_t object, key; // kAnimShow / kAnimHide, otherwise animate to key (4:10)
    };

    constexpr uint32_t kAnimShow = 0, kAnimHide = 1;
    std::vector<Anim> TakeAnims();

    // Dim unsupported RESOLUTION values; restore on exit or when valid. Call outside page lock.
    void UpdateDims(PPCContext &ctx, uint8_t *base);

    // Show scroll bar only on pause VIDEO page
    bool ScrollBarShown();

    // Touch page active within 300 ms (VIDEO, GENERAL, KEY BINDINGS; pause VIDEO)
    bool TouchPageUp(bool &pause);

    // Queue tap on a row (16:9 layout); true if hit
    bool TouchTap(float x, float y);

    // Scroll list by rows (negative: up)
    bool TouchScroll(int rows);
    bool TouchScrollTo(float f); // Scroll fraction 0-1; false if no bar

    // Touch event per frame (3:6 / kPauseEvent): 0 left, 1 right, 2 up, 3 down, 4 select, 5 back, -1 none
    int TouchStep();
    bool ConfirmOffered(); // Not KEY BINDINGS or leaving

    // Reset pause VIDEO state on pause menu entry
    void PauseMenuStarted();

    // KEY BINDINGS active (CONTROLS > Y)
    bool KeyBindingsUp();

    // Open KEY BINDINGS after CONTROLS exits via Y; track return page
    void OpenKeyBindingsNext();

    // Open GENERAL next using VIDEO script
    void OpenGeneralNext();

    // Phones: open EXTRAS from SAVE / LOAD row
    void OpenExtrasNext();

    // Phones: open TOUCH CONTROLS from Settings or pause menu
    void OpenTouchControlsNext();
    bool TouchControlsUp();
    void KeyBindingsClosed();
  }

  // controls_page.cpp:
  namespace controls
  {
    // Handle game natives; true if original was called
    bool OnNative(PPCContext &ctx, uint8_t *base, uint32_t id);

    // Consume KEY BINDINGS request from CONTROLS (Y)
    bool TakeOpenKeyBindings();

    // Direct scene native: r3 result, r4 kept, r5 values, r6 types, r7 count; bypass VM stack
    void SceneCall(PPCContext &ctx, uint8_t *base, void (*native)(PPCContext &__restrict, uint8_t *), const uint32_t *values, const uint8_t *types, uint32_t count);
    void SceneShow(PPCContext &ctx, uint8_t *base, uint32_t object, bool show);
    int ObjectAlpha(PPCContext &ctx, uint8_t *base, uint32_t hash); // -1: object not found
    void SetObjectAlpha(PPCContext &ctx, uint8_t *base, uint32_t hash, uint32_t alpha);

    // Hide objects (alpha 0) or restore saved alpha
    void FadeObjects(PPCContext &ctx, uint8_t *base, const uint32_t *hashes, size_t count, bool hide);

    // Keep hidden objects at alpha 0 despite animations
    void KeepFaded(PPCContext &ctx, uint8_t *base, const uint32_t *hashes, size_t count);

    // Dim text to half alpha each frame; restore when dim is false
    struct Dim
    {
      uint32_t hash;
      bool active = false;
      uint8_t written = 0, original = 0xFF;
    };

    void DimText(PPCContext &ctx, uint8_t *base, Dim &d, bool dim);
  }

  // script_start.cpp: original or patched pause menu module
  bool IsPauseMenuModule(uint32_t module);

  // Track scene availability for patched scripts
  void SetPauseSceneOk(bool ok);
  void SetQuitSceneOk(bool ok);
  void SetSettingsSceneOk(bool ok);

  // scene_files.cpp: GENERAL fifth row available (otherwise scroll four rows)
  bool GeneralRowOk();

  // scene_files.cpp: phone main menu zoom (1: none); MainMenuUnzoom maps taps back
  constexpr uint32_t kMainMenuPage = 0x83D07B85, kMainMenuZoomGroup = 0x51554A00;
  constexpr float kMainMenuZoomPivotX = 0.0f, kMainMenuZoomPivotY = 0.12f;
  constexpr float kMainMenuTextDx = 0.085f;   // Phone label and cursor shift left (layout units)
  constexpr float kMainMenuScissorDx = 0.04f; // Widen phone row scissors for larger labels
  constexpr uint32_t kMainMenuBall = 0xB7980805, kMainMenuCategoryPage = 0xEC1E7D83;
  void SetMainMenuZoom(float zoom);
  void SetMainMenuSpacing(float spacing); // Phone SpacePage spacing for hit tests
  float MainMenuSpacing();
  float MainMenuZoom();

  // scene_files.cpp: phone pause menu zoom (1: none); PauseUnzoom maps taps back
  constexpr uint32_t kPausePage = 0x1A29A09F, kPauseZoomGroup = 0x53560070;
  struct PauseZoomInfo
  {
    float zoom = 1.0f, px = 0.5f, py = 0.5f;
  };
  void SetPauseZoom(float zoom, float px, float py);
  PauseZoomInfo PauseZoom();

  inline void PauseUnzoom(float &x, float &y)
  {
    const PauseZoomInfo z = PauseZoom();
    x = z.px + (x - z.px) / z.zoom;
    y = z.py + (y - z.py) / z.zoom;
  }

  inline void MainMenuUnzoom(float &x, float &y)
  {
    const float z = MainMenuZoom();
    x = kMainMenuZoomPivotX + (x - kMainMenuZoomPivotX) / z;
    y = kMainMenuZoomPivotY + (y - kMainMenuZoomPivotY) / z;
  }

  // Camera aspect (16:9 in game 4:3 mode; cameras already 4:3)
  float CameraAspect();

  // Set boot camera aspect (null base: hooks only)
  void ApplyCameraAspect(uint8_t *base);

  // scene_files.cpp: wide layouts enabled at boot above 16:9
  bool WideLayouts();
}

namespace sst::menu::results
{
  // Phone results menu scale about its centre (Results.DAT)
  float MenuScale();
}

// Phone row scaling (scene_files.cpp / touch_menus.cpp)
namespace sst::menu::listrows
{
  // Message box rows: grow one or two options upward from the last row bottom
  constexpr float kMsgBoxRow0 = 0.522f, kMsgBoxPitch = 0.056f, kMsgBoxRowH = 0.0534f;
  float MsgBoxRowScale(int count);

  // Drawn top of row i of count
  float MsgBoxRowTop(int count, int i);

  // Mission and ball game tile scales about their centres (challsel.dat / ballgames.dat)
  float MissionRowScale();
  float BallRowScale();
}

// Super Monkey Ball timer pill key Y values (bghuds.dat, scene_files.cpp)
namespace sst::menu::balltimer
{
  struct KeyY
  {
    uint32_t hash, addr; // Object hash and guest key Y address
    float y;             // Original Y under GOAL bar
  };

  const std::vector<KeyY> &Keys();
}

namespace sst::menu::charselect
{
  // Phone character select portrait / strip scale (CharSelect.DAT group 886618A3) about kPivotX / kPivotY
  constexpr float kPivotX = 0.443f, kPivotY = 0.841f;
  float Scale();
  inline float MapX(float x) { return kPivotX + (x - kPivotX) * Scale(); }

  // Shift scaled strip down to preserve portrait bottoms
  float NudgeY();
  inline float MapY(float y) { return kPivotY + (y - kPivotY) * Scale() + NudgeY(); }
}
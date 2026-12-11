// Touch controls: on-screen DualSense on 1P (sst_touch_controls). Menu taps use sst_touch_menus.

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>

namespace rex::hid
{
  struct PadState;
}

namespace sst::input::touch
{
  // Touch support: iOS or sst_touch_controls = on
  bool Supported();

  // Start watching touches; false if unsupported or disabled
  bool Start();

  // Read gamepad state; false if inactive
  bool ReadPad(rex::hid::PadState &out);

  // Use phone vibration when no controller is connected
  void Vibrate(uint16_t left, uint16_t right);

  // Touch device active on 1P, even with the pad hidden
  bool Active();
  // Hide touch controls when a physical pad becomes active
  void PadUsed();

  // Show the pad during gameplay or with sst_touch_menus off; otherwise handle taps
  bool PadShown();

  // Boot/title or menus (matches use input::InMatch())
  enum class Screen
  {
    kBoot,
    kMenu
  };
  void SetScreen(Screen screen);

  // Menu tap in 16:9 layout coordinates (0..1; x may extend beyond); false if no item hit
  using TapHandler = bool (*)(float x, float y);
  void SetTapHandler(TapHandler handler);

  // Swipe from layout (x, y): rows down, cols right; true suppresses the tap
  using SwipeHandler = bool (*)(int rows, int cols, float x, float y);
  void SetSwipeHandler(SwipeHandler handler);

  // Scrollbar drag handler: list top (0..1)
  using ScrollHandler = void (*)(float top);
  void SetScrollHandler(ScrollHandler handler);

  // Scrollbar: layout x, frame y0..y1, top/size fractions (size 1 hides it); draw=false uses the game's bar
  void MenuScrollBarFrame(float x, float y0, float y1, float top, float size, bool draw = true, float half_width = 0.011f);

  // Slider handler: layout x, frame y; accept down to receive subsequent moves
  using SliderHandler = bool (*)(float x, float y, bool down);
  void SetSliderHandler(SliderHandler handler);

  // Pan handler: finger 0/1, phases 0 down, 1 move, 2 lift; true accepts or reports a drag
  using PanHandler = bool (*)(int finger, float fx, float fy, int phase);
  void SetPanHandler(PanHandler handler);
  void PlaceRingsFrame(const float *x, const float *y, int count, int current); // Match setup position rings (layout x, frame y; current=-1: none)

  // Results buttons per frame: layout x, frame y, half sizes/text in frame heights; pressed=-1: none
  void ResultsButtonsFrame(float left_x, float right_x, float y, float half_w, float half_h, float text, const char *left, const char *right, int pressed);
  void ResultsButtonsHold(int pressed, int64_t ms);                                                                     // Keep buttons visible for ms; pressed=-1: none
  void ResultsButtonsDrop();                                                                                            // Hide until the next frame
  void ResultsButtonsFadeOut(int pressed, int64_t delay_ms);                                                            // Highlight, then fade over 300 ms after delay_ms
  void ResultsButtonsUnfade();                                                                                          // Clear fade for a new menu
  void PosArrowsFrame(const float *ys, int count, int cursor, float left_x, float right_x, float half_w, float half_h); // Match setup arrows except cursor row (layout x, frame y, half sizes in frame heights)
  void TapScreenFrame();

  // Show PARTNER (L1) only in doubles
  void SetDoubles(bool doubles);

  // Set ball game stadium (0-7, -1: none) and available buttons
  void SetBallGame(int stadium);

  // Show Back when offered, except on the main menu
  void SetMenuBack(bool shown);
  void SetMenuBackSpot(float x, float y);
  void SetMenuBackY(float fy); // Back frame y (< 0: default top left)

  // Scale phone pause menu and touch panel around layout (px, py)
  void SetPauseZoom(float zoom, float px, float py);
  void MusicBarFrame(); // Enable court intro music taps; step -1/1, 0: none
  int TakeMusicStep();
  void MainMenuFrame();
  void SetMainMenuUp(bool up); // Hide Back while the main menu script is active
  void NoBackFrame();          // Hide Back for 400 ms during dialogs
  void MenuConfirmFrame();     // Show Confirm (A) on settings pages

  // Hide pad during cutscenes; tap skips, pause_button keeps Options visible
  void SetCutscene(bool up, bool pause_button = true);

  // Match cutscene active, tracked by HUD natives
  bool MatchCutsceneUp();

  // Enable SUPERSTAR when 1P meter is full (mainhud 9:10, 0..60)
  void SetSuperstarReady(bool ready);

  // Edit layout: drag/pinch, confirm to save, cancel to restore; disable game input
  void BeginLayoutEdit();

  // Draw touch help and layout buttons each frame (pause: pause menu panel)
  void TouchHelpFrame(bool pause, int hold_ms = 0); // Extend visibility by hold_ms
  void TouchHelpEnd();

  // Replace PRESS START with TOUCH SCREEN at layout position and game alpha
  void TitleTextFrame(float lx, float ly, float alpha);

  // Front-end menus active (not boot/title or match)
  bool OnMenus();                          // Hide panel when leaving the page
  bool TouchHelpUp(bool *pause = nullptr); // Touch help visible; pause indicates pause menu
  bool LayoutEditing();
  void ResetLayout();

  // Phone vibration toggle: -1 hides it; game thread handles flip requests (9:85 / 9:86)
  void SetVibrationValue(int on);
  bool TakeVibrationFlip();

  // Persist vibration in sst_touch_layout.ini for save queries (9:249); -1: unset
  int SavedVibration();
  void SaveVibration(bool on);

  // Queue X_INPUT_GAMEPAD_* buttons with hold and release durations
  void QueuePress(uint16_t buttons, int hold_ms = 80, int gap_ms = 70);
  bool PressesPending();

  // Set rendered frame aspect for letterboxed touch mapping
  void SetFrameAspect(float aspect);
  float FrameAspect(); // Width / height

  // Draw items: normalized frame centres; sizes and stick offsets in frame heights
  struct DrawItem
  {
    float x = 0, y = 0, radius = 0;
    uint32_t shape = 0; // Shape ID (touch.ps.hlsl)
    bool pressed = false;
    float knob_x = 0, knob_y = 0;
    float width = 0;        // Box half-width in frame heights (radius: half-height)
    uint16_t glyph[4] = {}; // Shape 24: glyph bounds in font pixels (x0, y0, x1, y1)
    uint32_t fallback = 0;  // Block font fallback for shape 24
    bool no_label = false;  // Hide shader shot labels when using text items
    bool panel = false;     // Solid colours on the touch help panel
    uint8_t fade = 0;       // Glyph fade (0: opaque, 255: invisible)
    bool disabled = false;  // Greyed out (SUPERSTAR meter not full)
    uint8_t style = 0;      // Glyph style: 0 overlay, 1 title gradient, 2 title shadow
  };

  // Game font atlas fetch constant and glyph metrics (menu/touch_menus.cpp, Global_EN); valid once loaded
  struct OverlayFont
  {
    bool valid = false;
    uint32_t fetch[6] = {};
    uint32_t cell = 0, ascent = 0;

    struct Glyph
    {
      uint16_t x = 0, y = 0, w = 0, h = 0;
      int16_t xoff = 0;
      uint16_t advance = 0;
      int16_t ascent = 0;
      bool has = false;
    } glyphs[96]; // ' ' .. '~'
  };

  void SetOverlayFont(const OverlayFont &font);

  // Font atlas fetch constant; false uses block font
  bool OverlayFontFetch(uint32_t fetch[6]);

  // Virtua Squad pointer from a touch off the buttons (frame 0..1)
  bool PointAim(float &fx, float &fy);

  // Draw items for this frame (0: hidden)
  size_t GetDrawItems(DrawItem *out, size_t max);
}
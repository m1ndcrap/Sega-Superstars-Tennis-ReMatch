// Shared touch controls, layout, finger and menu widget state

#pragma once

#include "input/touch_controls.h"
#include "menu/port_text.h"
#include "input/haptics.h"
#include "input/input_internal.h"
#include "input/controls.h"
#include "platform/paths.h"
#include "menu/video_settings.h"

#include "platform/cvars.h"
#include <rex/hid/pad.h>
#include <rex/logging/log_category.h>

#include <SDL3/SDL_events.h>
#include <SDL3/SDL_init.h>
#include <SDL3/SDL_stdinc.h>
#include <SDL3/SDL_touch.h>
#include <SDL3/SDL_video.h>

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstring>
#include <deque>
#include <fstream>
#include <mutex>
#include <sstream>
#include <unordered_map>
#include <vector>

SST_CVAR_DECLARE(bool, touch_diagnostics);
SST_CVAR_DECLARE(std::string, touch_controls);
SST_CVAR_DECLARE(bool, touch_point_aim);
SST_CVAR_DECLARE(bool, touch_menus);

namespace sst::input::touch::detail
{
  enum Shape : uint32_t
  {
    kCross = 0,
    kCircle = 1,
    kSquare = 2,
    kTriangle = 3,
    kL1 = 4,
    kL2 = 5,
    kR1 = 6,
    kR2 = 7,
    kOptions = 8,
    kCreate = 9,
    kUp = 10,
    kDown = 11,
    kLeft = 12,
    kRight = 13,
    kStick = 14,
    kStar = 15,
    kPartner = 16,
    kCamera = 17,
    kBack = 18,         // Menu Back (blue bar hidden in touch mode)
    kBackArrow = 25,    // Back: blue gradient arrow without a disc
    kConfirm = 19,      // Settings Confirm (A), or keep layout edits
    kDiscard = 20,      // Discard layout edits (X)
    kBackdrop = 21,     // Full-screen editor dimming
    kPanel = 22,        // White panel (DrawItem::width)
    kTextButton = 23,   // Blue rectangular button
    kRowBar = 27,       // Settings row bar
    kPageBackdrop = 28, // Page background (style 0: Settings, 1: pause)
    kPhoneArt = 29,     // Phone screen (knob_x: margin in frame heights)
    kLeader = 30,       // Label leader line (style 0: descending, 1: ascending diagonal)
    kFontGlyph = 24,    // Game font glyph (DrawItem::glyph: texture rectangle)
    kPlaceRing = 26,    // Player position ring (pressed: selected)
    kRowArrow = 31,     // Value arrow (style 0: left, 1: right)
    kGlyph = 64         // Block font glyph base (kFontOrder)
  };

  struct Button
  {
    float x, y, radius; // x/y normalized to frame; radius in frame heights
    uint32_t shape;
    uint16_t bits;   // rex::hid::kPad* (0: trigger)
    uint8_t trigger; // 1 left, 2 right
  };

  // 16:9 layout; LayoutX preserves edge distances at other aspect ratios.
  // - Right: SQUARE (X), CROSS (A), SUPERSTAR (R2), PARTNER (L1, doubles).
  // - Left: floating stick, centred on touch.
  // - Top right: camera (Create / Back) and Options (pause).
  // No Circle, Triangle, d-pad, R1 or L2; menus use the stick.
  constexpr Button kButtons[] = {
      {0.885f, 0.800f, 0.075f, kCross, rex::hid::kPadA, 0},
      {0.770f, 0.800f, 0.075f, kSquare, rex::hid::kPadX, 0},
      {0.8275f, 0.590f, 0.078f, kStar, 0, 2},
      {0.735f, 0.455f, 0.062f, kPartner, rex::hid::kPadLeftShoulder, 0},
      {0.862f, 0.105f, 0.048f, kCamera, rex::hid::kPadBack, 0},
      {0.937f, 0.105f, 0.048f, kOptions, rex::hid::kPadStart, 0},
  };
  constexpr size_t kButtonCount = sizeof(kButtons) / sizeof(kButtons[0]);

  // Floating stick activation area and resting position
  constexpr float kStickTop = 0.50f, kStickRight = 0.45f, kStickRadius = 0.13f;
  constexpr float kStickRestX = 0.155f, kStickRestY = 0.74f;

  // Saved control centres (16:9) and scales, including the stick (sst_touch_layout.ini)
  struct Spot
  {
    float x, y, scale;
  };

  constexpr size_t kStickSpot = kButtonCount, kSpots = kButtonCount + 1;
  constexpr float kMinScale = 0.6f, kMaxScale = 1.8f;

  // Pause layout uses two columns; third-column items move below the second
  struct HelpLayout
  {
    float panel_x, panel_y, panel_hw, panel_hh; // Layout centre, half sizes in frame heights
    float column_x[3], row_y[4];
    float icon, text;                                                  // Icon radius and text height (frame heights)
    float button_y, button_x[3], button_hw[3], button_hh, button_text; // BACK (button 2) shown when half width is nonzero
  };
  constexpr const char *kHelpButtons[3] = {"MODIFY TOUCH LAYOUT", "RESET TOUCH LAYOUT", "BACK"};

  // Joystick mode button: Settings column 3 / row 3; pause column 1 / row 4
  struct Rect
  {
    float x, y, hw, hh, text; // Layout x, frame y; half sizes and text height in frame heights
  };
  constexpr float kEditKeepX = 0.56f, kEditDiscardX = 0.44f, kEditButtonsY = 0.12f, kEditButtonRadius = 0.055f;

  struct EditFinger
  {
    int spot = -1;                  // Dragged control (-1: none or second pinch finger)
    float grab_dx = 0, grab_dy = 0; // Touch offset from control centre (frame coordinates)
  };

  enum class Role : uint8_t
  {
    kNone,
    kStick,
    kButton,
    kTap,       // Menu tap on finger release
    kScrollBar, // Scrollbar drag
    kSlider,    // Slider drag (SetSliderHandler)
    kPoint      // Virtua Squad pointer aim (game/virtua_squad_aim.cpp)
  };

  // Menu scrollbar refreshed each frame; track at x, y0..y1; top and size are list fractions
  struct ScrollBar
  {
    float x = 0, y0 = 0, y1 = 0, top = 0, size = 1;
    int64_t ms = 0;
    bool draw = true; // False: use game's scrollbar but allow dragging
    float half_width = 0.011f;
  };

  struct Finger
  {
    Role role = Role::kNone;
    float x = 0, y = 0;           // Current frame coordinates
    float base_x = 0, base_y = 0; // Initial stick / tap position
    int64_t down_ms = 0;          // Touch start time
    float swipe_y = 0;            // Last vertical swipe step
    float swipe_x = 0;            // Last horizontal swipe step (frame heights)
    bool swiped = false;          // Suppress tap after scrolling
    int pan = -1;                 // Pan finger slot (0 / 1, SetPanHandler)
    SDL_TouchID touch = 0;        // SDL touch device for stale-finger checks
  };

  // Queued tap presses, held and released with kGapMs between presses
  struct Press
  {
    uint16_t buttons = 0;
    int hold_ms = 0;
    int gap_ms = 70;
  };

  constexpr int kGapMs = 70;

  // Back replaces the blue bar in touch mode; hidden on the main menu
  constexpr float kBackRadius = 0.075f;

  // Phone Settings Confirm: above first row, right edge; replaces Back (frame heights / frame y)
  constexpr float kConfirmBtnHw = 0.15f, kConfirmBtnHh = 0.034f, kConfirmBtnY = 0.247f, kConfirmBtnRight = 0.985f, kConfirmBtnText = 0.032f;

  // Match setup player position rings, refreshed by touch_menus
  struct PlaceRings
  {
    float x[4] = {}, y[4] = {}; // 16:9 layout x, frame y
    int count = 0, current = -1;
    int64_t ms = 0;
  };

  // Match setup arrows for rows without the cursor
  struct PosArrows
  {
    float y[8] = {};
    int count = 0, cursor = -1;
    float left = 0, right = 0, half_w = 0, half_h = 0; // 16:9 layout x; half sizes in frame heights
    int64_t ms = 0;
  };

  // Post-match / ball game buttons
  struct ResultButtons
  {
    float x[2] = {}, y = 0, half_w = 0, half_h = 0, text = 0;
    char label[2][32] = {};
    int pressed = -1;
    int64_t ms = 0;
    int64_t fade_at = 0; // Fade start time (0: inactive)
  };
  constexpr int64_t kResultFadeMs = 300; // Match the game's menu fade

  using SliderFn = bool (*)(float x, float y, bool down);
  constexpr float kConfirmGap = 0.13f; // Confirm distance from Back (16:9 layout)
  // Back below FPS counter (frame fractions); Confirm offset in frame heights
  constexpr float kBackFx = 0.058f, kBackTopFy = 0.155f, kBackBottomFy = 0.875f, kConfirmOffset = 0.19f;
  constexpr size_t kOptionsButton = 5; // Options index in kButtons

  // common.cpp
  int64_t NowMsEarly();
  int64_t NowMs();
  extern std::atomic<int> g_screen;
  extern std::atomic<TapHandler> g_tap_handler;
  extern std::atomic<SwipeHandler> g_swipe_handler;
  extern std::atomic<int64_t> g_tap_screen_ms;
  extern std::mutex g_mutex;
  extern std::unordered_map<SDL_FingerID, Finger> g_fingers;
  extern std::atomic<float> g_frame_aspect;
  extern std::mutex g_font_mutex;
  extern OverlayFont g_font;
  extern std::atomic<bool> g_watching;
  extern std::atomic<bool> g_touch_preferred;
  extern std::atomic<bool> g_driver_made;
  bool OnPhone();
  std::string Mode();
  void ToFrame(SDL_WindowID window_id, float wx, float wy, float &fx, float &fy);
  float LayoutX(float x);
  float FrameX(float lx);
  extern std::atomic<bool> g_doubles;
  extern std::atomic<int> g_ball_game;
  bool Shown(const Button &b);
  bool PointMode();

  // layout.cpp
  extern std::mutex g_layout_mutex;
  extern Spot g_layout[kSpots];
  Spot SpotOf(size_t i);
  Spot DefaultSpot(size_t i);
  float SpotRadius(size_t i, const Spot &s);
  extern std::atomic<bool> g_stick_fixed;
  extern std::atomic<int> g_vibration_saved;
  void SaveLayout();
  void LoadLayout();

  // help_panel.cpp
  extern std::atomic<float> g_pause_zoom, g_pause_px, g_pause_py;
  extern std::atomic<int64_t> g_help_ms;
  extern std::atomic<bool> g_help_pause;
  extern std::atomic<int> g_help_flash;
  extern std::atomic<int64_t> g_help_flash_ms;
  bool HelpShown();
  HelpLayout CurrentHelp();
  Rect StickButton(const HelpLayout &l, bool pause);
  extern std::atomic<int> g_vibration_on;
  extern std::atomic<bool> g_vibration_flip;
  Rect VibrationButton(const HelpLayout &l);
  size_t DrawHelp(DrawItem *out, size_t max);

  // layout_editor.cpp
  extern std::atomic<bool> g_editing;
  extern int g_edit_selected;
  extern std::unordered_map<SDL_FingerID, EditFinger> g_edit_fingers;
  void EditEvent(const SDL_Event *e, float fx, float fy);
  void BeginLayoutEditLocked();

  // menu_widgets.cpp
  extern ScrollBar g_scroll_bar;
  extern std::atomic<ScrollHandler> g_scroll_handler;
  bool ScrollBarShownLocked();
  extern std::atomic<bool> g_menu_back;
  extern std::atomic<float> g_back_lx, g_back_ly;
  extern std::atomic<int64_t> g_main_menu_ms;
  extern std::atomic<bool> g_main_menu_up;
  extern std::atomic<int64_t> g_no_back_ms;
  extern std::atomic<int64_t> g_confirm_ms;
  extern PlaceRings g_place_rings;
  extern PosArrows g_pos_arrows;
  extern ResultButtons g_result_buttons;
  extern std::atomic<SliderFn> g_slider_handler;
  extern std::atomic<PanHandler> g_pan_handler;
  extern std::atomic<float> g_back_fy;
  float BackFy();
  extern std::atomic<int64_t> g_music_bar_ms;
  extern std::atomic<int> g_music_step;
  extern std::atomic<float> g_title_lx, g_title_ly, g_title_alpha;
  extern std::atomic<int64_t> g_title_ms;
  float ConfirmBtnFx();
  bool MenuConfirmShown();
  bool MenuBackShown();

  // events.cpp
  int HitButton(float fx, float fy);
  float FromFrameX(float fx);
  extern std::atomic<int64_t> g_resume_check_ms;
  bool ShouldPauseForBackground();
  void Watch();

  // pad_state.cpp
  extern std::atomic<bool> g_superstar_ready;
  extern std::atomic<bool> g_cutscene;
  extern std::atomic<int64_t> g_cutscene_ms;
  extern std::atomic<bool> g_cutscene_pause;
  bool CutsceneUp();
  extern std::deque<Press> g_presses;
  extern std::atomic<int64_t> g_pause_wanted_ms;
  extern std::atomic<int64_t> g_pause_retry_ms;
  extern int64_t g_press_start;
  void State(rex::hid::PadState &pad, bool *pressed, float *knob_x, float *knob_y, bool *stick_held, float *stick_x, float *stick_y);

  // pad_draw.cpp
  size_t DrawTextFrame(DrawItem *out, size_t max, const char *english, float fx, float y, float height, bool white, bool centre, float max_width = 0);
  size_t DrawText(DrawItem *out, size_t max, const char *text, float lx, float y, float height, bool white, bool centre, float max_width = 0);
  size_t DrawControl(DrawItem *out, size_t max, size_t i, float fx, float y, float radius, bool pressed, bool word);
  size_t PadDrawItems(DrawItem *out, size_t max);
}
// Touch controls: on-screen DualSense using SDL finger events on the main thread and frame coordinates

#include "input/touch_controls.h"
#include "input/touch/touch_controls_internal.h"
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
#include <vector>
#include <atomic>
#include <cmath>
#include <cctype>
#include <cstring>
#include <chrono>
#include <deque>
#include <fstream>
#include <sstream>
#include <mutex>
#include <unordered_map>

SST_CVAR_DECLARE(bool, touch_diagnostics);
SST_CVAR(std::string, touch_controls, "auto", "On-screen touch controls (a DualSense on 1P): auto (phones: while no controller is connected), on, off");
SST_CVAR(bool, touch_point_aim, true, "Touch, Virtua Squad ball game: the reticle sits under the finger (the Wii version's pointer aiming) and there is no stick; off: the stick aims");
SST_CVAR(bool, touch_menus, true, "Touch controls: the on-screen pad shows only in matches (and on menus that can't be tapped yet); a tap on the intro / title screen is Start, a tap on a menu item picks it");

namespace sst::input::touch
{
  using namespace detail;

  namespace detail
  {
    constexpr float kTitleTextHeight = 0.054f; // Frame heights; 25% larger than PRESS START
    constexpr float kTitleOutline = 0.0022f;   // Outline width in frame heights
  }

  bool Active()
  {
    if (!g_driver_made.load(std::memory_order_relaxed))
      return false;

    const std::string mode = Mode();
    return mode == "on" || (mode != "off" && (g_touch_preferred.load(std::memory_order_relaxed) || !PhysicalPadConnected()));
  }

  void PadUsed()
  {
    if (g_touch_preferred.exchange(false))
      REXLOG_INFO("[sst-input] controller used: touch controls hidden");
  }

  bool PadShown()
  {
    if (!Active())
      return false;

    if (!sst::cvars::touch_menus.Get())
      return true;

    // Use taps for the intro, title screen and menus (menu/touch_menus.cpp)
    if (Screen(g_screen.load()) == Screen::kBoot)
      return false;

    // Show the pad only during active gameplay
    return InMatch() && !PauseMenuUp() && !CutsceneUp();
  }

  bool MatchCutsceneUp()
  {
    return CutsceneUp();
  }

  void SetCutscene(bool up, bool pause_button)
  {
    if (up)
      g_cutscene_ms.store(NowMs(), std::memory_order_relaxed);

    g_cutscene_pause.store(pause_button, std::memory_order_relaxed);

    if (g_cutscene.exchange(up) != up)
      REXLOG_INFO("[sst-input] touch: {}", up ? "cutscene (pad hidden, a tap skips)" : "gameplay (pad shown)");
  }

  void SetScreen(Screen screen)
  {
    if (g_screen.exchange(int(screen)) != int(screen))
      REXLOG_INFO("[sst-input] touch: {}", screen == Screen::kBoot ? "intro / title screen (a tap is Start)" : "menus");
  }

  void BeginLayoutEdit()
  {
    std::lock_guard lock(g_mutex);
    BeginLayoutEditLocked();
  }

  void SetOverlayFont(const OverlayFont &font)
  {
    std::lock_guard lock(g_font_mutex);
    g_font = font;
  }

  bool OverlayFontFetch(uint32_t fetch[6])
  {
    std::lock_guard lock(g_font_mutex);

    if (!g_font.valid)
      return false;

    std::copy(std::begin(g_font.fetch), std::end(g_font.fetch), fetch);
    return true;
  }

  void TouchHelpFrame(bool pause, int hold_ms)
  {
    g_help_pause.store(pause, std::memory_order_relaxed);
    const int64_t until = NowMs() + hold_ms;

    if (until > g_help_ms.load(std::memory_order_relaxed))
      g_help_ms.store(until, std::memory_order_relaxed);
  }

  bool OnMenus()
  {
    return Screen(g_screen.load()) == Screen::kMenu && !InMatch();
  }

  void TitleTextFrame(float lx, float ly, float alpha)
  {
    g_title_lx.store(lx, std::memory_order_relaxed);
    g_title_ly.store(ly, std::memory_order_relaxed);
    g_title_alpha.store(alpha, std::memory_order_relaxed);
    g_title_ms.store(NowMs(), std::memory_order_relaxed);
  }

  void SetPauseZoom(float zoom, float px, float py)
  {
    g_pause_px.store(px, std::memory_order_relaxed);
    g_pause_py.store(py, std::memory_order_relaxed);
    g_pause_zoom.store(zoom, std::memory_order_relaxed);
  }

  void TouchHelpEnd()
  {
    g_help_ms.store(0, std::memory_order_relaxed);
  }

  bool TouchHelpUp(bool *pause)
  {
    if (pause)
      *pause = g_help_pause.load(std::memory_order_relaxed);

    return HelpShown();
  }

  bool LayoutEditing()
  {
    return g_editing.load();
  }

  void SetVibrationValue(int on)
  {
    // Keep the displayed vibration value until the game thread applies the pending toggle
    if (!g_vibration_flip.load())
      g_vibration_on.store(on);
  }

  int SavedVibration()
  {
    return g_driver_made ? g_vibration_saved.load() : -1;
  }

  void SaveVibration(bool on)
  {
    if (!g_driver_made || g_vibration_saved.exchange(on ? 1 : 0) == (on ? 1 : 0))
      return;

    REXLOG_INFO("[sst-input] VIBRATION {} kept (sst_touch_layout.ini)", on ? "ON" : "OFF");
    SaveLayout();
  }

  bool TakeVibrationFlip()
  {
    return g_vibration_flip.exchange(false);
  }

  void ResetLayout()
  {
    {
      std::lock_guard lock(g_layout_mutex);

      for (size_t i = 0; i < kSpots; ++i)
        g_layout[i] = DefaultSpot(i);
    }

    SaveLayout();
    REXLOG_INFO("[sst-input] touch layout reset to the default");
  }

  void SetTapHandler(TapHandler handler)
  {
    g_tap_handler.store(handler);
  }

  void SetSwipeHandler(SwipeHandler handler)
  {
    g_swipe_handler.store(handler);
  }

  void SetScrollHandler(ScrollHandler handler)
  {
    g_scroll_handler.store(handler);
  }

  void MenuScrollBarFrame(float x, float y0, float y1, float top, float size, bool draw, float half_width)
  {
    std::lock_guard lock(g_mutex);
    g_scroll_bar = {x, y0, y1, std::clamp(top, 0.0f, 1.0f), std::clamp(size, 0.05f, 1.0f), NowMs(), draw, std::clamp(half_width, 0.004f, 0.05f)};
  }

  void SetSliderHandler(SliderHandler handler)
  {
    g_slider_handler.store(handler);
  }

  void PlaceRingsFrame(const float *x, const float *y, int count, int current)
  {
    std::lock_guard lock(g_mutex);
    PlaceRings &r = g_place_rings;
    r.count = std::clamp(count, 0, 4);

    for (int i = 0; i < r.count; ++i)
      r.x[i] = x[i], r.y[i] = y[i];

    r.current = current;
    r.ms = NowMs();
  }

  void ResultsButtonsFrame(float left_x, float right_x, float y, float half_w, float half_h, float text, const char *left, const char *right, int pressed)
  {
    std::lock_guard lock(g_mutex);
    ResultButtons &b = g_result_buttons;
    b.x[0] = left_x;
    b.x[1] = right_x;
    b.y = y;
    b.half_w = half_w;
    b.half_h = half_h;
    b.text = text;
    std::snprintf(b.label[0], sizeof(b.label[0]), "%s", left ? left : "");
    std::snprintf(b.label[1], sizeof(b.label[1]), "%s", right ? right : "");
    b.pressed = pressed;
    b.ms = NowMs();
  }

  void ResultsButtonsHold(int pressed, int64_t ms)
  {
    std::lock_guard lock(g_mutex);
    ResultButtons &b = g_result_buttons;
    b.pressed = pressed;
    b.ms = std::max(b.ms, NowMs() + ms - 300); // Visible for 300 ms after b.ms
  }

  void ResultsButtonsDrop()
  {
    std::lock_guard lock(g_mutex);
    g_result_buttons.ms = 0;
  }

  void ResultsButtonsFadeOut(int pressed, int64_t delay_ms)
  {
    std::lock_guard lock(g_mutex);
    ResultButtons &b = g_result_buttons;
    const int64_t now = NowMs();
    b.pressed = pressed;

    if (!b.fade_at)
      b.fade_at = now + delay_ms;

    b.ms = std::max(b.ms, b.fade_at + kResultFadeMs - 300 + 50);
  }

  void ResultsButtonsUnfade()
  {
    std::lock_guard lock(g_mutex);
    g_result_buttons.fade_at = 0;
  }

  void PosArrowsFrame(const float *ys, int count, int cursor, float left_x, float right_x, float half_w, float half_h)
  {
    std::lock_guard lock(g_mutex);
    PosArrows &a = g_pos_arrows;
    a.count = std::clamp(count, 0, 8);

    for (int i = 0; i < a.count; ++i)
      a.y[i] = ys[i];

    a.cursor = cursor;
    a.left = left_x;
    a.right = right_x;
    a.half_w = half_w;
    a.half_h = half_h;
    a.ms = NowMs();
  }

  void SetMenuBack(bool shown)
  {
    if (g_menu_back.exchange(shown) != shown)
      REXLOG_INFO("[sst-input] touch: menu Back button {}", shown ? "shown" : "hidden");
  }

  void SetMenuBackY(float fy)
  {
    if (g_back_fy.exchange(fy) != fy)
      REXLOG_INFO("[sst-input] touch: menu Back button at y {:.3f}", fy < 0 ? kBackTopFy : fy);
  }

  void MusicBarFrame()
  {
    if (g_music_bar_ms.exchange(NowMs(), std::memory_order_relaxed) == 0)
      REXLOG_INFO("[sst-input] touch: the court intro's music bar takes taps");
  }

  int TakeMusicStep()
  {
    return g_music_step.exchange(0, std::memory_order_relaxed);
  }

  void SetMenuBackSpot(float x, float y)
  {
    g_back_lx.store(x, std::memory_order_relaxed);
    g_back_ly.store(y, std::memory_order_relaxed);
  }

  void MenuConfirmFrame()
  {
    g_confirm_ms.store(NowMs(), std::memory_order_relaxed);
  }

  void MainMenuFrame()
  {
    g_main_menu_ms.store(NowMs(), std::memory_order_relaxed);
  }

  void SetMainMenuUp(bool up)
  {
    g_main_menu_up.store(up, std::memory_order_relaxed);
  }

  void NoBackFrame()
  {
    g_no_back_ms.store(NowMs(), std::memory_order_relaxed);
  }

  void SetBallGame(int stadium)
  {
    if (g_ball_game.exchange(stadium) != stadium)
      REXLOG_INFO("[sst-input] touch: {}", stadium < 0 ? std::string("not a ball game") : std::format("ball game, stadium {} (no SUPERSTAR / PARTNER{})", stadium, stadium == 6 ? ", no shot buttons" : stadium == 5 ? ", TOPSPIN only"
                                                                                                                                                                                                                     : ""));
  }

  void SetDoubles(bool doubles)
  {
    if (g_doubles.exchange(doubles) != doubles)
      REXLOG_INFO("[sst-input] touch: {} (PARTNER {}, camera button {})", doubles ? "doubles" : "singles", doubles ? "shown" : "hidden", doubles ? "hidden" : "shown");
  }

  void TapScreenFrame()
  {
    g_tap_screen_ms.store(NowMs());
  }

  void QueuePress(uint16_t buttons, int hold_ms, int gap_ms)
  {
    std::lock_guard lock(g_mutex);

    if (g_presses.empty())
      g_press_start = 0;

    g_presses.push_back({buttons, hold_ms, gap_ms});
  }

  bool PressesPending()
  {
    std::lock_guard lock(g_mutex);
    return !g_presses.empty();
  }

  bool Supported()
  {
    const std::string mode = Mode();
    return mode == "on" || (mode == "auto" && OnPhone());
  }

  bool Start()
  {
    if (!Supported())
      return false;

    g_driver_made = true;
    LoadLayout();
    Watch();
    return true;
  }

  bool ReadPad(rex::hid::PadState &out)
  {
    Watch();

    if (!g_driver_made || !Active())
      return false;

    bool pressed[kButtonCount] = {};
    out = {};
    State(out, pressed, nullptr, nullptr, nullptr, nullptr, nullptr);
    return true;
  }

  void Vibrate(uint16_t left, uint16_t right)
  {
    // Use phone haptics only when no controller is connected
    if (!PhysicalPadConnected())
      haptics::Set(float(left) / 65535.0f, float(right) / 65535.0f);
    else
      haptics::Set(0, 0);
  }

  void SetSuperstarReady(bool ready)
  {
    if (g_superstar_ready.exchange(ready) != ready)
      REXLOG_INFO("[sst-input] touch: SUPERSTAR {}", ready ? "ready (meter full)" : "greyed out (meter not full)");
  }

  void SetPanHandler(PanHandler handler)
  {
    g_pan_handler.store(handler);
  }

  float FrameAspect()
  {
    return g_frame_aspect.load(std::memory_order_relaxed);
  }

  void SetFrameAspect(float aspect)
  {
    if (aspect > 0.1f && aspect < 10.0f)
      g_frame_aspect.store(aspect, std::memory_order_relaxed);
  }

  bool PointAim(float &fx, float &fy)
  {
    if (!PointMode() || !PadShown())
      return false;

    std::lock_guard lock(g_mutex);
    const Finger *newest = nullptr;

    for (const auto &[id, f] : g_fingers)
      if (f.role == Role::kPoint && (!newest || f.down_ms >= newest->down_ms))
        newest = &f;

    if (!newest)
      return false;

    fx = newest->x;
    fy = newest->y;
    return true;
  }

  size_t GetDrawItems(DrawItem *out, size_t max)
  {
    // Replace PRESS START with TOUCH SCREEN at the original position and opacity (menu_texts.cpp)
    size_t title_items = 0;

    if (NowMs() - g_title_ms.load(std::memory_order_relaxed) < 200 && Screen(g_screen.load()) == Screen::kBoot && Active())
    {
      const float alpha = std::clamp(g_title_alpha.load(std::memory_order_relaxed), 0.0f, 1.0f);

      if (alpha > 0.01f && max > 200)
      {
        // Draw the navy outline (8 offsets), drop shadow and blue text with white edges
        const float lx = g_title_lx.load(std::memory_order_relaxed), ly = g_title_ly.load(std::memory_order_relaxed);
        const float o = kTitleOutline, ox = o * (9.0f / 16.0f); // Convert outline width to 16:9 layout coordinates

        for (auto [dx, dy] : {std::pair{-1.0f, 0.0f}, {1.0f, 0.0f}, {0.0f, -1.0f}, {0.0f, 1.0f}, {-0.7f, -0.7f}, {0.7f, -0.7f}, {-0.7f, 0.7f}, {0.7f, 0.7f}, {1.6f, 1.6f}})
        {
          const size_t n = DrawText(out + title_items, 16, "TOUCH SCREEN", lx + dx * ox, ly + dy * o, kTitleTextHeight, true, true);

          for (size_t i = title_items; i < title_items + n; ++i)
            out[i].style = 2;

          title_items += n;
        }

        const size_t letters = DrawText(out + title_items, 16, "TOUCH SCREEN", lx, ly, kTitleTextHeight, true, true);

        for (size_t i = title_items; i < title_items + letters; ++i)
          out[i].style = 1;

        title_items += letters;

        for (size_t i = 0; i < title_items; ++i)
          out[i].fade = uint8_t(std::lround((1.0f - alpha) * 255.0f));
      }
    }

    return title_items + PadDrawItems(out + title_items, max - title_items);
  }
}
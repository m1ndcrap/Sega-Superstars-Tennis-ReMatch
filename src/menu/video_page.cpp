// Port settings pages: VIDEO, KEY BINDINGS and pause VIDEO. Scripts (tools/gen_graphics_script.py, pause_patch.cpp) use natives for text and events.

#include "input/controls.h"
#include "input/touch_controls.h"
#include "menu/extras_settings.h"
#include "menu/language.h"
#include "menu/menu_internal.h"
#include "menu/pause_patch.h"
#include "menu/restart.h"
#include "menu/settings_row.h"
#include "menu/video_settings.h"

#include <rex/logging/log_category.h>
#include <rex/ppc/recompiled_code.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <initializer_list>
#include <string>
#include <utility>

#include <format>

// GENERAL settings natives (group 9; r3 result {value, type}, r5 values).
extern "C" void sub_822809B0(PPCContext &__restrict, uint8_t *); // 9:209 get difficulty (0-2)
extern "C" void sub_822809F8(PPCContext &__restrict, uint8_t *); // 9:210 set difficulty
extern "C" void sub_8227EC08(PPCContext &__restrict, uint8_t *); // 9:117 superstar mode on
extern "C" void sub_8227EC58(PPCContext &__restrict, uint8_t *); // 9:118 superstar mode full
extern "C" void sub_8227EA88(PPCContext &__restrict, uint8_t *); // 9:115 set superstar mode (0 off, 1 quick, 2 full)
extern "C" void sub_8227DAF8(PPCContext &__restrict, uint8_t *); // 9:81 get fix camera (0 on, 1 off)
extern "C" void sub_8227DB28(PPCContext &__restrict, uint8_t *); // 9:82 set fix camera
extern "C" void sub_8227D8D0(PPCContext &__restrict, uint8_t *); // 9:74 get speed units (0 KPH, 1 MPH)
extern "C" void sub_8227D880(PPCContext &__restrict, uint8_t *); // 9:72 set speed units

namespace sst::menu::page
{
  namespace
  {
    using namespace video;

    constexpr uint32_t kTextVideoGame = 0x5458AA85; // Game text ID for "VIDEO"

    // Settings item indices (cursor + 1)
    constexpr int kControlsItem = 3, kVideoItem = 5;

    constexpr int kVisible = 4;                  // GENERAL layout: four rows
    constexpr int kPauseVisible = pause::kLines; // Pause rows: seven (five on phones)

    // Phones: CONFIRM replaces pause VIDEO's Back / Confirm buttons; A saves and exits.
    constexpr bool kPauseConfirm = kPhone;
    static_assert(pause::kScrollCount == kPauseRowCount + (kPauseConfirm ? 1 : 0) && pause::kScrollVisible == kPauseVisible, "the pause page's scroll bar is built for its list");

    // Page events (kEvent) and pause event hashes (kPauseEvent)
    enum Event : int
    {
      kLeft = 0,
      kRight,
      kUp,
      kDown,
      kSelect,
      kBack
    };

    constexpr std::pair<uint32_t, int> kPauseEvents[] = {{0xF5BF6BF3, kLeft}, {0x5856F909, kRight}, {0xB0A4EB7F, kUp}, {0xA3AD84E1, kDown}, {0x2FAB294A, kSelect}, {0xA979AAA1, kBack}};

    // Visible value text objects for UpdateDims (GENERAL and pause layouts)
    controls::Dim g_dim_main[kVisible] = {{0x84383A9D}, {0x2A0D35CF}, {0x50DB65BA}, {0x9BCCFC3F}};
    std::array<controls::Dim, pause::kRows> g_dim_pause = []
    {
      std::array<controls::Dim, pause::kRows> dims{};

      for (int line = 0; line < pause::kRows; ++line)
        dims[line].hash = pause::kSpareValue + uint32_t(pause::kVisualOrder[line]);

      return dims;
    }();

    // Page event sounds
    enum Sound : int
    {
      kNoSound = 0,
      kMoveSound = 1,
      kSelectSound = 2,
      kBackSound = 3
    };

    // List state and last event result (kResult)
    struct List
    {
      int visible = kVisible; // rows on screen
      bool pause = false;     // Pause page excludes restart-only settings
      bool keys = false;      // CONTROLS > KEY BINDINGS
      bool general = false;   // GENERAL: game settings and LANGUAGE
      bool touch = false;     // Phone TOUCH CONTROLS (Settings > CONTROLLER or pause CONTROLS)
      bool extras = false;    // EXTRAS (replaces SAVE / LOAD on phones)
      int cursor = 0, top = 0;

      // The last event's result
      int old_visible = 0, new_visible = 0; // Previous / current visible cursor row
      bool redraw = false, leave = false;
      int sound = kNoSound;
      bool dialog = false; // show the restart dialog

      int Count() const;

      // List position -> settings Row
      // -1: phone pause CONFIRM row
      int Row(int i) const
      {
        return keys || general || touch || extras ? i : pause ? (kPauseConfirm && i >= kPauseRowCount ? -1 : kPauseRows[std::clamp(i, 0, kPauseRowCount - 1)])
                                                              : kMainRows[std::clamp(i, 0, kMainRowCount - 1)];
      }

      void NothingHappened()
      {
        old_visible = new_visible = cursor - top;
        redraw = leave = dialog = false;
        sound = kNoSound;
      }
    };

    // GENERAL replaces options_general: game settings apply live, Back restores; LANGUAGE saves on Select and may require restart. Uses game text IDs except LANGUAGE.
    namespace general
    {
      enum Row : int
      {
        kDifficulty = 0,
        kSuperstar,
        kFixCamera,
        kSpeed,
        kLanguage,
        kCount
      };

      constexpr int kStates[kCount] = {3, 3, 2, 2, sst::lang::kChoices};
      constexpr uint32_t kTitle = 0x6A94D0C1;                                                    // "GENERAL"
      constexpr uint32_t kLabels[kSpeed + 1] = {0x17E129F2, 0x6DD403F0, 0x8302CC03, 0x0880BE5D}; // DIFFICULTY, SUPERSTAR MODE, FIX CAMERA, SPEED

      constexpr uint32_t kValues[kSpeed + 1][3] = {
          {0x7F0D720B, 0x2C5C0EEF, 0x62F200D4}, // EASY, NORMAL, HARD
          {0x1D2E9662, 0x6DD0FF6D, 0xF1674504}, // OFF, QUICK, FULL
          {0x30A031AF, 0xD667AC41, 0},          // FIX CAMERA: 0 ON, 1 OFF
          {0xE253D66D, 0xF491294E, 0},          // 0 KPH, 1 MPH
      };

      constexpr int kSettingsItem = 1; // GENERAL item (cursor + 1)
      constexpr int kRows = 5;         // Five rows if GeneralRowOk()

      struct State
      {
        int v[kCount] = {};
        int snapshot[kCount] = {};
      };

      State g_state;
      bool g_next = false;         // Open GENERAL next
      PPCContext *g_ctx = nullptr; // Current native call context
      uint8_t *g_base = nullptr;
      uint32_t g_scratch = 0;

      // Call a game native with integer arguments; return its value (0 on failure).
      int GameNative(void (*native)(PPCContext &__restrict, uint8_t *), std::initializer_list<int> args)
      {
        if (!g_ctx || !g_base)
          return 0;

        if (!g_scratch)
          g_scratch = GuestAlloc(64);

        if (!g_scratch)
          return 0;

        std::memset(GuestPtr(g_base, g_scratch), 0, 48);
        uint32_t n = 0;

        for (int a : args)
        {
          Store32(g_base, g_scratch + 8 + 4 * n, uint32_t(a));
          *GuestPtr(g_base, g_scratch + 40 + n) = uint8_t(kInt);
          ++n;
        }

        PPCContext c = *g_ctx;
        c.r3.u64 = g_scratch;
        c.r5.u64 = g_scratch + 8;
        c.r6.u64 = g_scratch + 40;
        c.r7.u64 = n;
        native(c, g_base);
        return int32_t(Load32(g_base, g_scratch));
      }

      void Read(State &s)
      {
        s.v[kDifficulty] = std::clamp(GameNative(sub_822809B0, {}), 0, 2);
        s.v[kSuperstar] = GameNative(sub_8227EC08, {}) ? (GameNative(sub_8227EC58, {}) ? 2 : 1) : 0;
        s.v[kFixCamera] = GameNative(sub_8227DAF8, {}) ? 1 : 0;
        s.v[kSpeed] = GameNative(sub_8227D8D0, {}) ? 1 : 0;
        s.v[kLanguage] = sst::lang::Choice();
      }

      // Apply game settings; LANGUAGE saves on Select.
      void Write(int row, int value)
      {
        switch (row)
        {
        case kDifficulty:
          GameNative(sub_822809F8, {value});
          break;

        case kSuperstar:
          GameNative(sub_8227EA88, {value});
          break;

        case kFixCamera:
          GameNative(sub_8227DB28, {value});
          break;

        case kSpeed:
          GameNative(sub_8227D880, {value});
          break;

        default:
          break;
        }
      }

      std::string Describe(const State &s)
      {
        return std::format("difficulty {}, superstar mode {}, fix camera {}, speed {}, language {}", s.v[kDifficulty], s.v[kSuperstar], s.v[kFixCamera] ? "off" : "on", s.v[kSpeed] ? "MPH" : "KPH", sst::lang::ChoiceLabel(s.v[kLanguage]));
      }

      uint32_t Label(uint8_t *base, int row)
      {
        return row < kLanguage ? kLabels[row] : TextId(base, "LANGUAGE");
      }

      uint32_t Value(uint8_t *base, int row)
      {
        const int v = g_state.v[row];
        return row < kLanguage ? kValues[row][std::clamp(v, 0, kStates[row] - 1)] : TextId(base, sst::lang::ChoiceLabel(v));
      }
    }

    // EXTRAS: live ring monitor toggles (reactive on, Wii/PS2 off by default). Select saves (extras_settings.cpp), Back restores. Desktop row above SAVE / LOAD; phones replace it.
    namespace extra_list
    {
      enum Row : int
      {
        kReactive = 0,
        kPs2Monitors,
        kCount
      };

      constexpr int kSettingsItem = 6;                        // Phone SAVE / LOAD item; desktop uses settings_row::kExtrasReturn
      constexpr uint32_t kOn = 0x30A031AF, kOff = 0xD667AC41; // Game ON / OFF text IDs (FIX CAMERA)
      constexpr const char *kLabels[kCount] = {"REACTIVE RING MONITORS", "WII/PS2 RING MONITORS"};

      // Hide GENERAL's rows 3-4 label and value groups for EXTRAS.
      constexpr uint32_t kHidden[] = {0xDBC25D8D, 0x171A6630, 0xA696DBE4, 0x74D374C2};

      bool g_next = false;
      bool g_hidden = false; // Hidden rows restored on exit or next page
      int v[kCount] = {}, snapshot[kCount] = {};

      void Read()
      {
        v[kReactive] = sst::menu::extras::Reactive() ? 1 : 0;
        v[kPs2Monitors] = sst::menu::extras::Ps2Monitors() ? 1 : 0;
      }

      void Write()
      {
        sst::menu::extras::SetReactive(v[kReactive] != 0);
        sst::menu::extras::SetPs2Monitors(v[kPs2Monitors] != 0);
      }

      std::string Describe() { return std::format("reactive ring monitors {}, wii/ps2 ring monitors {}", v[kReactive] ? "on" : "off", v[kPs2Monitors] ? "on" : "off"); }

      uint32_t Label(uint8_t *base, int row) { return row >= 0 && row < kCount ? TextId(base, kLabels[row]) : TextId(base, " "); }

      uint32_t Value(uint8_t *base, int row) { return row >= 0 && row < kCount ? (v[row] ? kOn : kOff) : TextId(base, " "); }
    }

    // Scroll marker state (-1: unset)
    struct Markers
    {
      int up = -1, down = -1;   // Settings scroll arrows
      int shown = -1, pos = -1; // Pause scrollbar visibility and thumb position
    };

    // TOUCH CONTROLS descriptions and layout actions
    struct TouchRow
    {
      const char *label, *value;
    };

    constexpr TouchRow kTouchRows[] = {
        {"GREEN BUTTON", "TOPSPIN SHOT"},
        {"RED BUTTON", "SLICE SHOT"},
        {"STAR BUTTON", "SUPERSTAR"},
        {"FIGURE BUTTON", "MOVE PARTNER"},
        {"CAMERA BUTTON", "CHANGE VIEW"},
        {"PAUSE BUTTON", "PAUSE GAME"},
        {"LEFT THUMB", "MOVE PLAYER"},
        {"MODIFY TOUCH LAYOUT", ""},
        {"RESET TOUCH LAYOUT", ""},
    };
    constexpr int kTouchRowCount = int(std::size(kTouchRows)), kTouchModify = 7, kTouchReset = 8;
    bool g_touch_next = false; // Open TOUCH CONTROLS next (under MenuMutex)

    int List::Count() const
    {
      return touch ? kTouchRowCount : keys  ? sst::input::KeyBindingCount()
                                  : general ? general::kCount
                                  : extras  ? extra_list::kCount
                                  : pause   ? kPauseRowCount + (kPauseConfirm ? 1 : 0)
                                            : kMainRowCount;
    }

    // Under MenuMutex
    List g_list;
    Markers g_markers;
    Settings g_snapshot; // Opening settings snapshot (restored on Back)
    std::vector<Anim> g_anims;
    bool g_keys_next = false;   // Open KEY BINDINGS next
    uint32_t g_keys_y_seen = 0; // Last handled YPresses() count
    std::atomic<bool> g_scroll_bar{false};

    // Phone touch jobs from touch_menus: move cursor and apply action or scroll. Updated via kEvent / kPauseEvent.
    struct TouchJob
    {
      bool active = false;
      int line = 0, action = -1, steps = 0;
      int scroll = 0;  // Swipe rows (negative = up), one per frame, no wrap
      int top_to = -1; // Scrollbar target top row; keep cursor's visible line
    } g_touch;

    int g_scroll_now = -1; // Scroll target passed via kUp to HandleEvent

    std::atomic<int64_t> g_event_ms{0}; // Last page event timestamp
    std::atomic<bool> g_event_pause{false};

    int64_t NowMs()
    {
      return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    // 16:9 row geometry: pause groups x -0.182, spacing 0.051, value x 0.680; GENERAL spacing 0.087, value x 0.678, arrows x 0.566 / 0.784.
    struct Lines
    {
      float first, step, half, x0, x1, value_x0, value_mid;
    };

    constexpr Lines kPauseLines{0.343f, 0.0512f, 0.025f, 0.22f, 0.78f, 0.59f, 0.680f};
    constexpr Lines kPageLines{0.334f, 0.087f, 0.040f, -0.10f, 0.90f, 0.53f, 0.678f};

    // Touch scrollbar (TouchScrollTo): pause scene bar (pause_patch.cpp, x 0.746-0.757), VIDEO overlay at right edge. Updated under MenuMutex.
    std::atomic<int64_t> g_bar_ms{0};

    void ScrollBarFrame()
    {
      const List &l = g_list;

      if (l.keys || l.touch || l.leave || l.Count() <= l.visible || sst::input::touch::LayoutEditing() || !sst::input::touch::Supported())
        return;

      const Lines &g = l.pause ? kPauseLines : kPageLines;
      float x, y0 = g.first - g.half, y1 = g.first + g.step * float(l.visible - 1) + g.half;
      const float size = float(l.visible) / float(l.Count()), top = float(l.top) / float(l.Count());

      if (l.pause)
      {
        const PauseZoomInfo z = PauseZoom();
        x = z.px + (0.7515f - z.px) * z.zoom;
        y0 = z.py + (y0 - z.py) * z.zoom;
        y1 = z.py + (y1 - z.py) * z.zoom;
      }
      else
      {
        const float aspect = PhoneScreenAspect();
        const float width = aspect > 16.0f / 9.0f ? aspect / (16.0f / 9.0f) : 1.0f; // Screen width in 16:9 layout units
        x = 0.5f + 0.5f * width - 0.035f;
      }

      sst::input::touch::MenuScrollBarFrame(x, y0, y1, top, size, !l.pause);
      g_bar_ms.store(NowMs(), std::memory_order_relaxed);
    }

    // Touch event for this frame (-1: none), under MenuMutex
    int g_jump_from = -1; // Previous visible cursor row before a tap jump

    int TouchEvent()
    {
      TouchJob &t = g_touch;
      List &l = g_list;

      // Scrollbar drag uses one kUp event in HandleEvent.
      if (t.top_to >= 0)
      {
        g_scroll_now = t.top_to;
        t = {};
        return kUp;
      }

      if (!t.active)
        return -1;

      if (t.scroll)
      {
        const bool down = t.scroll > 0;
        t.scroll += down ? -1 : 1;

        if (!t.scroll)
          t = {};

        if (down ? l.cursor >= l.Count() - 1 : l.cursor <= 0)
          return t = {}, -1; // No swipe wrapping

        return down ? kDown : kUp;
      }

      if (++t.steps > 24)
      {
        t = {};
        return -1;
      }

      const int cur = l.cursor - l.top;

      // Jump directly for value / CONFIRM taps; otherwise jump beside target and move once to update the highlight.
      if (t.line != cur && t.line >= 0 && t.line < l.visible && l.top + t.line < l.Count())
      {
        g_jump_from = cur;

        if (t.action >= 0)
        {
          l.cursor = l.top + t.line;
          const int action = t.action;
          t = {};
          return action;
        }

        const bool from_above = t.line > 0;
        l.cursor = l.top + t.line + (from_above ? -1 : 1);

        if (l.cursor >= l.Count())
        {
          l.cursor = l.top + t.line;
          g_jump_from = -1;
          return -1;
        }

        return from_above ? kDown : kUp;
      }

      if (t.line != cur)
        return t.line > cur ? kDown : kUp;

      const int action = t.action;
      t = {};
      return action;
    }

    // Markers
    void UpdateMarkers()
    {
      const List &l = g_list;
      Markers &m = g_markers;

      // TOUCH CONTROLS overlay needs no scrolling.
      if (l.touch)
      {
        if (l.pause && m.shown == 1)
        {
          g_anims.push_back({pause::kScrollGroup, kAnimHide});
          g_anims.push_back({pause::kScrollGroup, pause::kScrollHide});
          m.shown = 0;
          g_scroll_bar = false;
        }
        else if (!l.pause && (m.up != 0 || m.down != 0))
        {
          g_anims.push_back({kCaretUp, kCaretHide});
          g_anims.push_back({kCaretDown, kCaretHide});
          m.up = m.down = 0;
        }

        return;
      }

      if (l.pause)
      {
        // Map other lists onto the VIDEO scrollbar's steps.
        constexpr int kSteps = pause::kScrollCount - pause::kScrollVisible;
        const int span = std::max(1, l.Count() - l.visible);
        const int pos = std::clamp(l.Count() == pause::kScrollCount ? l.top : (l.top * kSteps + span / 2) / span, 0, kSteps);

        if (m.shown != 1)
        {
          g_anims.push_back({pause::kScrollGroup, kAnimShow});
          g_anims.push_back({pause::kScrollGroup, pause::kScrollShow});
          m.shown = 1;
          g_scroll_bar = true;
        }

        if (pos != m.pos)
        {
          g_anims.push_back({pause::kScrollThumb, pause::kScrollPos + uint32_t(pos)});
          m.pos = pos;
        }

        return;
      }

      const int up = l.top > 0, down = l.top + l.visible < l.Count();

      if (up != m.up)
      {
        g_anims.push_back({kCaretUp, up ? kCaretShow : kCaretHide});
        m.up = up;
      }

      if (down != m.down)
      {
        g_anims.push_back({kCaretDown, down ? kCaretShow : kCaretHide});
        m.down = down;
      }
    }

    void HideMarkers()
    {
      if (g_list.pause)
      {
        g_anims.push_back({pause::kScrollGroup, kAnimHide});
        g_anims.push_back({pause::kScrollGroup, pause::kScrollHide});
        g_scroll_bar = false;
      }
      else
      {
        g_anims.push_back({kCaretUp, kCaretHide});
        g_anims.push_back({kCaretDown, kCaretHide});
      }

      g_markers = {};
    }

    // Restart confirmed: launch new process, then quit (force exit if stalled).
    void Restart()
    {
      // iOS closes instead; settings apply on reopening.
      if (RestartCloses())
      {
        REXLOG_INFO("[sst-menu] closing to apply the new settings (reopen the app)");
        RequestQuit();
        ExitSoon(3000);
        return;
      }

      REXLOG_INFO("[sst-menu] restarting to apply the new settings");

      if (!RestartGame())
      {
        REXLOG_ERROR("[sst-menu] restart failed: the change applies at the next start");
        return;
      }

      RequestQuit();
      ExitSoon(3000);
    }

    // KEY BINDINGS: Select captures a key or toggles a row; Back exits. Ignore input during capture.
    void KeyBindingsEvent(int event)
    {
      List &l = g_list;

      if ((event == kSelect || event == kLeft || event == kRight) && sst::input::KeyBindingToggle(l.cursor))
      {
        l.redraw = true;
        l.sound = kMoveSound;
      }
      else if (event == kSelect)
      {
        sst::input::BeginKeyCapture(l.cursor);
        l.redraw = true;
        l.sound = kSelectSound;
      }
      else if (event == kBack)
      {
        REXLOG_INFO("[sst-menu] KEY BINDINGS closed");
        l.leave = true;
        l.sound = kBackSound;
      }
    }

    void MoveCursor(int event)
    {
      List &l = g_list;
      const int n = l.Count();
      l.cursor = (l.cursor + (event == kDown ? 1 : n - 1)) % n;
      const int lo = std::max(0, l.cursor - l.visible + 1);
      const int top = std::clamp(l.top, lo, std::max(lo, std::min(l.cursor, n - l.visible))); // Handle short lists (EXTRAS)

      if (top != l.top)
      {
        l.top = top;
        l.redraw = true;
      }

      l.sound = kMoveSound;
    }

    void SettingsEvent(int event)
    {
      List &l = g_list;
      Settings &current = Current();

      switch (event)
      {
      case kLeft:

      case kRight:
      {
        if (l.Row(l.cursor) < 0)
          break; // CONFIRM has no value

        const Settings before = current;
        Change(current, l.Row(l.cursor), event == kRight ? 1 : -1);

        if (current != before)
        {
          Apply(current);
          l.redraw = true;
          l.sound = kMoveSound;
          REXLOG_INFO("[sst-menu] {}", Describe(current));
        }

        break;
      }

      case kUp:

      case kDown:
        MoveCursor(event);
        break;

      case kSelect:
        Save(current);
        REXLOG_INFO("[sst-menu] VIDEO saved: {}", Describe(current));
        l.sound = kSelectSound;

        if (!l.pause && RestartNeeded())
        {
          l.dialog = true;
          SetRestartDialogUp(true);
          break;
        }

        l.leave = true;
        break;

      case kBack:
        if (current != g_snapshot)
        {
          current = g_snapshot;
          Apply(current);
        }

        REXLOG_INFO("[sst-menu] VIDEO cancelled: {}", Describe(current));
        l.leave = true;
        l.sound = kBackSound;
        break;
      }
    }

    void GeneralEvent(int event)
    {
      using namespace general;
      List &l = g_list;
      State &s = g_state;

      switch (event)
      {
      case kLeft:

      case kRight:
      {
        const int row = l.cursor, n = kStates[row];
        s.v[row] = (s.v[row] + (event == kRight ? 1 : n - 1)) % n; // Wrap values
        Write(row, s.v[row]);
        l.redraw = true;
        l.sound = kMoveSound;
        REXLOG_INFO("[sst-menu] GENERAL: {}", Describe(s));
        break;
      }

      case kUp:

      case kDown:
        MoveCursor(event);
        break;

      case kSelect:
      {
        l.sound = kSelectSound;
        const int choice = s.v[kLanguage];

        if (choice != s.snapshot[kLanguage])
        {
          sst::lang::SaveChoice(choice);

          // Restart if the selected language changes.
          if (sst::lang::ChoiceLanguage(choice) != sst::lang::Current())
          {
            REXLOG_INFO("[sst-menu] GENERAL saved: {} (restart for the language)", Describe(s));
            l.dialog = true;
            SetRestartDialogUp(true);
            break;
          }
        }

        REXLOG_INFO("[sst-menu] GENERAL saved: {}", Describe(s));
        l.leave = true;
        break;
      }

      case kBack:
        for (int row = 0; row < kLanguage; ++row)
        {
          if (s.v[row] != s.snapshot[row])
            Write(row, s.snapshot[row]);
        }

        std::copy(std::begin(s.snapshot), std::end(s.snapshot), std::begin(s.v));
        REXLOG_INFO("[sst-menu] GENERAL cancelled: {}", Describe(s));
        l.leave = true;
        l.sound = kBackSound;
        break;
      }
    }

    void ExtrasEvent(int event)
    {
      using namespace extra_list;
      List &l = g_list;

      switch (event)
      {
      case kLeft:

      case kRight:
        v[l.cursor] = v[l.cursor] ? 0 : 1;
        Write();
        l.redraw = true;
        l.sound = kMoveSound;
        REXLOG_INFO("[sst-menu] EXTRAS: {}", Describe());
        break;

      case kUp:

      case kDown:
        MoveCursor(event);
        break;

      case kSelect:
        sst::menu::extras::Save();
        REXLOG_INFO("[sst-menu] EXTRAS saved: {}", Describe());
        l.sound = kSelectSound;
        l.leave = true;
        break;

      case kBack:
        std::copy(std::begin(snapshot), std::end(snapshot), std::begin(v));
        Write();
        REXLOG_INFO("[sst-menu] EXTRAS cancelled: {}", Describe());
        l.leave = true;
        l.sound = kBackSound;
        break;
      }
    }

    void HandleEvent(int event)
    {
      List &l = g_list;
      l.NothingHappened();

      // Jump to scrollbar target, keeping the cursor's visible row.
      if (const int top = std::exchange(g_scroll_now, -1); top >= 0 && event == kUp)
      {
        const int line = l.cursor - l.top;
        l.top = std::clamp(top, 0, std::max(0, l.Count() - l.visible));
        l.cursor = std::clamp(l.top + line, 0, l.Count() - 1);
        l.redraw = true;
        l.new_visible = l.cursor - l.top;
        return;
      }

      if (l.keys && sst::input::KeyCaptureActive())
        return; // Ignore input during key capture

      if (l.touch)
      {
        // Move cursor; MODIFY opens editor, RESET restores layout, Back exits.
        if (event == kUp || event == kDown)
          MoveCursor(event);
        else if (event == kSelect && (l.cursor == kTouchModify || l.cursor == kTouchReset))
        {
          l.sound = kSelectSound;

          if (l.cursor == kTouchModify)
            sst::input::touch::BeginLayoutEdit();
          else
            sst::input::touch::ResetLayout();
        }
        else if (event == kBack)
        {
          l.leave = true;
          l.sound = kBackSound;
        }
      }
      else if (l.keys && event != kUp && event != kDown)
        KeyBindingsEvent(event);
      else if (l.general)
        GeneralEvent(event);
      else if (l.extras)
        ExtrasEvent(event);
      else
        SettingsEvent(event);

      l.new_visible = l.cursor - l.top;
    }

    // Toggle unused GENERAL row objects for EXTRAS.
    void ShowExtrasRows(bool show)
    {
      for (uint32_t object : extra_list::kHidden)
        g_anims.push_back({object, show ? kAnimShow : kAnimHide});

      extra_list::g_hidden = !show;
    }

    void Begin(bool pause)
    {
      g_snapshot = Current();
      g_list = {};
      g_list.visible = pause ? kPauseVisible : kVisible;
      g_list.pause = pause;
      g_list.touch = g_touch_next;
      g_list.keys = !pause && !g_list.touch && g_keys_next;
      g_list.general = !pause && !g_list.touch && !g_list.keys && general::g_next;
      g_list.extras = !pause && !g_list.touch && !g_list.keys && !g_list.general && extra_list::g_next;
      g_touch_next = false;
      g_keys_next = false;
      general::g_next = false;
      extra_list::g_next = false;

      // Restore EXTRAS rows if exit was missed.
      if (!g_list.extras && extra_list::g_hidden)
        ShowExtrasRows(true);

      g_keys_y_seen = sst::input::YPresses();
      g_markers = {};

      if (g_list.general)
      {
        if (GeneralRowOk())
          g_list.visible = general::kRows;

        general::Read(general::g_state);
        std::copy(std::begin(general::g_state.v), std::end(general::g_state.v), std::begin(general::g_state.snapshot));
        REXLOG_INFO("[sst-menu] GENERAL page opened: {}", general::Describe(general::g_state));
      }
      else if (g_list.extras)
      {
        extra_list::Read();
        std::copy(std::begin(extra_list::v), std::end(extra_list::v), std::begin(extra_list::snapshot));
        REXLOG_INFO("[sst-menu] EXTRAS page opened: {}", extra_list::Describe());
      }
      else if (g_list.touch)
      {
        // Hold the touch help panel through the intro.
        sst::input::touch::TouchHelpFrame(pause, 1500);
        REXLOG_INFO("[sst-menu] TOUCH CONTROLS page opened{}", pause ? " (pause menu)" : "");
      }
      else if (g_list.keys)
        REXLOG_INFO("[sst-menu] KEY BINDINGS page opened");
      else
        REXLOG_INFO("[sst-menu] VIDEO page opened{}: {}", pause ? " (pause menu)" : "", Describe(Current()));
    }

    // KEY BINDINGS: redraw after capture or cancellation; Y resets outside capture.
    bool Frame()
    {
      if (!g_list.keys)
        return false;

      const int captured = sst::input::PollKeyCapture();
      const uint32_t y = sst::input::YPresses();

      if (captured || sst::input::KeyCaptureActive())
      {
        g_keys_y_seen = y;
        return captured != 0;
      }

      if (y == g_keys_y_seen)
        return false;

      g_keys_y_seen = y;
      sst::input::ResetKeyBindings();
      return true;
    }

    // Restart declined: restore and save restart-only settings; keep page open.
    void CancelRestart()
    {
      List &l = g_list;

      if (l.general)
      {
        general::State &s = general::g_state;

        if (s.v[general::kLanguage] != s.snapshot[general::kLanguage])
        {
          s.v[general::kLanguage] = s.snapshot[general::kLanguage];
          sst::lang::SaveChoice(s.v[general::kLanguage]);
        }

        REXLOG_INFO("[sst-menu] restart cancelled: GENERAL {}", general::Describe(s));
      }
      else
      {
        Settings &current = Current();
        current.v[kAspect] = Boot().aspect;
        current.v[kShaderPrecision] = Boot().precision;
        Apply(current);
        Save(current);
        g_snapshot = current;
        REXLOG_INFO("[sst-menu] restart cancelled: VIDEO {}", Describe(current));
      }

      l.NothingHappened();
      l.redraw = true;
    }

    // GENERAL cursor keys: rows 0-3 use game keys; row 3-4 stretches via kGeneralCursorFrom / To. Wraps jump directly.
    uint32_t CursorKey(int k)
    {
      constexpr uint32_t kKeys[4] = {0xAFF91553, 0x417E03CC, 0xFFB6C545, 0x4318364C};
      const List &l = g_list;

      auto key = [&](int line)
      { return line >= 4 ? kGeneralCursorTo : kKeys[std::clamp(line, 0, 3)]; };

      const int from = l.old_visible, to = l.new_visible;

      if (k >= 2)
        return key(to);

      if (from < 4 && to < 4)
        return key(k == 0 ? from : to);

      if (from == 3 && to == 4)
        return k == 0 ? kGeneralCursorFrom : kGeneralCursorTo;

      if (from == 4 && to == 3)
        return k == 0 ? kGeneralCursorTo : kGeneralCursorFrom;

      return key(to); // No animation when wrapping to / from row 5
    }

    // kResult: 0 old row, 1 new row, 2 redraw, 3 leave, 4 sound, 5 restart dialog
    int Result(int k)
    {
      const List &l = g_list;

      // Map pause rows to visual order.
      auto line = [&](int i)
      { return l.pause && i >= 0 && i < pause::kRows ? pause::kVisualOrder[i] : i; };

      switch (k)
      {
      case 0:
        return line(l.old_visible);
      case 1:
        return line(l.new_visible);
      case 2:
        return l.redraw;
      case 3:
        return l.leave;
      case 4:
        return l.sound;
      default:
        return l.dialog;
      }
    }

    // Visible row label or value
    std::string RowText(int visible_row, bool label, bool pause)
    {
      const List &l = g_list;

      if (l.touch)
      {
        const int row = l.top + std::clamp(visible_row, 0, l.visible - 1);

        if (row < 0 || row >= kTouchRowCount)
          return " ";

        (void)label;
        return " "; // Touch overlay replaces row text
      }

      if (pause)
      {
        const int row = l.Row(l.top + std::clamp(visible_row, 0, kPauseVisible - 1));

        if (row < 0)
          return label ? PauseConfirmLabel() : std::string(" ");

        return label ? PauseLabel(row) : PauseValue(Current(), row);
      }

      const int line = l.top + std::clamp(visible_row, 0, kVisible - 1);

      if (l.keys)
        return label ? std::string(sst::input::KeyBindingLabel(line)) : sst::input::KeyBindingValue(line);

      const int row = l.Row(line);

      return label ? std::string(kRowInfo[row].label) : ValueText(Current(), row);
    }

    uint32_t PauseEvent(uint32_t hash)
    {
      for (auto [h, e] : kPauseEvents)
      {
        if (hash == h)
          return uint32_t(e);
      }

      return UINT32_MAX;
    }
  }

  bool HandleNative(PPCContext &ctx, const NativeCall &call, uint32_t index)
  {
    uint8_t *base = call.base;
    std::lock_guard lock(MenuMutex());
    general::g_ctx = &ctx;
    general::g_base = base;

    struct ClearContext
    {
      ~ClearContext() { general::g_ctx = nullptr; }
    } clear_context;

    switch (index)
    {
    case kBegin:

    case kPauseBegin:
      Begin(index == kPauseBegin);
      call.ReturnInt(0);
      return true;

    case kPageTitle:
      // Pause uses CONTROLLER text renamed CONTROLS in menu_texts.cpp.
      call.ReturnHash(g_list.touch ? (g_list.pause ? 0x193DCBADu : TextId(base, "TOUCH CONTROLS")) : g_list.keys  ? TextId(base, "KEY BINDINGS")
                                                                                                 : g_list.extras  ? TextId(base, "EXTRAS")
                                                                                                 : g_list.general ? general::kTitle
                                                                                                 : g_list.pause   ? pause::kTextVideo
                                                                                                                  : kTextVideoGame);
      return true;

    case kPageFrame:
      if (g_list.touch && !g_list.leave)
        sst::input::touch::TouchHelpFrame(false); // Touch help overlay
      else if (g_list.touch)
        sst::input::touch::TouchHelpEnd();

      call.ReturnInt(Frame());
      return true;

    case kPageReturnCursor:
      call.ReturnInt(g_list.keys || g_list.touch ? kControlsItem : g_list.general ? general::kSettingsItem
                                                               : g_list.extras    ? (video::kPhone ? extra_list::kSettingsItem : settings_row::kExtrasReturn)
                                                                                  : kVideoItem);
      return true;

    case kPageReturnScript:
      call.ReturnHash(g_list.keys ? kControllerScript : kSettingsScript);
      g_list.keys = false; // Page closing
      g_list.general = false;
      g_list.touch = false;

      if (g_list.extras && extra_list::g_hidden)
        ShowExtrasRows(true);

      g_list.extras = false;
      return true;

    case kEvent:

    case kPauseEvent:
    {
      uint32_t event = index == kEvent ? uint32_t(call.Int(0)) : PauseEvent(call.Raw(0));
      g_event_ms.store(NowMs(), std::memory_order_relaxed);
      g_event_pause.store(index == kPauseEvent, std::memory_order_relaxed);

      // Block page input during layout editing.
      if (sst::input::touch::LayoutEditing())
      {
        event = UINT32_MAX;
        g_touch = {};
      }

      // Process pause touch jobs here; Settings uses TouchStep().
      if (index == kPauseEvent)
      {
        if (g_list.touch && !g_list.leave)
          sst::input::touch::TouchHelpFrame(true);
        else if (g_list.touch)
          sst::input::touch::TouchHelpEnd();

        if (!kPauseConfirm && !g_list.leave && !g_list.touch && !sst::input::touch::LayoutEditing())
          sst::input::touch::MenuConfirmFrame(); // Touch Confirm beside Back (phones use CONFIRM row)

        ScrollBarFrame();

        if (event > kBack && !sst::input::touch::LayoutEditing())
        {
          const int touch = TouchEvent();

          if (touch >= 0)
            event = uint32_t(touch);
        }
        else
          g_touch = {}; // Controller input cancels touch job
      }

      if (event <= kBack)
        HandleEvent(int(event));
      else
        g_list.NothingHappened();

      // Animate the highlight from the original cursor row after a tap jump.
      if (const int from = std::exchange(g_jump_from, -1); from >= 0 && event <= kBack)
      {
        g_list.old_visible = from;
        g_list.new_visible = g_list.cursor - g_list.top;

        if (g_list.sound == kNoSound)
          g_list.sound = kMoveSound;
      }

      if (g_list.leave)
      {
        HideMarkers();

        if (g_list.extras && extra_list::g_hidden)
          ShowExtrasRows(true);
      }

      call.ReturnInt(0);
      return true;
    }

    case kLabel:

    case kValue:

    case kPauseLabel:

    case kPauseValue:
    {
      const bool label = index == kLabel || index == kPauseLabel;
      const bool pause_row = index == kPauseLabel || index == kPauseValue;

      if (g_list.extras && !pause_row)
      {
        const int line = call.Int(0);

        if (label && !extra_list::g_hidden && !g_list.leave)
          ShowExtrasRows(false);

        const int row = g_list.top + line;
        call.ReturnHash(line < 0 || line >= g_list.visible || row >= extra_list::kCount ? TextId(base, " ") : label ? extra_list::Label(base, row)
                                                                                                                    : extra_list::Value(base, row));
      }
      else if (g_list.general && !pause_row)
      {
        const int line = call.Int(0);

        if (line < 0 || line >= g_list.visible)
        {
          call.ReturnHash(TextId(base, " "));
        }
        else
        {
          const int row = std::clamp(g_list.top + line, 0, general::kCount - 1);
          call.ReturnHash(label ? general::Label(base, row) : general::Value(base, row));
        }
      }
      else if (!pause_row && call.Int(0) >= g_list.visible)
      {
        call.ReturnHash(TextId(base, " ")); // Blank hidden fifth row on four-row lists
      }
      else
      {
        call.ReturnHash(TextId(base, RowText(call.Int(0), label, pause_row)));
      }

      if (label)
        UpdateMarkers();

      return true;
    }

    case kResult:
      call.ReturnInt(Result(call.Int(0)));
      return true;

    case kPageRows:
      call.ReturnInt(g_list.visible);
      return true;

    case kPageCursorKey:
      call.ReturnHash(CursorKey(call.Int(0)));
      return true;

    case kRestart:
      SetRestartDialogUp(false);
      Restart();
      call.ReturnInt(0);
      return true;

    case kRestartCancel:
      SetRestartDialogUp(false);
      CancelRestart();
      call.ReturnInt(0);
      return true;
    }

    return false;
  }

  void UpdateDims(PPCContext &ctx, uint8_t *base)
  {
    bool dim_main[kVisible] = {}, dim_pause[pause::kRows] = {};
    bool pause = false;

    {
      std::lock_guard lock(MenuMutex());
      const List &l = g_list;
      const Settings &s = Current();
      pause = l.pause;
      const bool greyed = !l.keys && !l.general && !l.touch && !l.extras && !l.leave && !ResolutionFits(s, s.v[kResolution]);

      for (int line = 0; line < (pause ? int(pause::kLines) : kVisible); ++line)
      {
        const bool on = greyed && l.Row(l.top + line) == kResolution;
        (pause ? dim_pause : dim_main)[line] = on;
      }
    }

    // Restore alpha on the inactive page.
    for (int line = 0; line < kVisible; ++line)
      controls::DimText(ctx, base, g_dim_main[line], !pause && dim_main[line]);

    for (int line = 0; line < pause::kRows; ++line)
      controls::DimText(ctx, base, g_dim_pause[line], pause && dim_pause[line]);
  }

  std::vector<Anim> TakeAnims()
  {
    std::lock_guard lock(MenuMutex());
    return std::exchange(g_anims, {});
  }

  bool ScrollBarShown() { return g_scroll_bar; }

  bool TouchPageUp(bool &pause)
  {
    pause = g_event_pause.load(std::memory_order_relaxed);
    return NowMs() - g_event_ms.load(std::memory_order_relaxed) < 300;
  }

  int TouchStep()
  {
    std::lock_guard lock(MenuMutex());
    ScrollBarFrame(); // Update scrollbar each Settings frame
    return sst::input::touch::LayoutEditing() ? -1 : TouchEvent();
  }

  bool TouchScrollTo(float f)
  {
    std::lock_guard lock(MenuMutex());
    const List &l = g_list;

    if (NowMs() - g_bar_ms.load(std::memory_order_relaxed) > 400 || l.keys || l.touch || l.Count() <= l.visible)
      return false;

    // Set top row from finger position for next frame.
    const int span = l.Count() - l.visible, top = std::clamp(int(std::lround(f * float(span))), 0, span);
    TouchJob &t = g_touch;
    t = {};

    if (top != l.top)
    {
      t.active = true;
      t.top_to = top;
    }

    return true;
  }

  bool ConfirmOffered()
  {
    std::lock_guard lock(MenuMutex());
    return !g_list.keys && !g_list.touch && !g_list.leave && !sst::input::touch::LayoutEditing();
  }

  bool TouchScroll(int rows)
  {
    std::lock_guard lock(MenuMutex());
    const List &l = g_list;

    if (l.keys || l.touch || l.Count() <= l.visible || !rows)
      return false; // No scroll needed

    TouchJob &t = g_touch;
    const int scroll = std::clamp((t.active ? t.scroll : 0) + rows, -12, 12);
    t = {};
    t.active = scroll != 0;
    t.scroll = scroll;
    REXLOG_INFO("[sst-touch] {} page: swipe {} row(s)", l.pause ? "pause VIDEO" : "VIDEO", rows);
    return true;
  }

  bool TouchTap(float x, float y)
  {
    std::lock_guard lock(MenuMutex());
    const List &l = g_list;

    if (l.keys || l.touch)
      return false; // KEY BINDINGS uses keyboard; TOUCH CONTROLS uses overlay

    const Lines &g = l.pause ? kPauseLines : kPageLines;
    const int visible = std::min(l.visible, l.Count() - l.top);

    if (x < g.x0 || x > g.x1)
      return false;

    for (int line = 0; line < visible; ++line)
    {
      if (std::fabs(y - (g.first + g.step * float(line))) > g.half)
        continue;

      const int cur = l.cursor - l.top;
      int action = -1;

      if (l.touch)
      {
        const int row = l.top + line;
        action = row == kTouchModify || row == kTouchReset ? kSelect : -1; // Descriptions only move cursor
      }
      else if (l.pause && l.Row(l.top + line) < 0)
        action = kSelect; // CONFIRM saves and exits
      else if (x >= g.value_x0)
        action = x < g.value_mid ? kLeft : kRight; // Value arrow tap
      else if (line == cur && line == 0 && l.top > 0)
        action = kUp; // Scroll at the current edge row
      else if (line == cur && line == visible - 1 && l.top + l.visible < l.Count())
        action = kDown;
      else if (line == cur)
        action = kRight; // Tap selected label again to cycle value

      g_touch = {true, line, action, 0};
      REXLOG_INFO("[sst-touch] {} page: tap at {:.3f}, {:.3f} -> line {} (cursor on {}), {}", l.pause ? "pause VIDEO" : l.general ? "GENERAL"
                                                                                                                                  : "VIDEO",
                  x, y, line, cur, action == kLeft ? "left" : action == kRight ? "right"
                                                          : action == kUp      ? "scroll up"
                                                          : action == kDown    ? "scroll down"
                                                          : action == kSelect  ? "select"
                                                                               : "move");
      return true;
    }

    REXLOG_INFO("[sst-touch] {} page: tap at {:.3f}, {:.3f} is on no line", l.pause ? "pause VIDEO" : "settings", x, y);
    return false;
  }

  void PauseMenuStarted()
  {
    std::lock_guard lock(MenuMutex());

    if (g_list.pause)
      g_markers = {};

    g_scroll_bar = false;
  }

  bool KeyBindingsUp()
  {
    std::lock_guard lock(MenuMutex());
    return g_list.keys;
  }

  void OpenGeneralNext()
  {
    std::lock_guard lock(MenuMutex());
    general::g_next = true;
  }

  void OpenExtrasNext()
  {
    std::lock_guard lock(MenuMutex());
    extra_list::g_next = true;
  }

  void OpenTouchControlsNext()
  {
    std::lock_guard lock(MenuMutex());
    g_touch_next = true;
  }

  bool TouchControlsUp()
  {
    std::lock_guard lock(MenuMutex());
    return g_list.touch;
  }

  void OpenKeyBindingsNext()
  {
    std::lock_guard lock(MenuMutex());
    g_keys_next = true;
  }

  void KeyBindingsClosed()
  {
    std::lock_guard lock(MenuMutex());
    g_list.keys = false;
  }
}
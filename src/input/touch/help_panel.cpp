// Touch controls: the TOUCH CONTROLS page (the pause menu's box, Settings' phone diagram)

#include "input/touch/touch_controls_internal.h"

namespace sst::input::touch::detail
{
  struct HelpItem
  {
    size_t spot;      // the control (a kButtons index, or kStickSpot)
    const char *text; // what it does
    int column, row;
  };

  constexpr HelpItem kHelpItems[] = {
      {0, "= TOPSPIN SHOT", 0, 0},
      {1, "= SLICE SHOT", 0, 1},
      {2, "= SUPERSTAR", 0, 2},
      {5, "= PAUSE", 1, 0},
      {4, "= CHANGE VIEW", 1, 1},
      {3, "= MOVE PARTNER", 2, 0},
      {kStickSpot, "= MOVE PLAYER", 2, 1},
  };

  // (the Settings page's panel spans the whole width, as its rows do; its Back is the screen's Back button)
  constexpr HelpLayout kHelpMenu{0.5f, 0.50f, 3.0f, 0.245f, {0.05f, 0.375f, 0.69f}, {0.345f, 0.465f, 0.585f, 0}, 0.038f, 0.034f, 0.795f, {0.29f, 0.72f, 0}, {0.37f, 0.37f, 0}, 0.045f, 0.036f};
  // (phones: BACK as the third button, as on the pause menu's page - the page has no Back arrow)
  constexpr HelpLayout kHelpMenuPhone{0.5f, 0.50f, 3.0f, 0.245f, {0.05f, 0.375f, 0.69f}, {0.345f, 0.465f, 0.585f, 0}, 0.038f, 0.034f, 0.795f, {0.215f, 0.555f, 0.83f}, {0.30f, 0.30f, 0.16f}, 0.045f, 0.036f};
  // (the pause menu has no Back on phones: BACK is the panel's third button; rows spread over the zoomed box, 0.325 .. 0.595 of the screen, buttons at 0.69)
  constexpr HelpLayout kHelpPause{0.498f, 0.501f, 0.435f, 0.190f, {0.287f, 0.515f, 0.515f}, {0.350f, 0.4215f, 0.493f, 0.5645f}, 0.027f, 0.027f, 0.6395f, {0.360f, 0.540f, 0.679f}, {0.15f, 0.15f, 0.075f}, 0.028f, 0.022f};

  // Phones: the pause menu's scene is scaled up to fill the screen (scene_files, SetPauseZoom): its panel with it
  std::atomic<float> g_pause_zoom{1.0f}, g_pause_px{0.5f}, g_pause_py{0.5f};

  HelpLayout ZoomedPauseHelp()
  {
    HelpLayout l = kHelpPause;
    const float z = g_pause_zoom.load(std::memory_order_relaxed), px = g_pause_px.load(std::memory_order_relaxed), py = g_pause_py.load(std::memory_order_relaxed);
    auto x = [&](float &v)
    { v = px + (v - px) * z; };
    auto y = [&](float &v)
    { v = py + (v - py) * z; };
    x(l.panel_x);
    y(l.panel_y);
    l.panel_hw *= z;
    l.panel_hh *= z;

    for (float &c : l.column_x)
      x(c);

    for (float &r : l.row_y)
      y(r);

    l.icon *= z;
    l.text *= z;
    y(l.button_y);

    for (int b = 0; b < 3; ++b)
    {
      x(l.button_x[b]);
      l.button_hw[b] *= z;
    }

    l.button_hh *= z;
    l.button_text *= z;
    return l;
  }

  std::atomic<int64_t> g_help_ms{0}; // the last frame TOUCH CONTROLS was up
  std::atomic<bool> g_help_pause{false};
  std::atomic<int> g_help_flash{-1}; // a button just tapped (lit for a moment)
  std::atomic<int64_t> g_help_flash_ms{0};

  bool HelpShown()
  {
    return NowMs() - g_help_ms.load(std::memory_order_relaxed) < 300;
  }

  HelpLayout CurrentHelp()
  {
    return g_help_pause.load(std::memory_order_relaxed) ? ZoomedPauseHelp() : sst::menu::video::kPhone ? kHelpMenuPhone
                                                                                                       : kHelpMenu;
  }

  // (Settings shows the layout on a phone - kPhoneDiagram - with JOYSTICK and VIBRATION in a row under it)
  constexpr float kDiagramButtonsY = 0.688f, kDiagramStickX = 0.375f, kDiagramVibrationX = 0.625f;

  Rect StickButton(const HelpLayout &l, bool pause)
  {
    const float hw = l.icon * 4.6f;

    if (!pause)
      return {kDiagramStickX, kDiagramButtonsY, hw, l.icon * 0.95f, l.text * 0.8f};

    const float x0 = l.column_x[0];
    return {x0 - l.icon * (9.0f / 16.0f) + hw * (9.0f / 16.0f), l.row_y[3], hw, l.icon * 0.95f, l.text * 0.8f};
  }

  // VIBRATION: ON / OFF (Settings only: the pause menu has its own row) in the free cell, the second column's third row
  std::atomic<int> g_vibration_on{-1};
  std::atomic<bool> g_vibration_flip{false};

  Rect VibrationButton(const HelpLayout &l)
  {
    return {kDiagramVibrationX, kDiagramButtonsY, l.icon * 4.6f, l.icon * 0.95f, l.text * 0.8f};
  }

  // TOUCH CONTROLS on Settings: a landscape phone showing the player's layout at scale (x' = cx + (x - 0.5) S, y' = cy + (y - 0.5) S, S the screen height), each control named left or right with a leader line
  constexpr float kPhoneCy = 0.428f, kPhoneScreenH = 0.335f, kPhoneBezel = 0.026f, kLabelText = 0.030f, kLabelGap = 0.062f;

  size_t DrawPhoneDiagram(DrawItem *out, size_t max)
  {
    const float aspect = g_frame_aspect.load(std::memory_order_relaxed);
    const float S = kPhoneScreenH;
    size_t n = 0;

    if (max < 64)
      return 0;

    // The phone (frame heights: its body S + 2 bezels tall, aspect S + 2 bezels wide)
    DrawItem &phone = out[n++];
    phone = {};
    phone.x = 0.5f;
    phone.y = kPhoneCy;
    phone.width = aspect * S * 0.5f + kPhoneBezel;
    phone.radius = S * 0.5f + kPhoneBezel;
    phone.knob_x = kPhoneBezel;
    phone.shape = kPhoneArt;

    // Each control on the phone's screen
    struct Mark
    {
      size_t spot;
      const char *text;
      float x, y, r; // frame x, frame y, radius (frame heights)
      bool right;
      float label_y;
    };

    std::vector<Mark> marks;

    for (const HelpItem &it : kHelpItems)
    {
      const Spot sp = SpotOf(it.spot);
      const float fx = LayoutX(sp.x), fy = sp.y;
      Mark m{it.spot, it.text + 2, 0.5f + (fx - 0.5f) * S, kPhoneCy + (fy - 0.5f) * S, SpotRadius(it.spot, sp) * S, fx >= 0.5f, 0};

      if (it.spot == kStickSpot)
        m.r *= 0.75f; // (the stick's resting place: its ring)

      marks.push_back(m);
    }

    // Names, per side: in their controls' order top to bottom, at least kLabelGap apart, kept within the phone's height
    const float top = kPhoneCy - S * 0.5f - kPhoneBezel + kLabelText, bottom = kPhoneCy + S * 0.5f + kPhoneBezel - kLabelText;

    for (const bool right : {false, true})
    {
      std::vector<Mark *> side;

      for (Mark &m : marks)
        if (m.right == right)
          side.push_back(&m);

      // (top to bottom; on one row, the control nearer the names first)
      std::stable_sort(side.begin(), side.end(), [right](const Mark *a, const Mark *b)
                       { return std::fabs(a->y - b->y) > 0.01f ? a->y < b->y : (right ? a->x > b->x : a->x < b->x); });

      for (size_t k = 0; k < side.size(); ++k)
        side[k]->label_y = std::max(side[k]->y, k ? side[k - 1]->label_y + kLabelGap : top);

      // (pushed up again from the bottom when they ran past it)
      for (size_t k = side.size(); k-- > 0;)
        side[k]->label_y = std::min(side[k]->label_y, k + 1 < side.size() ? side[k + 1]->label_y - kLabelGap : bottom);
    }

    const float phone_l = 0.5f - (aspect * S * 0.5f + kPhoneBezel) / aspect, phone_r = 1.0f - phone_l; // (frame x)
    const float label_l = phone_l - 0.03f, label_r = phone_r + 0.03f;                                  // names end / start here

    for (const Mark &m : marks)
    {
      if (n + 24 >= max)
        break;

      // The line: from beside the name to the control's edge
      const float x0 = m.right ? label_r - 0.008f : label_l + 0.008f, y0 = m.label_y;
      float x1 = m.x, y1 = m.y;
      {
        const float dx = (x0 - x1) * aspect, dy = y0 - y1, len = std::sqrt(dx * dx + dy * dy);

        if (len > m.r)
        {
          x1 += dx / len * m.r / aspect;
          y1 += dy / len * m.r;
        }
      }

      constexpr float kPad = 0.0035f; // (frame heights: the shader's 3 pixels)
      auto segment = [&](float ax, float ay, float bx, float by)
      {
        DrawItem &line = out[n++];
        line = {};
        line.x = 0.5f * (ax + bx);
        line.y = 0.5f * (ay + by);
        line.width = std::fabs(bx - ax) * aspect * 0.5f + kPad;
        line.radius = std::fabs(by - ay) * 0.5f + kPad;
        line.shape = kLeader;
        line.style = ((bx > ax) == (by > ay)) ? 0 : 1; // (top left - bottom right, or bottom left - top right)
      };

      // (a straight line passing over another control would seem to point at it: it goes across at the name's height to above / below the control, then straight to it)
      auto crosses = [&](float ax, float ay, float bx, float by)
      {
        for (const Mark &o : marks)
        {
          if (&o == &m)
            continue;

          const float px = (o.x - ax) * aspect, py = o.y - ay, vx = (bx - ax) * aspect, vy = by - ay;
          const float t = std::clamp((px * vx + py * vy) / std::max(vx * vx + vy * vy, 1e-8f), 0.0f, 1.0f);
          const float ex = px - vx * t, ey = py - vy * t;

          if (ex * ex + ey * ey < o.r * o.r * 1.4f)
            return true;
        }

        return false;
      };

      if (crosses(x0, y0, x1, y1))
      {
        const float ey = m.y + (y0 > m.y ? m.r : -m.r); // (the control's edge facing the name's row)
        segment(x0, y0, m.x, y0);
        segment(m.x, y0, m.x, ey);
      }
      else
        segment(x0, y0, x1, y1);

      // The name: right-aligned to the line on the left, left-aligned on the right
      const size_t first = n;
      n += DrawTextFrame(out + n, max - n, m.text, m.right ? label_r : label_l, m.label_y, kLabelText, false, false);

      if (!m.right && n > first)
      {
        float right_edge = -1e9f;

        for (size_t k = first; k < n; ++k)
          right_edge = std::max(right_edge, out[k].x + (out[k].width > 0 ? out[k].width : out[k].radius) / aspect);

        const float shift = label_l - right_edge;

        for (size_t k = first; k < n; ++k)
          out[k].x += shift;
      }
    }

    // The controls themselves, over the lines' ends
    for (const Mark &m : marks)
    {
      if (n + 4 >= max)
        break;

      n += DrawControl(out + n, max - n, m.spot, m.x, m.y, m.spot == kStickSpot ? m.r / 0.75f : m.r, false, false);
    }

    return n;
  }

  size_t DrawHelp(DrawItem *out, size_t max)
  {
    const bool pause = g_help_pause.load(std::memory_order_relaxed);
    const HelpLayout l = CurrentHelp();
    size_t n = 0;

    if (max < 64)
      return 0;

    // (no white panel: the page in its own colours underneath; Settings puts each row of controls on a bar like the game's settings rows, the pause menu straight on its box; white text with the navy outline)
    DrawItem &backdrop = out[n++];
    backdrop = {};
    backdrop.x = FrameX(l.panel_x);
    backdrop.y = l.panel_y;
    backdrop.width = l.panel_hw;
    backdrop.radius = l.panel_hh;
    backdrop.shape = kPageBackdrop;
    backdrop.style = pause ? 1 : 0;

    if (!pause)
      n += DrawPhoneDiagram(out + n, max - n);

    // (the pause page lists only what's being played: singles no MOVE PARTNER, doubles no CHANGE VIEW, ball games only their shots, Virtua Squad its aim; filled column by column)
    HelpItem pause_items[std::size(kHelpItems)];
    size_t pause_count = 0;

    if (pause)
    {
      const int ball = g_ball_game.load(std::memory_order_relaxed);
      int cell = 0;

      for (const HelpItem &it : kHelpItems)
      {
        HelpItem shown = it;

        if (it.spot < kButtonCount && !Shown(kButtons[it.spot]))
          continue;

        if (it.spot == kStickSpot && ball == 5 && sst::cvars::touch_point_aim.Get())
        {
          shown.spot = kSpots; // (no icon)
          shown.text = "TAP OR DRAG ANYWHERE = AIM";
          cell = std::max(cell, 3); // (a long line: the second column, up to the panel's edge)
        }

        if (cell >= 7)
          break;

        shown.column = cell < 3 ? 0 : 1;
        shown.row = cell < 3 ? cell : cell - 3;
        pause_items[pause_count++] = shown;
        ++cell;
      }
    }

    for (size_t k = 0; k < pause_count; ++k)
    {
      const HelpItem &it = pause_items[k];
      const int column = it.column, row = it.row;
      const float x = l.column_x[column], y = l.row_y[row];

      if (n + 1 >= max)
        break;

      const bool icon = it.spot < kSpots;

      if (icon)
        n += DrawControl(out + n, max - n, it.spot, FrameX(x), y, l.icon, false, false);

      // (each description fits before the next column, or the panel's edge)
      const float text_lx = icon ? x + (l.icon + l.text * 0.4f) * (9.0f / 16.0f) : x - l.icon * (9.0f / 16.0f);
      float limit_lx = std::min(l.panel_x + l.panel_hw * (9.0f / 16.0f), 1.0f) - 0.03f;

      for (int c = column + 1; c < 3; ++c)
        if (l.column_x[c] > x + 0.01f)
        {
          limit_lx = l.column_x[c] - l.icon * (9.0f / 16.0f) * 1.4f;
          break;
        }

      n += DrawText(out + n, max - n, it.text, text_lx, y, l.text, true, false, std::max(limit_lx - text_lx, 0.01f) * (16.0f / 9.0f));
    }

    const int flash = NowMs() - g_help_flash_ms.load(std::memory_order_relaxed) < 250 ? g_help_flash.load() : -1;

    // (JOYSTICK: DYNAMIC / FIXED)
    if (n + 1 < max)
    {
      const Rect r = StickButton(l, pause);
      DrawItem &button = out[n++];
      button = {};
      button.x = FrameX(r.x);
      button.y = r.y;
      button.width = r.hw;
      button.radius = r.hh;
      button.shape = kTextButton;
      button.pressed = flash == 4;
      n += DrawText(out + n, max - n, g_stick_fixed.load(std::memory_order_relaxed) ? "JOYSTICK: FIXED" : "JOYSTICK: DYNAMIC", r.x, r.y, r.text, true, true, r.hw * 1.8f);
    }

    // (VIBRATION: ON / OFF - Settings, once the game thread has read it)
    if (const int vibration = g_vibration_on.load(std::memory_order_relaxed); !pause && vibration >= 0 && n + 1 < max)
    {
      const Rect r = VibrationButton(l);
      DrawItem &button = out[n++];
      button = {};
      button.x = FrameX(r.x);
      button.y = r.y;
      button.width = r.hw;
      button.radius = r.hh;
      button.shape = kTextButton;
      button.pressed = flash == 5;
      n += DrawText(out + n, max - n, vibration ? "VIBRATION: ON" : "VIBRATION: OFF", r.x, r.y, r.text, true, true, r.hw * 1.8f);
    }

    for (int b = 0; b < 3 && n + 1 < max; ++b)
    {
      if (l.button_hw[b] <= 0.0f)
        continue;

      DrawItem &button = out[n++];
      button = {};
      button.x = FrameX(l.button_x[b]);
      button.y = l.button_y;
      button.width = l.button_hw[b];
      button.radius = l.button_hh;
      button.shape = kTextButton;
      button.pressed = b == flash;
      n += DrawText(out + n, max - n, kHelpButtons[b], l.button_x[b], l.button_y, l.button_text, true, true, l.button_hw[b] * 1.8f);
    }

    return n;
  }
}
// Touch controls: pad and overlay rendering

#include "input/touch/touch_controls_internal.h"

namespace sst::input::touch::detail
{
  constexpr const char *kFontOrder = " ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-=.()/";
  constexpr float kPlaceRingRadius = 0.055f;

  // Draw text using layout x (lx) or frame x (fx).
  // Use the game font or block fallback; height is in frame heights, max_width limits game font width.
  size_t DrawTextFrame(DrawItem *out, size_t max, const char *english, float fx, float y, float height, bool white, bool centre, float max_width)
  {
    // Translate text to the game language (A-Z).
    const std::string translated = sst::text::Tr(english);
    const char *text = translated.c_str();
    const float aspect = g_frame_aspect.load(std::memory_order_relaxed);
    const size_t len = std::strlen(text);
    size_t n = 0;
    std::lock_guard lock(g_font_mutex);

    if (g_font.valid && g_font.cell)
    {
      // Centre capitals at 80% of height, leaving room for outlines.
      float scale = height * 0.8f / float(std::max<uint32_t>(g_font.ascent, 1)); // Frame heights per font pixel

      // Centre text using visible glyph bounds, not advances.
      float ink_l = 0, ink_r = 0, pen_px = 0;
      bool inked = false;

      for (size_t i = 0; i < len; ++i)
      {
        const uint8_t ch = uint8_t(text[i]);

        if (ch < 0x20 || ch >= 0x80 || !g_font.glyphs[ch - 0x20].has)
          continue;

        const OverlayFont::Glyph &g = g_font.glyphs[ch - 0x20];

        if (g.w && ch != ' ')
        {
          const float l = pen_px + float(g.xoff), r = l + float(g.w);
          ink_l = inked ? std::min(ink_l, l) : l;
          ink_r = inked ? std::max(ink_r, r) : r;
          inked = true;
        }

        pen_px += float(g.advance);
      }

      float width = (ink_r - ink_l) * scale;

      if (max_width > 0 && width > max_width)
        scale *= max_width / width, width = max_width;

      const float left = centre ? fx - ((ink_l + ink_r) * 0.5f * scale) / aspect : fx; // Pen start in frame x
      const float baseline = y + float(g_font.ascent) * scale * 0.5f;
      float pen = 0;

      for (size_t i = 0; i < len && n < max; ++i)
      {
        const uint8_t ch = uint8_t(text[i]);

        if (ch < 0x20 || ch >= 0x80 || !g_font.glyphs[ch - 0x20].has)
          continue;

        const OverlayFont::Glyph &g = g_font.glyphs[ch - 0x20];

        if (g.w && g.h && ch != ' ')
        {
          const float w = float(g.w) * scale, h = float(g.h) * scale;
          const char *at = std::strchr(kFontOrder, std::toupper(ch));
          DrawItem &d = out[n++];
          d = {};
          d.x = left + (pen + float(g.xoff) * scale + w * 0.5f) / aspect;
          d.y = baseline - float(g.ascent) * scale + h * 0.5f;
          d.width = w * 0.5f;
          d.radius = h * 0.5f;
          d.shape = kFontGlyph;
          d.glyph[0] = g.x, d.glyph[1] = g.y, d.glyph[2] = uint16_t(g.x + g.w), d.glyph[3] = uint16_t(g.y + g.h);
          d.fallback = at && *at ? kGlyph + uint32_t(at - kFontOrder) : kGlyph;
          d.pressed = white;
        }

        pen += float(g.advance) * scale;
      }

      return n;
    }

    // Block font: 5x7 cells, advance = 0.75 of height.
    const float advance = height * 0.75f / aspect; // Frame x per character
    float x = centre ? fx - advance * float(len) * 0.5f : fx;

    for (size_t i = 0; i < len && n < max; ++i, x += advance)
    {
      const char *at = std::strchr(kFontOrder, std::toupper(uint8_t(text[i])));

      if (!at || text[i] == ' ' || !text[i])
        continue;

      DrawItem &d = out[n++];
      d = {};
      d.x = x + advance * 0.5f;
      d.y = y;
      d.radius = height * 0.5f;
      d.shape = kGlyph + uint32_t(at - kFontOrder);
      d.pressed = white;
    }

    return n;
  }

  size_t DrawText(DrawItem *out, size_t max, const char *text, float lx, float y, float height, bool white, bool centre, float max_width)
  {
    return DrawTextFrame(out, max, text, FrameX(lx), y, height, white, centre, max_width);
  }

  // Draw a control; word = false uses the plain panel icon.
  size_t DrawControl(DrawItem *out, size_t max, size_t i, float fx, float y, float radius, bool pressed, bool word)
  {
    if (max < 1)
      return 0;

    size_t n = 0;
    DrawItem &d = out[n++];
    d = {};
    d.x = fx;
    d.y = y;
    d.radius = radius;
    d.shape = i < kButtonCount ? kButtons[i].shape : kStick;
    d.pressed = pressed;
    d.panel = !word; // TOUCH CONTROLS icons

    // Shot buttons use plain green / red discs.
    if (i < 2)
      d.no_label = true;

    // Disable SUPERSTAR until its meter is full, except in the panel.
    if (word && i < kButtonCount && kButtons[i].shape == kStar)
      d.disabled = !g_superstar_ready.load(std::memory_order_relaxed);

    return n;
  }

  size_t PadDrawItems(DrawItem *out, size_t max)
  {
    // Layout editor: dimmed backdrop, highlighted selection, confirm / cancel.
    if (g_editing.load() && max >= kSpots + 40)
    {
      size_t n = 0;
      int selected;

      {
        std::lock_guard lock(g_mutex);
        selected = g_edit_selected;
      }

      DrawItem &dim = out[n++];
      dim = {};
      dim.x = 0.5f, dim.y = 0.5f, dim.radius = 0.5f, dim.shape = kBackdrop;

      for (size_t i = 0; i < kSpots; ++i)
      {
        const Spot sp = SpotOf(i);
        n += DrawControl(out + n, max - n - 2, i, LayoutX(sp.x), sp.y, SpotRadius(i, sp), int(i) == selected, true);
      }

      for (auto [x, shape] : {std::pair{kEditDiscardX, kDiscard}, std::pair{kEditKeepX, kConfirm}})
      {
        DrawItem &d = out[n++];
        d = {};
        d.x = FrameX(x);
        d.y = kEditButtonsY;
        d.radius = kEditButtonRadius;
        d.shape = shape;
      }

      return n;
    }

    // Log pad visibility changes after CONTINUE.
    {
      static bool s_drawn = false;
      const bool drawn = PadShown();

      if (drawn != s_drawn && InMatch())
      {
        s_drawn = drawn;
        REXLOG_INFO("[sst-input] touch: pad {} (pause menu {}, {} ms since its last native {:X}; cutscene {})", drawn ? "drawn" : "not drawn", PauseMenuUp() ? "up" : "gone", NowMs() - PauseMenuLastNativeMs(), PauseMenuLastNativeId(), CutsceneUp() ? "up" : "no");
      }
      else if (!InMatch())
        s_drawn = false;
    }

    if (!PadShown())
    {
      // Menus: show Back when available.
      // Match cutscenes: show Options to pause.
      if (Active() && max >= 1 && InMatch() && !PauseMenuUp() && CutsceneUp() && g_cutscene_pause.load(std::memory_order_relaxed))
      {
        DrawItem &d = out[0];
        const Button &b = kButtons[kOptionsButton];
        const Spot sp = SpotOf(kOptionsButton);
        d.x = LayoutX(sp.x);
        d.y = sp.y;
        d.radius = SpotRadius(kOptionsButton, sp);
        d.shape = b.shape;
        d.pressed = false;
        return 1;
      }

      if (!Active() || max < 2 || (InMatch() && !PauseMenuUp()))
        return 0;

      size_t n = 0;

      if (MenuBackShown())
      {
        DrawItem &b = out[n++];
        b = {};
        b.x = kBackFx;
        b.y = BackFy();
        b.radius = kBackRadius;
        b.shape = kBackArrow;
        b.pressed = false;
      }

      // Scroll bar: white track, blue thumb showing the visible range.
      {
        ScrollBar bar;
        bool shown;

        {
          std::lock_guard lock(g_mutex);
          shown = ScrollBarShownLocked();
          bar = g_scroll_bar;
        }

        if (shown && bar.draw && max - n >= 4)
        {
          const float h = bar.y1 - bar.y0;
          DrawItem &t = out[n++];
          t = {};
          t.x = FrameX(bar.x);
          t.y = bar.y0 + h * 0.5f;
          t.width = bar.half_width;
          t.radius = h * 0.5f;
          t.shape = kPanel;

          DrawItem &k = out[n++];
          k = {};
          k.x = t.x;
          k.y = bar.y0 + h * (bar.top + bar.size * 0.5f);
          k.width = bar.half_width * 0.75f;
          k.radius = std::max(h * bar.size * 0.5f - 0.004f, 0.01f);
          k.shape = kTextButton;
        }
      }

      // Match setup: available player positions.
      {
        PlaceRings rings;

        {
          std::lock_guard lock(g_mutex);
          rings = g_place_rings;
        }

        for (int i = 0; NowMs() - rings.ms < 300 && i < rings.count && n + 4 < max; ++i)
        {
          DrawItem &d = out[n++];
          d = {};
          d.x = FrameX(rings.x[i]);
          d.y = rings.y[i];
          d.radius = kPlaceRingRadius;
          d.shape = kPlaceRing;
          d.pressed = i == rings.current;
        }
      }

      // Match setup: touch arrows on rows without the cursor.
      {
        PosArrows arrows;

        {
          std::lock_guard lock(g_mutex);
          arrows = g_pos_arrows;
        }

        for (int i = 0; NowMs() - arrows.ms < 300 && i < arrows.count && n + 6 < max; ++i)
        {
          if (i == arrows.cursor)
            continue;

          for (int side = 0; side < 2; ++side)
          {
            DrawItem &d = out[n++];
            d = {};
            d.x = FrameX(side == 0 ? arrows.left : arrows.right);
            d.y = arrows.y[i];
            d.width = arrows.half_w;
            d.radius = arrows.half_h;
            d.shape = kRowArrow;
            d.style = uint8_t(side);
          }
        }
      }

      // Match / ball game results buttons.
      {
        ResultButtons buttons;

        {
          std::lock_guard lock(g_mutex);
          buttons = g_result_buttons;
        }

        // Fade out after tapping.
        float alpha = 1.0f;

        if (buttons.fade_at && NowMs() > buttons.fade_at)
          alpha = 1.0f - float(NowMs() - buttons.fade_at) / float(kResultFadeMs);

        for (int i = 0; NowMs() - buttons.ms < 300 && alpha > 0.0f && i < 2 && max - n > 30; ++i)
        {
          if (!buttons.label[i][0])
            continue; // Tournament CONTINUE uses one button.

          const size_t first = n;
          DrawItem &d = out[n++];
          d = {};
          d.x = FrameX(buttons.x[i]);
          d.y = buttons.y;
          d.width = buttons.half_w;
          d.radius = buttons.half_h;
          d.shape = kTextButton;
          d.pressed = buttons.pressed == i;
          n += DrawText(out + n, max - n, buttons.label[i], buttons.x[i], buttons.y, buttons.text, true, true, buttons.half_w * 1.8f);

          if (alpha < 1.0f)
          {
            for (size_t k = first; k < n; ++k)
              out[k].fade = uint8_t(std::max<long>(out[k].fade, std::lround((1.0f - alpha) * 255.0f)));
          }
        }
      }

      if (MenuConfirmShown() && sst::menu::video::kPhone && max - n > 12)
      {
        DrawItem &b = out[n++];
        b = {};
        b.x = ConfirmBtnFx();
        b.y = kConfirmBtnY;
        b.width = kConfirmBtnHw;
        b.radius = kConfirmBtnHh;
        b.shape = kTextButton;
        b.pressed = g_help_flash.load() == 3 && NowMs() - g_help_flash_ms.load() < 200;
        const float lx = 0.5f + (b.x - 0.5f) * g_frame_aspect.load(std::memory_order_relaxed) / (16.0f / 9.0f);
        n += DrawText(out + n, max - n, "CONFIRM", lx, kConfirmBtnY, kConfirmBtnText, true, true, kConfirmBtnHw * 1.8f);
      }
      else if (MenuConfirmShown())
      {
        DrawItem &b = out[n++];
        b = {};
        b.x = kBackFx + kConfirmOffset / g_frame_aspect.load(std::memory_order_relaxed);
        b.y = BackFy();
        b.radius = kBackRadius;
        b.shape = kConfirm;
        b.pressed = false;
      }

      if (HelpShown())
        n += DrawHelp(out + n, max - n);

      return n;
    }

    if (max < kButtonCount + 32)
      return 0;

    bool pressed[kButtonCount] = {};
    rex::hid::PadState pad = {};
    const Spot stick = SpotOf(kStickSpot);
    float kx = 0, ky = 0, sx = LayoutX(stick.x), sy = stick.y;
    bool held = false;
    State(pad, pressed, &kx, &ky, &held, &sx, &sy);
    size_t n = 0;

    for (size_t i = 0; i < kButtonCount; ++i)
    {
      if (!Shown(kButtons[i]))
        continue;

      const Spot sp = SpotOf(i);
      n += DrawControl(out + n, max - n - 1, i, LayoutX(sp.x), sp.y, SpotRadius(i, sp), pressed[i], true);
    }

    if (PointMode())
      return n; // Pointer mode has no stick

    DrawItem &s = out[n++];
    s = {};
    s.x = held ? sx : LayoutX(stick.x);
    s.y = held ? sy : stick.y;
    s.radius = SpotRadius(kStickSpot, stick);
    s.shape = kStick;
    s.pressed = held;
    s.knob_x = kx;
    s.knob_y = ky;
    return n;
  }
}
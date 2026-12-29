// Controller settings page hooks
// - Swap Xbox 360 and DualShock 3 diagrams for the active device.
// - Y opens KEY BINDINGS or resets bindings on the KEY BINDINGS page.
// - Disable VIBRATION for keyboard input, including the pause menu.
// - Phones: VIBRATION toggles touch haptics (touch_menus.cpp).
//

#include "input/controls.h"
#include "input/touch_controls.h"
#include "menu/port_text.h"
#include "menu/menu_internal.h"
#include "menu/video_settings.h"

#include <rex/logging/log_category.h>
#include <rex/ppc/recompiled_code.h>

#include <algorithm>
#include <chrono>
#include <iterator>
#include <unordered_map>
#include <utility>

extern "C" void __imp__sub_821DFBC0(PPCContext &__restrict, uint8_t *);

namespace sst::menu::controls
{
  namespace
  {
    constexpr uint32_t kXboxPadGroup = 0x50034B87, kPs3PadGroup = 0x3A12D8E8;
    constexpr uint32_t kControllerLayer = 0xABB4502D; // SETTINGS_CONTROLLER layer; closed by native 4:3
    constexpr uint32_t kNavbarButtons = 0x69F54F57;   // Navbar native's first argument
    constexpr uint32_t kInputEvents = 0x7074624C;     // Input read argument (once per frame)
    constexpr uint32_t kEventSelect = 0x2FAB294A;
    constexpr uint32_t kSceneObjects = 0x82DB4370; // Scene manager (sub_82582110: lookup by hash)

    // Native IDs (group << 8 | index)
    constexpr uint32_t kNativeNavbar = 0x205, kNativeInput = 0x306, kNativePauseInput = 0x312;
    constexpr uint32_t kSceneGroup = 4, kSceneLeavePage = 3, kSceneHide = 5, kSceneAnimate = 10;

    struct State
    {
      bool ps = false;        // DualShock 3 diagram active
      bool open = false;      // Controller page open
      bool keys_hint = false; // Keyboard active on entry; offer KEY BINDINGS (Y)
      bool open_keys = false; // Open KEY BINDINGS on exit
      uint32_t y_seen = 0;    // Last handled YPresses() count
      uint32_t navbar = 0;    // Guest navbar array: Select, Confirm, Back, Y
      uint32_t scratch = 0;   // Native call buffer: +0 result (8), +8 values (8 x 4), +40 types (8)

      // Cache the last diagram animation (4:10: object, from, to, flags)
      struct Anim
      {
        uint32_t count = 0;
        uint32_t values[8]{};
        uint8_t types[8]{};
      } pad_anim;
    } g;

    bool WantPs3Diagram()
    {
      return sst::cvars::controller_diagram.Get() && sst::input::CurrentPromptStyle() == sst::input::PromptStyle::kPlayStation;
    }

    bool KeyboardInUse()
    {
      return sst::input::CurrentPromptStyle() == sst::input::PromptStyle::kKeyboard;
    }

    // Show the active device's diagram; keyboard uses Xbox prompt textures
    void UpdateDiagram(PPCContext &ctx, uint8_t *base, bool force)
    {
      const bool ps = WantPs3Diagram();

      if (!force && ps == g.ps)
        return;

      g.ps = ps;
      const uint32_t shown = ps ? kPs3PadGroup : kXboxPadGroup;
      SceneShow(ctx, base, shown, true);
      SceneShow(ctx, base, ps ? kXboxPadGroup : kPs3PadGroup, false);

      // Replay the last animation when switching diagrams
      if (!force && g.pad_anim.count)
      {
        State::Anim a = g.pad_anim;
        a.values[0] = shown;
        SceneCall(ctx, base, sub_82282AA0, a.values, a.types, a.count);
      }

      REXLOG_INFO("[sst-menu] controls page: {} diagram", ps ? "DualShock 3" : "Xbox 360 / keyboard");
    }

    // Dim VIBRATION to half alpha
    Dim g_dim_controls[] = {{0x7D139BC8}, {0x9FFE01DC}, {0xC9C4FF84}}; // VIBRATION, OFF, ON (SETTINGS_CONTROLLER\OPTION_2)
    Dim g_dim_pause[] = {{0x2408EA3F}, {0xAF864C0C}};                  // VIBRATION and value (pause row F8A9F905)

    uint32_t FindObject(PPCContext &ctx, uint8_t *base, uint32_t hash)
    {
      PPCContext c = ctx;
      c.r3.u64 = kSceneObjects;
      c.r4.u64 = hash;
      sub_82582110(c, base);
      return c.r3.u32;
    }

    void SetAlpha(PPCContext &ctx, uint8_t *base, uint32_t hash, uint32_t alpha)
    {
      const uint32_t values[2] = {hash, alpha};
      const uint8_t types[2] = {kHash, kInt};
      SceneCall(ctx, base, sub_82283318, values, types, 2);
    }

    template <size_t N>
    void DimTexts(PPCContext &ctx, uint8_t *base, Dim (&dims)[N], bool dim)
    {
      for (Dim &d : dims)
        DimText(ctx, base, d, dim);
    }

    // Pause menu VIBRATION row: alpha set by hand doesn't follow the menu's own fade, so fade the row here
    constexpr int64_t kPauseFadeMs = 500;        // The menu's fade (30 frames)
    constexpr int64_t kPauseReadGapMs = 250;     // No input read for this long: closed some other way
    constexpr int64_t kPauseHoldMs = 1500;       // Kept hidden this long after closing
    constexpr uint32_t kNativePageEnter = 0x402; // 4:2, the menu's first native when it opens
    constexpr uint32_t kNativeAnimate = 0x40A;

    struct PauseRowText
    {
      bool held = false;   // Alpha set by hand, not by the game
      uint8_t full = 0xFF; // Alpha when not greyed
      uint8_t shown = 0;   // Alpha while the menu is up
      uint8_t set = 0;     // Last alpha set
    };

    struct PauseRow
    {
      PauseRowText texts[std::size(g_dim_pause)];
      int64_t last_read = 0, closing = 0, opened = 0;
      bool faded = false;
    } g_pause_row;

    int64_t SteadyMs()
    {
      return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    // CONTINUE, RETRY / QUIT and a mission's RETRY
    bool IsPauseClosing(PPCContext &ctx, uint8_t *base, uint32_t id)
    {
      static constexpr uint32_t kClosing[][3] = {{0x26F7E3DD, 0x58FCC9F2, 0x3E3460A8}, {0xE93E1BB3, 0x7D1E2FE1, 0x0C128FB7}, {0xB4C101D3, 0xFBC94A42, 0xFBC94A42}};

      if (id != kNativeAnimate || ctx.r10.u32 < 3 || !ctx.r8.u32)
        return false;

      for (const auto &c : kClosing)
      {
        if (Load32(base, ctx.r8.u32) == c[0] && Load32(base, ctx.r8.u32 + 4) == c[1] && Load32(base, ctx.r8.u32 + 8) == c[2])
          return true;
      }

      return false;
    }

    void PauseRowRead(PPCContext &ctx, uint8_t *base)
    {
      PauseRow &p = g_pause_row;

      // Up again: undo the fade, unless the game has set the alpha since
      for (size_t i = 0; p.faded && i < std::size(g_dim_pause); ++i)
      {
        PauseRowText &t = p.texts[i];
        const uint32_t obj = t.held ? FindObject(ctx, base, g_dim_pause[i].hash) : 0;

        if (obj && *GuestPtr(base, obj + 0xB) == t.set)
          SetAlpha(ctx, base, g_dim_pause[i].hash, t.full);

        g_dim_pause[i].active = false;
      }

      p.last_read = SteadyMs();
      p.closing = p.opened = 0;
      p.faded = false;

      DimTexts(ctx, base, g_dim_pause, KeyboardInUse());

      for (size_t i = 0; i < std::size(g_dim_pause); ++i)
      {
        const Dim &d = g_dim_pause[i];
        PauseRowText &t = p.texts[i];

        if (d.active)
        {
          t = {true, d.original, d.written, d.written};
        }
        else if (t.held) // Restored by hand: held until the game sets it
        {
          const uint32_t obj = FindObject(ctx, base, d.hash);
          t.held = obj && *GuestPtr(base, obj + 0xB) == t.full;
          t.shown = t.set = t.full;
        }
      }
    }

    void PauseRowFrame(PPCContext &ctx, uint8_t *base, uint32_t id)
    {
      PauseRow &p = g_pause_row;
      const bool from_pause = (id == kNativePauseInput || id == kNativePageEnter || id == kNativeAnimate) && ctx.r4.u32 && IsPauseMenuModule(Load32(base, ctx.r4.u32 + 8));

      if (id == kNativePauseInput && sst::input::InMatch())
      {
        if (from_pause)
          PauseRowRead(ctx, base);

        return;
      }

      if (std::none_of(std::begin(p.texts), std::end(p.texts), [](const PauseRowText &t) { return t.held; }))
        return;

      const int64_t now = SteadyMs();

      if (from_pause && id == kNativePageEnter && p.faded && !p.opened)
        p.opened = now;
      else if (from_pause && !p.closing && !p.opened && IsPauseClosing(ctx, base, id))
        p.closing = now;

      if (!p.closing && !p.opened && now - p.last_read >= kPauseReadGapMs)
        p.closing = p.last_read;

      const int64_t since = p.opened ? p.opened : p.closing;

      if (!since || now - since > kPauseHoldMs)
        return;

      const float t = std::min(1.0f, float(now - since) / float(kPauseFadeMs));
      const float level = p.opened ? t : 1.0f - t;
      p.faded = true;

      for (size_t i = 0; i < std::size(g_dim_pause); ++i)
      {
        PauseRowText &text = p.texts[i];

        if (!text.held)
          continue;

        const uint32_t obj = FindObject(ctx, base, g_dim_pause[i].hash);
        const uint8_t a = obj ? *GuestPtr(base, obj + 0xB) : 0, want = uint8_t(float(text.shown) * level);

        // Gone, or the game fades it in itself
        if (!obj || (p.opened && a != text.set))
        {
          text.held = false;
          continue;
        }

        if (p.opened ? a != want : a > want)
          SetAlpha(ctx, base, g_dim_pause[i].hash, want);

        text.set = p.opened ? want : std::min(a, want);
      }
    }

    // Navbar native (2:5): add Y to the button list (second argument)
    void AddNavbarButton(PPCContext &ctx, uint8_t *base, bool keys_page)
    {
      if (!g.navbar)
        g.navbar = GuestAlloc(0x80);

      // Global navbar font
      const uint32_t label = TextId(base, sst::text::Fit(base, sst::text::Tr(keys_page ? "Reset to Defaults" : "Key Bindings"), "global"));

      if (!g.navbar || !label)
        return;

      // Static VM array: class, 0xFFFF8800 (no refcount), count, relative offset, 0x80000000 | capacity; elements are {value, type} button/text pairs
      const std::pair<uint32_t, uint32_t> elems[] = {{0, kInt}, {0xF1141A0A, kHash}, {6, kInt}, {0xFBD92248, kHash}, {2, kInt}, {0x3A648438, kHash}, {8, kInt}, {label, kHash}};
      const uint32_t list = ctx.r8.u32 + 8;                      // Second argument
      Store32(base, g.navbar, Load32(base, Load32(base, list))); // Copy the VM array class pointer
      Store32(base, g.navbar + 4, 0xFFFF8800);
      Store32(base, g.navbar + 8, uint32_t(std::size(elems)));
      Store32(base, g.navbar + 12, 0x14);
      Store32(base, g.navbar + 16, 0x80000000u | uint32_t(std::size(elems)));

      for (size_t i = 0; i < std::size(elems); ++i)
      {
        Store32(base, g.navbar + 0x14 + 8 * uint32_t(i), elems[i].first);
        Store32(base, g.navbar + 0x18 + 8 * uint32_t(i), elems[i].second);
      }

      Store32(base, list, g.navbar);
    }

    bool IsNavbarCall(PPCContext &ctx, uint8_t *base, uint32_t id)
    {
      return id == kNativeNavbar && ctx.r10.u32 == 3 && ctx.r8.u32 && Load32(base, ctx.r8.u32) == kNavbarButtons && *GuestPtr(base, ctx.r9.u32 + 2) == 6;
    }

    // Page input read (3:6)
    bool IsInputRead(PPCContext &ctx, uint8_t *base, uint32_t id)
    {
      return g.open && id == kNativeInput && ctx.r10.u32 == 1 && ctx.r8.u32 && Load32(base, ctx.r8.u32) == kInputEvents;
    }

    // Y returns Confirm to exit while preserving the layout type
    bool HandleY(PPCContext &ctx, uint8_t *base)
    {
      if (sst::input::YPresses() == g.y_seen)
        return false;

      g.y_seen = sst::input::YPresses();
      const uint32_t out = ctx.r3.u32;
      __imp__sub_821DFBC0(ctx, base);

      if (Load32(base, out + 4) <= kHash)
      {
        Store32(base, out, kEventSelect);
        Store32(base, out + 4, kHash);
        g.open_keys = true;
        REXLOG_INFO("[sst-menu] controls page: Y -> KEY BINDINGS");
      }

      return true;
    }

    // True if the original call was handled
    bool OnSceneNative(PPCContext &ctx, uint8_t *base, uint32_t index)
    {
      const uint32_t values = ctx.r8.u32;
      const uint32_t first = Load32(base, values);

      // On open, show the active diagram and pass the hidden diagram to the original call
      if (index == kSceneHide && first == kPs3PadGroup)
      {
        g.open = true;
        g.pad_anim = {};
        g.keys_hint = KeyboardInUse();
        g.y_seen = sst::input::YPresses();
        UpdateDiagram(ctx, base, true);
        Store32(base, values, g.ps ? kXboxPadGroup : kPs3PadGroup);
        __imp__sub_821DFBC0(ctx, base);
        return true;
      }

      // Page closing
      if (index == kSceneLeavePage && first == kControllerLayer)
      {
        g.open = false;
        g.ps = false;
      }

      // Cache diagram animations for live switching (hashes and numbers only)
      if (g.open && index == kSceneAnimate && (first == kXboxPadGroup || first == kPs3PadGroup))
      {
        State::Anim a;
        a.count = ctx.r10.u32;

        for (uint32_t i = 0; i < a.count; ++i)
        {
          a.values[i] = Load32(base, values + 4 * i);
          a.types[i] = *GuestPtr(base, ctx.r9.u32 + i);

          if (a.types[i] > kHash)
            a.count = 0;
        }

        g.pad_anim = a;
      }

      // Swap diagram references while DualShock 3 is shown
      if (g.ps)
      {
        for (uint32_t i = 0; i < ctx.r10.u32; ++i)
        {
          const uint32_t v = Load32(base, values + 4 * i);

          if (v == kXboxPadGroup || v == kPs3PadGroup)
            Store32(base, values + 4 * i, v == kXboxPadGroup ? kPs3PadGroup : kXboxPadGroup);
        }
      }

      return false;
    }
  }

  // Halve or restore text alpha each frame
  void DimText(PPCContext &ctx, uint8_t *base, Dim &d, bool dim)
  {
    if (!dim && !d.active)
      return;

    const uint32_t obj = FindObject(ctx, base, d.hash);

    if (!obj)
    {
      d.active = false;
      return;
    }

    const uint8_t a = *GuestPtr(base, obj + 0xB);

    if (dim)
    {
      if (!d.active || a != d.written)
      {
        d.original = a;
        d.written = uint8_t(a / 2);
        d.active = true;
        SetAlpha(ctx, base, d.hash, d.written);
      }
    }
    else
    {
      if (a == d.written)
        SetAlpha(ctx, base, d.hash, d.original);

      d.active = false;
    }
  }

  // Phone vibration panel: read/write on the game thread via natives 9:85 / 9:86 (pad +76); 9:86 updates the save
  void VibrationPanel(PPCContext &ctx, uint8_t *base)
  {
    bool pause = false;

    if (!video::kPhone || !sst::input::touch::TouchHelpUp(&pause) || pause)
      return;

    const bool flip = sst::input::touch::TakeVibrationFlip();
    static auto s_last = std::chrono::steady_clock::time_point{};
    const auto now = std::chrono::steady_clock::now();

    if (!flip && now - s_last < std::chrono::milliseconds(250))
      return;

    s_last = now;
    const auto ok = [](uint32_t a)
    { return a >= 0x10000u && a < 0xFFFF0000u; };
    const uint32_t game = Load32(base, 0x82DB7F08u);

    if (!ok(game) || !ok(Load32(base, game + 108)) || !ok(Load32(base, game + 32)) || !ok(Load32(base, game + 124)) || !ok(Load32(base, game + 112)))
      return;

    SceneCall(ctx, base, sub_8227DBB8, nullptr, nullptr, 0);
    int on = g.scratch && Load32(base, g.scratch) ? 1 : 0;

    if (flip)
    {
      const uint32_t value = on ? 0 : 1;
      const uint8_t type = kInt;
      SceneCall(ctx, base, sub_8227DC70, &value, &type, 1);
      SceneCall(ctx, base, sub_8227DBB8, nullptr, nullptr, 0);
      on = g.scratch && Load32(base, g.scratch) ? 1 : 0;
      REXLOG_INFO("[sst-menu] TOUCH CONTROLS: VIBRATION set {}", on ? "ON" : "OFF");
      sst::input::touch::SaveVibration(on != 0); // Persist for KeepVibration's 9:249 response (natives.cpp)
    }

    sst::input::touch::SetVibrationValue(on);
  }

  bool OnNative(PPCContext &ctx, uint8_t *base, uint32_t id)
  {
    VibrationPanel(ctx, base);

    // Update the diagram for the active device
    if (g.open)
      UpdateDiagram(ctx, base, false);

    // Y: KEY BINDINGS for keyboard users; Reset to Defaults on the bindings page
    const bool keys_page = !g.open && page::KeyBindingsUp();

    if (((g.open && g.keys_hint) || keys_page) && IsNavbarCall(ctx, base, id))
      AddNavbarButton(ctx, base, keys_page);

    // Dim VIBRATION for keyboard input on the controls page and the pause menu
    if (IsInputRead(ctx, base, id))
      DimTexts(ctx, base, g_dim_controls, KeyboardInUse());

    PauseRowFrame(ctx, base, id);

    if (g.keys_hint && IsInputRead(ctx, base, id) && HandleY(ctx, base))
      return true;

    if ((id >> 8) == kSceneGroup && ctx.r10.u32 >= 1 && ctx.r10.u32 <= 8 && ctx.r8.u32)
      return OnSceneNative(ctx, base, id & 0xFF);

    return false;
  }

  void FadeObjects(PPCContext &ctx, uint8_t *base, const uint32_t *hashes, size_t count, bool hide)
  {
    static std::unordered_map<uint32_t, uint8_t> s_alpha; // Original object alpha

    for (size_t i = 0; i < count; ++i)
    {
      const uint32_t h = hashes[i], obj = FindObject(ctx, base, h);

      if (!obj)
        continue;

      if (hide)
      {
        s_alpha[h] = *GuestPtr(base, obj + 0xB);
        SetAlpha(ctx, base, h, 0);
      }
      else
      {
        const auto it = s_alpha.find(h);
        SetAlpha(ctx, base, h, it != s_alpha.end() ? it->second : 0xFF);
      }
    }
  }

  int ObjectAlpha(PPCContext &ctx, uint8_t *base, uint32_t hash)
  {
    const uint32_t obj = FindObject(ctx, base, hash);
    return obj ? int(*GuestPtr(base, obj + 0xB)) : -1;
  }

  void SetObjectAlpha(PPCContext &ctx, uint8_t *base, uint32_t hash, uint32_t alpha)
  {
    if (FindObject(ctx, base, hash))
      SetAlpha(ctx, base, hash, alpha);
  }

  void KeepFaded(PPCContext &ctx, uint8_t *base, const uint32_t *hashes, size_t count)
  {
    for (size_t i = 0; i < count; ++i)
    {
      const uint32_t obj = FindObject(ctx, base, hashes[i]);

      if (obj && *GuestPtr(base, obj + 0xB) != 0)
        SetAlpha(ctx, base, hashes[i], 0);
    }
  }

  bool TakeOpenKeyBindings()
  {
    return std::exchange(g.open_keys, false);
  }

  void SceneCall(PPCContext &ctx, uint8_t *base, void (*native)(PPCContext &__restrict, uint8_t *), const uint32_t *values, const uint8_t *types, uint32_t count)
  {
    if (!g.scratch)
      g.scratch = GuestAlloc(64);

    if (!g.scratch)
      return;

    count = std::min(count, 8u);
    std::memset(GuestPtr(base, g.scratch), 0, 48);

    for (uint32_t i = 0; i < count; ++i)
    {
      Store32(base, g.scratch + 8 + 4 * i, values[i]);
      *GuestPtr(base, g.scratch + 40 + i) = types[i];
    }

    PPCContext c = ctx;
    c.r3.u64 = g.scratch;
    c.r5.u64 = g.scratch + 8;
    c.r6.u64 = g.scratch + 40;
    c.r7.u64 = count;
    c.r8.u64 = ctx.r6.u64;
    c.r9.u64 = ctx.r7.u64;
    native(c, base);
  }

  void SceneShow(PPCContext &ctx, uint8_t *base, uint32_t object, bool show)
  {
    const uint8_t type = kHash;
    SceneCall(ctx, base, show ? sub_82282BB8 : sub_82282C28, &object, &type, 1);
  }
}
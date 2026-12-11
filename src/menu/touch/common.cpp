// Touch menus: shared state, scene and script helpers, tap jobs

#include "menu/touch/touch_menus_internal.h"

namespace sst::menu::touch_menus::detail
{
  std::atomic<uint32_t> g_loading_module{0};
  std::atomic<int64_t> g_loading_ms{0}; // Last loading native
  constexpr float kSetFirst = 0.260f, kSetStep = 0.087f, kSetHalf = 0.040f, kSetX0 = -0.25f, kSetX1 = 0.65f;

  // Scene object lookup (sub_82582110): state +0xB alpha, +0xC x, +0x10 y, +0x14 / +0x18 scale (group-relative)
  constexpr uint32_t kSceneObjects = 0x82DB4370;
  struct CursorHold
  {
    uint32_t hash = 0;
    bool on = false;
    int saved = -1;
  };

  // Character portraits (table 1, 2x8): group 886618A3 at (-0.004, -0.096), size 0.104 x 0.123. Slot 33 follows highlight native 4:10.
  constexpr uint32_t kCharPortraits[16] = {0x0A2227B5, 0xF3DD4AEC, 0x9AE4AD34, 0x8C04E836, 0x2D67867A, 0x885BA422, 0xA05E5989, 0x84758B59, 0x872506F9, 0x787F8641, 0xE1EC80D9, 0x08618A14, 0x98A6A956, 0x89F304ED, 0x98C1CB3F, 0xC667FE98};

  // Player highlight labels (charselect table 2: g2[2p + 1]); locked: 0CE1C126
  constexpr uint32_t kCharHoverLabels[4] = {0x020AEA33, 0x99112DC2, 0xC1702B5D, 0x17CF7BD9};
  constexpr uint32_t kCharHoverLocked = 0x0CE1C126;

  // Global navbar: show / hide (4:4 / 4:5), layout keys (4:10: 5E391A57 / E9431AC5)
  constexpr uint32_t kNavbar = 0x9B018888, kNavbarBackIcon = 0x13C3BD03, kNavbarBackText = 0x919C44F8;
  constexpr uint32_t kNavbarStrip = 0x91B6EFF4; // Bottom blue GORDs, separate from buttons

  int64_t NowMs()
  {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
  }

  std::mutex g_mutex;                          // Shared state below
  std::unordered_map<uint32_t, int> g_modules; // module -> screen
  Tap g_tap;
  bool g_tap_generic = false;             // Tap on menu without known item positions
  std::atomic<bool> g_tap_pending{false}; // Checked by natives without locking
  Job g_job;
  int64_t g_last_read[kScreens] = {};
  bool g_screen_touched[kScreens] = {}; // Tapped since screen appeared
  CursorHold g_cursor_hold[kScreens];

  // Hide or restore cursor each frame; requires g_mutex
  void HoldCursor(PPCContext &ctx, uint8_t *base, int screen, uint32_t hash, bool want)
  {
    CursorHold &h = g_cursor_hold[screen];

    if (h.on && (!want || h.hash != hash))
    {
      controls::SetObjectAlpha(ctx, base, h.hash, uint32_t(std::max(h.saved, 0)));
      h.on = false;
      REXLOG_INFO("[sst-touch] {}: the cursor shown", kScreenNames[screen]);
    }

    if (!want)
      return;

    const int a = controls::ObjectAlpha(ctx, base, hash);

    if (a < 0)
      return;

    if (!h.on)
    {
      h = {hash, true, a}; // Save original alpha, including 0
      REXLOG_INFO("[sst-touch] {}: no cursor until a tap", kScreenNames[screen]);
    }
    else if (a > 0)
    {
      h.saved = a; // Game restored alpha
    }

    controls::SetObjectAlpha(ctx, base, hash, 0);
  }

  // Navbar Back
  bool g_navbar_shown = false, g_back_shown = false, g_strip_shown = false;
  std::atomic<uint32_t> g_last_script{0};   // Last started script (OnScriptStarted)
  std::atomic<bool> g_title_text_up{false}; // PRESS START visible (OnScriptStarted)

  bool Enabled()
  {
    return sst::cvars::touch_menus.Get() && touch::Active();
  }

  // Animated object state (0: not loaded)
  uint32_t ObjectState(PPCContext &ctx, uint8_t *base, uint32_t hash)
  {
    PPCContext c = ctx;
    c.r3.u64 = kSceneObjects;
    c.r4.u64 = hash;
    sub_82582110(c, base);
    return c.r3.u32;
  }

  float LoadF(uint8_t *base, uint32_t addr)
  {
    return std::bit_cast<float>(Load32(base, addr));
  }

  bool ObjectXY(PPCContext &ctx, uint8_t *base, uint32_t hash, float &x, float &y)
  {
    const uint32_t s = ObjectState(ctx, base, hash);

    if (!s)
      return false;

    x = LoadF(base, s + kStateX);
    y = LoadF(base, s + kStateY);
    return std::isfinite(x) && std::isfinite(y);
  }

  int32_t Slot(uint8_t *base, uint32_t vm, int16_t slot)
  {
    const uint32_t values = Load32(base, vm + kVmValues);
    return values ? int32_t(Load32(base, values + 4 * uint32_t(slot))) : 0;
  }

  // Hit-test navbar Back at its current position
  bool BackHit(PPCContext &ctx, uint8_t *base, float x, float y)
  {
    // Touch Back replaces hidden navbar Back
    if (!g_navbar_shown || !g_back_shown || HideNavbar())
      return false;

    float gx, gy, ix, iy, tx, ty;

    if (!ObjectXY(ctx, base, kNavbar, gx, gy) || !ObjectXY(ctx, base, kNavbarBackIcon, ix, iy) || !ObjectXY(ctx, base, kNavbarBackText, tx, ty))
      return false;

    const float x0 = gx + ix - 0.015f, x1 = gx + tx + 0.085f, y0 = gy + iy - 0.02f, y1 = gy + iy + 0.075f;
    return x >= x0 && x <= x1 && y >= y0 && y <= y1;
  }

  // Track navbar Back for touch overlay every 100 ms
  void TrackBackSpot(PPCContext &ctx, uint8_t *base)
  {
    static int64_t s_last = 0;
    static int s_logged = 0;
    const int64_t now = NowMs();

    if (now - s_last < 100)
      return;

    s_last = now;
    float gx, gy, ix, iy;

    {
      std::lock_guard lock(g_mutex);

      if (!g_navbar_shown || !g_back_shown)
        return;
    }

    if (!ObjectXY(ctx, base, kNavbar, gx, gy) || !ObjectXY(ctx, base, kNavbarBackIcon, ix, iy))
      return;

    const float x = gx + ix + 0.022f, y = gy + iy + 0.028f; // Icon centre

    if (x < -0.2f || x > 1.2f || y < 0.55f || y > 1.0f)
      return; // Still sliding on-screen

    touch::SetMenuBackSpot(x, y);

    if (s_logged < 6)
    {
      ++s_logged;
      REXLOG_INFO("[sst-touch] Back button: at the blue bar's Back, {:.3f}, {:.3f} (bar {:.3f}, {:.3f})", x, y, gx, gy);
    }
  }

  std::unordered_map<uint32_t, CachedGlobal> g_globals; // Game thread only

  bool ReadGlobal(uint8_t *base, uint32_t hash, uint32_t &value, int64_t now)
  {
    CachedGlobal &c = g_globals[hash];

    if (c.node && Load32(base, c.node + 20) == hash)
    {
      value = Load32(base, c.node + 24);
      return true;
    }

    c.node = 0;

    if (now - c.missed_ms < 2000)
      return false;

    // Find global tree node (value at +24)
    uint32_t stack[64];
    int top = 0, visited = 0;
    const uint32_t root = Load32(base, 0x82F72960);

    if (root)
      stack[top++] = root;

    while (top > 0 && visited < 8192)
    {
      const uint32_t n = stack[--top];
      ++visited;

      if (n < 0x10000000u || n > 0xFFFF0000u)
        continue;

      if (Load32(base, n + 20) == hash)
      {
        c.node = n;
        value = Load32(base, n + 24);
        return true;
      }

      const uint32_t l = Load32(base, n + 4), r = Load32(base, n + 8);

      if (l && top < 64)
        stack[top++] = l;

      if (r && top < 64)
        stack[top++] = r;
    }

    c.missed_ms = now;
    return false;
  }

  // Overlay font: Global_EN 0x0B00FFBD (ASCII, 24 px lines). Retry every 1 s; refresh every 5 s once found.
  constexpr uint32_t kOverlayFont = 0x0B00FFBD;

  void LoadOverlayFont(uint8_t *base)
  {
    static std::atomic<int64_t> s_next{0};
    static bool s_logged = false;
    static uint32_t s_fetch0 = 0, s_fetch1 = 0;
    const int64_t now = NowMs();

    if (!touch::Supported() || now < s_next.load(std::memory_order_relaxed))
      return;

    sst::text::FontAtlas atlas;
    std::string why;
    const bool ok = sst::text::ReadFontAtlas(base, "global", kOverlayFont, atlas, &why);
    s_next.store(now + (ok ? 5000 : 1000), std::memory_order_relaxed);

    if (!ok)
    {
      static std::string s_why;

      if (why != s_why) // Log each new failure reason
        REXLOG_INFO("[sst-touch] the game's font isn't readable yet (Global_EN font {:08X}: {}); the overlay uses its block font", kOverlayFont, why);

      s_why = why;
      return;
    }

    if (s_logged && atlas.fetch[0] == s_fetch0 && atlas.fetch[1] == s_fetch1)
      return;

    touch::OverlayFont font;
    font.valid = true;
    std::copy(std::begin(atlas.fetch), std::end(atlas.fetch), font.fetch);
    font.cell = atlas.cell;
    font.ascent = atlas.ascent;
    size_t count = 0;

    for (size_t i = 0; i < 96; ++i)
    {
      const sst::text::FontGlyph &g = atlas.glyphs[i];
      auto &o = font.glyphs[i];
      o.x = g.x, o.y = g.y, o.w = g.w, o.h = g.h, o.xoff = g.xoff, o.advance = g.advance, o.ascent = g.ascent, o.has = atlas.has[i];
      count += o.has;
    }

    // Require A-Z and '='; otherwise keep block font
    for (char c : std::string_view("ABCDEFGHIJKLMNOPQRSTUVWXYZ="))
      font.valid = font.valid && font.glyphs[c - 0x20].has;

    touch::SetOverlayFont(font);
    s_fetch0 = atlas.fetch[0], s_fetch1 = atlas.fetch[1];
    s_logged = true;
    REXLOG_INFO("[sst-touch] overlay font: Global_EN {:08X}, {} glyphs, cell {} ascent {}, page {}x{} fetch {:08X} {:08X} {:08X}{}", kOverlayFont, count, atlas.cell, atlas.ascent, atlas.page_w, atlas.page_h, atlas.fetch[0], atlas.fetch[1], atlas.fetch[2], font.valid ? "" : " (letters missing: block font kept)");
  }

  // Convert pending tap to screen job; requires g_mutex
  void TakeTap(PPCContext &ctx, uint8_t *base, uint32_t vm, int screen, uint32_t channel)
  {
    if (!g_tap.valid)
      return;

    const Tap tap = g_tap;
    g_tap.valid = false;
    g_tap_pending.store(false, std::memory_order_release);

    if (NowMs() - tap.at > 1500)
      return;

    Job job;
    job.screen = screen;
    job.started = NowMs();

    if (screen >= 0 && screen < kScreens)
      g_screen_touched[screen] = true; // Show cursor after tap (HoldCursor)

    if (screen != kMainMenu && BackHit(ctx, base, tap.x, tap.y))
      job.kind = Kind::kBack;
    else if (screen == kMainMenu)
    {
      g_main_touched = true;
      MainHit(ctx, base, vm, tap.x, tap.y, job);
      REXLOG_INFO("[sst-touch] main menu: level {}, category {}, item {}", Slot(base, vm, kMainLevel), Slot(base, vm, kMainCategory), Slot(base, vm, kMainItem));
    }
    else if (screen == kAudio || screen == kSaveLoad || screen == kController || screen == kHiscores)
      GameHit(base, vm, screen, tap.x, tap.y, job);
    else if (screen == kPage)
    {
      page::TouchTap(tap.x, tap.y); // Page handles its own input jobs
      return;
    }
    else if (screen == kSettings)
    {
      bool page_pause = false;

      if (page::TouchPageUp(page_pause))
      {
        if (!page_pause)
          page::TouchTap(tap.x, tap.y); // Settings subpage is open

        return;
      }

      const int count = std::clamp(Slot(base, vm, kSetCount), 0, 6);

      for (int i = 0; i < count && tap.x >= kSetX0 && tap.x <= kSetX1; ++i)
      {
        if (std::fabs(tap.y - (kSetFirst + kSetStep * float(i))) <= kSetHalf)
        {
          job.kind = Kind::kSetRow;
          job.target = i;
        }
      }

      REXLOG_INFO("[sst-touch] settings: cursor {} of {}", Slot(base, vm, kSetCursor), count);
    }
    else if (screen == kPosSelect && channel == kMenuChannel)
    {
      PosHit(tap.x, tap.y, job);
      REXLOG_INFO("[sst-touch] match setup: row {}", Slot(base, vm, kPosRow));
    }
    else if (screen == kPosSelect)
    {
      // Tap another ring to move; own ring or outside court to confirm
      if (!PlaceHit(base, vm, tap.x, tap.y, job))
        return;
    }
    else if (screen == kCharSelect)
      CharHit(tap.x, tap.y, job);
    else if (screen == kPause)
    {
      bool page_pause = false;
      float px = tap.x, py = tap.y;
      PauseUnzoom(px, py); // Undo phone pause-menu scaling

      if (page::TouchPageUp(page_pause) && page_pause)
      {
        page::TouchTap(px, py); // Pause VIDEO page handles its own taps
        return;
      }

      PauseHit(ctx, base, vm, px, py, job);
    }
    else if (screen == kResults)
    {
      ResHit(ctx, base, vm, tap.x, tap.y, job);

      const ResLayout lay = ResLayoutOf(base, vm);

      // Select row immediately to open YES / NO dialog
      if (job.kind == Kind::kResRow)
        job.action = kSelect;

      REXLOG_INFO("[sst-touch] {} results: row {}, yes / no box {}, choice {}, slot 30 {}, 10:92 = {}, {} menu reads since the last tap", lay.score ? "ball game" : "match", Slot(base, vm, lay.row), Slot(base, vm, lay.dialog), Slot(base, vm, lay.choice), Slot(base, vm, 30), g_res_gate, g_res_reads);
      g_res_reads = 0;
    }

    if (job.kind == Kind::kNone)
    {
      REXLOG_INFO("[sst-touch] {}: tap at {:.3f}, {:.3f} is on no item", kScreenNames[screen], tap.x, tap.y);
      return;
    }

    REXLOG_INFO("[sst-touch] {}: tap at {:.3f}, {:.3f} -> {} {}{}", kScreenNames[screen], tap.x, tap.y, job.kind == Kind::kBack ? "Back" : job.kind == Kind::kSelect     ? "select"
                                                                                                                                       : job.kind == Kind::kMainCategory ? "category"
                                                                                                                                       : job.kind == Kind::kMainItem     ? "item"
                                                                                                                                       : job.kind == Kind::kPosRow       ? "row"
                                                                                                                                       : job.kind == Kind::kResRow       ? "row"
                                                                                                                                       : job.kind == Kind::kResChoice    ? (job.target == 0 ? "YES" : "NO")
                                                                                                                                       : job.kind == Kind::kPauseRow     ? "row"
                                                                                                                                       : job.kind == Kind::kPauseChoice  ? (job.target == 0 ? "left" : "right")
                                                                                                                                       : job.kind == Kind::kPlace        ? "place"
                                                                                                                                                                         : "character",
                job.target, job.kind == Kind::kPosRow ? std::format(" (event {:08X})", job.action) : std::string());
    g_job = job;
  }

  void Done(const char *why)
  {
    if (g_job.kind != Kind::kNone && why)
      REXLOG_INFO("[sst-touch] {}: {} after {} step(s)", kScreenNames[g_job.screen], why, g_job.steps);

    g_job = Job{};
    g_jump.done = true;
  }

  // Bounded global tree search ([0x82F72960]): node +4 left, +8 right, +20 hash, +24 value, +28 type; no assumed ordering.
  bool ScriptGlobal(uint8_t *base, uint32_t hash, uint32_t &value, uint32_t &type)
  {
    uint32_t stack[64];
    int top = 0, visited = 0;
    const uint32_t root = Load32(base, 0x82F72960);

    if (root)
      stack[top++] = root;

    while (top > 0 && visited < 8192)
    {
      const uint32_t n = stack[--top];
      ++visited;

      if (n < 0x10000000u || n > 0xFFFF0000u)
        continue;

      if (Load32(base, n + 20) == hash)
      {
        value = Load32(base, n + 24);
        type = Load32(base, n + 28);
        return true;
      }

      const uint32_t l = Load32(base, n + 4), r = Load32(base, n + 8);

      if (l && top < 64)
        stack[top++] = l;

      if (r && top < 64)
        stack[top++] = r;
    }

    return false;
  }

  // Array element address (0: invalid array or index)
  uint32_t ArrayElem(uint8_t *base, uint32_t vm, int16_t slot, int index)
  {
    const uint32_t types = Load32(base, vm + 0x10), values = Load32(base, vm + kVmValues);

    if (!types || !values || index < 0 || *GuestPtr(base, types + uint32_t(slot)) != 6)
      return 0;

    const uint32_t arr = Load32(base, values + 4 * uint32_t(slot));

    if (!arr || Load32(base, arr + 8) <= uint32_t(index) || Load32(base, arr + 8) > 64)
      return 0;

    return uint32_t(int32_t(arr) + int32_t(Load32(base, arr + 12))) + 8 * uint32_t(index);
  }

  // Integer element (-1: invalid)
  int ArrayInt(uint8_t *base, uint32_t vm, int16_t slot, int index)
  {
    const uint32_t e = ArrayElem(base, vm, slot, index);

    if (!e)
      return -1;

    const uint32_t v = Load32(base, e), t = Load32(base, e + 4);

    if (t == 2)
      return int32_t(v);

    if (t == 1)
      return int(std::bit_cast<float>(v));

    return t == 0 ? 0 : -1; // nil: 0 / false
  }

  bool ArrayTrue(uint8_t *base, uint32_t vm, int16_t slot, int index)
  {
    const uint32_t e = ArrayElem(base, vm, slot, index);
    return e && Load32(base, e + 4) != 0 && Load32(base, e) != 0;
  }

  // Read numeric slot (int or float)
  float SlotNumber(uint8_t *base, uint32_t vm, int16_t slot)
  {
    const uint32_t types = Load32(base, vm + 0x10), values = Load32(base, vm + kVmValues);

    if (!types || !values)
      return 0;

    const uint32_t v = Load32(base, values + 4 * uint32_t(slot));
    return *GuestPtr(base, types + uint32_t(slot)) == 1 ? std::bit_cast<float>(v) : float(int32_t(v));
  }

  // Write numeric slot (int: type 2, float: type 1)
  void SetSlotNumber(uint8_t *base, uint32_t vm, int16_t slot, float value, bool as_float)
  {
    const uint32_t types = Load32(base, vm + 0x10), values = Load32(base, vm + kVmValues);

    if (!types || !values)
      return;

    Store32(base, values + 4 * uint32_t(slot), as_float ? std::bit_cast<uint32_t>(value) : uint32_t(int32_t(std::lround(value))));
    *GuestPtr(base, types + uint32_t(slot)) = as_float ? 1 : 2;
  }

  // Queue SDL tap for next screen input read
  bool OnTap(float x, float y)
  {
    if (MissionTap(x, y) || BallMenuTap(x, y) || MsgBoxTap(x, y) || NameEntryTap(x, y))
      return true;

    // Planet map: tap logo to open; ignore empty space
    if (planet::Tap(x, y))
      return true;

    std::lock_guard lock(g_mutex);
    const int64_t now = NowMs();
    bool screen = false;

    for (int s = 0; s < kScreens; ++s)
      screen = screen || now - g_last_read[s] < 500;

    if (g_job.kind != Kind::kNone && now - g_job.started > 3000)
    {
      REXLOG_INFO("[sst-touch] {}: the last tap's job was never finished (the screen stopped reading input): dropped", kScreenNames[g_job.screen]);
      g_job = Job{};
    }

    if (g_job.kind != Kind::kNone)
      return false;

    // Generic menu taps: navbar Back = B, elsewhere = A
    g_tap = {x, y, now, true};
    g_tap_generic = !screen;
    g_tap_pending.store(true, std::memory_order_release);
    return true;
  }

  int ScreenOf(uint8_t *base, uint32_t vm)
  {
    if (!vm)
      return -1;

    const uint32_t module = Load32(base, vm + kVmModule);
    const auto it = g_modules.find(module);

    if (it != g_modules.end())
      return it->second;

    return IsPauseMenuModule(module) ? kPause : -1;
  }

  // BeforeNative: track navbar visibility (true: handled)
  bool NavbarBeforeNative(PPCContext &ctx, uint8_t *base, uint32_t id, Pending &p, uint32_t args, uint32_t count)
  {
    if ((id == kNativeShow || id == kNativeHide || id == kNativePlay) && args && count >= 1)
    {
      const uint32_t obj = Load32(base, args);

      // Cutscene diagnostics: log show / hide / play per object and native every 3 s during matches
      if ((sst::cvars::touch_diagnostics.Get() || g_ball_hud_module.load(std::memory_order_relaxed)) && sst::input::InMatch() && ctx.r4.u32)
      {
        static std::mutex s_mutex;
        static std::unordered_map<uint64_t, int64_t> s_seen;
        static int s_logged = 0;
        const uint64_t key = (uint64_t(obj) << 16) | id;
        const int64_t now = NowMs();
        std::lock_guard lock(s_mutex);

        if (s_logged < 1500 && now - s_seen[key] > 3000)
        {
          s_seen[key] = now;
          ++s_logged;
          const uint32_t module = Load32(base, ctx.r4.u32 + kVmModule);
          REXLOG_INFO("[sst-scene] {} {:08X}{} (module {:08X} pc {:05X})", id == kNativeShow ? "show" : id == kNativeHide ? "hide"
                                                                                                                          : "play",
                      obj, id == kNativePlay && count >= 3 ? std::format(" {:08X}->{:08X}", Load32(base, args + 4), Load32(base, args + 8)) : std::string(), module, Load32(base, ctx.r4.u32 + 4) - module);
        }
      }

      // Character select: track player portrait highlights
      if (id == kNativePlay && count >= 3)
      {
        const uint32_t module = g_char_module.load(std::memory_order_relaxed), vm = ctx.r4.u32;
        const uint32_t from = Load32(base, args + 4), to = Load32(base, args + 8);

        if (module && vm && from == to && Load32(base, vm + kVmModule) == module)
        {
          const auto it = std::find(std::begin(kCharPortraits), std::end(kCharPortraits), obj);
          const auto label = std::find(std::begin(kCharHoverLabels), std::end(kCharHoverLabels), from);

          if (it != std::end(kCharPortraits) && (label != std::end(kCharHoverLabels) || from == kCharHoverLocked))
          {
            std::lock_guard lock(g_mutex);
            int player = label != std::end(kCharHoverLabels) ? int(label - std::begin(kCharHoverLabels)) : g_char_active; // Locked portrait: use active player

            for (int k = 0; k < 4 && player < 0; ++k) // Fallback: most recently changed highlight
            {
              int best = -1;

              for (int j = 0; j < 4; ++j)
              {
                if (g_char_hover[j] >= 0 && (best < 0 || g_char_change_ms[j] > g_char_change_ms[best]))
                  best = j;
              }

              player = best;
              break;
            }

            if (player >= 0)
            {
              const int portrait = int(it - std::begin(kCharPortraits));
              const int64_t now = NowMs();

              if (g_char_hover[player] != portrait)
                g_char_change_ms[player] = now;

              g_char_hover[player] = portrait;
              g_char_hover_ms[player] = now;
            }
          }
        }
      }

      if (obj == 0xF7C5D27Cu && (id == kNativeShow || id == kNativeHide))
      {
        if (g_ball_goal_hidden.exchange(id == kNativeHide) != (id == kNativeHide))
          REXLOG_INFO("[sst-touch] ball game: the GOAL / SCORE bar {}", id == kNativeHide ? "hidden (the timer goes up into its place)" : "shown");
      }

      if (obj == kNavbarBackText || obj == kNavbar || obj == kNavbarStrip)
      {
        std::lock_guard lock(g_mutex);
        bool &flag = obj == kNavbar ? g_navbar_shown : obj == kNavbarStrip ? g_strip_shown
                                                                           : g_back_shown;

        if (id == kNativeShow)
          flag = true;
        else if (id == kNativeHide)
          flag = false;
        else if (obj == kNavbar || obj == kNavbarStrip)
          flag = true; // Layout implies visible

        // Hide navbar in touch mode; replace Back with overlay button
        const bool hide = HideNavbar();
        p.hide_navbar = p.hide_navbar || (hide && (obj == kNavbar || obj == kNavbarStrip) && id != kNativeHide);
        touch::SetMenuBack(hide && g_navbar_shown && g_back_shown);
      }

      return true;
    }

    return false;
  }
}
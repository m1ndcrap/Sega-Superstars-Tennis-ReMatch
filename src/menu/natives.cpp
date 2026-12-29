// Script VM native hooks (sub_821DFBC0): custom group 0x53 and game native overrides.

#include "game/effects_reset.h"
#include "game/frame_rate.h"
#include "game/music_trace.h"
#include "input/controls.h"
#include "menu/achievements.h"
#include "menu/main_menu_quit.h"
#include "menu/settings_row.h"
#include "menu/video_settings.h"
#include "menu/menu_internal.h"
#include "menu/pause_patch.h"
#include "menu/planet_map.h"
#include "input/touch_controls.h"
#include "menu/restart.h"
#include "menu/touch_menus.h"
#include "menu/vs_screen.h"

#include "platform/cvars.h"
#include <rex/logging/log_category.h>
#include <rex/ppc/recompiled_code.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <atomic>
#include <chrono>
#include <vector>

extern "C" void __imp__sub_821DFBC0(PPCContext &__restrict, uint8_t *);
extern "C" void __imp__sub_8227C100(PPCContext &__restrict, uint8_t *);
extern "C" void __imp__sub_8227BC40(PPCContext &__restrict, uint8_t *);

SST_CVAR(bool, esrb_notice, true, "Boot intro: show the ESRB rating card, as on a North American console (the game shows it only when XGetGameRegion reports North America; the SDK reports all regions)");

namespace sst::menu
{
  static_assert(pause::kNativeResult == kResult && pause::kNativeEventHash == kPauseEvent && pause::kNativeBegin == kPauseBegin && pause::kNativeLabel == kPauseLabel && pause::kNativeValue == kPauseValue && pause::kNativeStep == kPauseStep);
  static_assert(pause::kNativeTouchNext == kPauseTouchNext && pause::kNativePageRow == kPausePageRow && pause::kNativePageTitle == kPageTitle);
  static_assert(settings_row::kNativeExtrasNext == kSettingsExtrasNext);
  static_assert(quit::kNativeDialogBegin == kQuitDialogBegin && quit::kNativeDialogEnd == kQuitDialogEnd && quit::kNativeQuit == kQuit && quit::kNativeEscape == kQuitEscape);

  namespace
  {
    constexpr uint32_t kNativePauseInput = 0x312;                                      // 3:18: pause menu input
    constexpr uint32_t kSceneAnimateKeys = 0x413;                                      // 4:19: animate keys (object, from, to, ...)
    constexpr uint32_t kOptionsCloseFrom = 0xDD6C3C34u, kOptionsCloseTo = 0xF5FDA6B0u; // Rows below OPTIONS on close
    constexpr uint32_t kRowRest = 0xF5FDA6B0u;                                         // Category row at rest (y 0)
    constexpr uint32_t kRowPushFrom = 0x4B206DA4u, kRowPushTo = 0xEBD48B4Cu;           // mainmenu table 10: push rows below MATCH / TOURNAMENT / GAMES

    std::mutex g_mutex;         // Guards state below
    uint32_t g_escape_seen = 0; // Last main menu EscapePresses() count
    uint32_t g_intro_presses = 0;
    std::chrono::steady_clock::time_point g_intro_timer{};
    bool g_quit_row_pushed = false; // QUIT pushed down by OPTIONS

    // Persist VIBRATION in sst_touch_layout.ini (phones) and the save (*(*(game + 112)) + 14024; natives 9:249 / 9:86).
    void KeepVibration(uint8_t *base, bool on)
    {
      const auto ok = [](uint32_t a)
      { return a >= 0x10000u && a < 0xFFFF0000u; };
      const uint32_t game = Load32(base, 0x82DB7F08u);
      const uint32_t holder = ok(game) ? Load32(base, game + 112) : 0;
      const uint32_t save = ok(holder) ? Load32(base, holder) : 0;

      if (ok(save))
        base[save + 14024] = on ? 1 : 0;

      sst::input::touch::SaveVibration(on);
    }

    // Detect new Esc presses on the main menu category list (level 1).
    bool QuitOnEscape(bool category_list)
    {
      sst::input::MainMenuFrame(category_list && !QuitDialogUp());
      const uint32_t presses = sst::input::EscapePresses();
      const bool ask = category_list && !QuitDialogUp() && presses != g_escape_seen;
      g_escape_seen = presses;

      if (ask)
        REXLOG_INFO("[sst-menu] Esc on the main menu: QUIT?");

      return ask;
    }

    // Skip intro on new Start / A press or elapsed timer (ms > 0).
    bool IntroSkip(int ms)
    {
      const uint32_t presses = sst::input::ConfirmPresses();

      if (presses != g_intro_presses)
      {
        g_intro_presses = presses;
        REXLOG_INFO("[sst-menu] intro: skipped");
        return true;
      }

      return ms > 0 && std::chrono::steady_clock::now() - g_intro_timer >= std::chrono::milliseconds(ms);
    }

    // Step through visible pause rows in visual order, wrapping within the given range.
    int PauseStep(int row, int dir, int first, int n)
    {
      std::vector<int> order;

      for (int r : pause::kVisualOrder)
      {
        if (r >= first && r < first + n && !pause::RowHidden(r))
          order.push_back(r);
      }

      for (int r = first; r < first + n; ++r) // Append unlisted rows
      {
        if (!pause::RowHidden(r) && std::find(order.begin(), order.end(), r) == order.end())
          order.push_back(r);
      }

      if (order.empty())
        return row;

      const auto it = std::find(order.begin(), order.end(), row);
      const int i = it == order.end() ? (dir > 0 ? -1 : 0) : int(it - order.begin());
      const int size = int(order.size());
      return order[((i + dir) % size + size) % size];
    }

    // Pause menu panel, title, scroll bar, rows and texts
    constexpr uint32_t kPauseUi[] = {0x26F7E3DD, 0x67D16D27, 0x8A139936, 0x8D0D485A, 0xF8A9F905, 0x29150F3E, 0x8DB964AC, 0x53560006, 0x689DE25C, 0x53560040, 0x33FF8B92, 0x8F98A65B, 0x28150F7C, 0x2408EA3F, 0x112267F4, 0xEACC3DFA, 0x53560013, 0x53560020, 0x53560021, 0x53560022, 0x53560023, 0x53560024, 0x53560025, 0x53560026, 0x53560030, 0x53560031, 0x53560032, 0x53560033, 0x53560034, 0x53560035, 0x53560036};

    // Touch pause fade levels: 0 all shown, 1 rows / cursor / scroll bar hidden, 2 all hidden. Save and restore alpha once.
    constexpr uint32_t kPauseFrameUi[] = {0x26F7E3DD, 0x689DE25C}; // Panel and title

    // Touch: hide category highlight, bar and arrow until first tap, list close or cursor movement.
    int64_t g_main_list_ms = 0; // Last category list frame native

    int64_t NowMsNatives()
    {
      return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    void MainMenuTouchCursor(PPCContext &ctx, uint8_t *base, uint32_t vm, bool category_list)
    {
      constexpr uint32_t kCursorBar = 0x67B9D635, kCursorArrow = 0xE516A484;
      static bool s_on = false;
      static uint32_t s_row = 0, s_highlight = 0;
      static int s_alpha[4] = {};
      uint32_t row = 0, highlight = 0;
      const bool want = category_list && touch_menus::MainMenuHideCursor(base, vm, row, highlight);

      if (s_on && (!want || row != s_row))
      {
        const uint32_t objects[4] = {s_row, s_highlight, kCursorBar, kCursorArrow};

        for (int i = 0; i < 4; ++i)
        {
          if (s_alpha[i] >= 0)
            controls::SetObjectAlpha(ctx, base, objects[i], uint32_t(s_alpha[i]));
        }

        s_on = false;
        REXLOG_INFO("[sst-menu] main menu: the cursor's highlight shown");
      }

      if (!want)
        return;

      const uint32_t objects[4] = {row, highlight, kCursorBar, kCursorArrow};

      if (!s_on)
      {
        for (int i = 0; i < 4; ++i)
          s_alpha[i] = controls::ObjectAlpha(ctx, base, objects[i]);

        s_on = true;
        s_row = row;
        s_highlight = highlight;
        REXLOG_INFO("[sst-menu] main menu (touch): no highlight until a tap (row {:08X}: alphas {} / {} / {} / {})", row, s_alpha[0], s_alpha[1], s_alpha[2], s_alpha[3]);
      }

      controls::SetObjectAlpha(ctx, base, row, 0xFF);

      for (int i = 1; i < 4; ++i)
        controls::SetObjectAlpha(ctx, base, objects[i], 0);
    }

    void PauseTouchFade(PPCContext &ctx, uint8_t *base)
    {
      static int s_level = 0;

      // Use actual help panel visibility, not the longer-lived page flag.
      bool help_pause = false;
      const bool up = sst::input::InMatch() && sst::input::touch::TouchHelpUp(&help_pause) && help_pause;
      const int want = up && sst::input::touch::LayoutEditing() ? 2 : up ? 1
                                                                         : 0;

      static const std::vector<uint32_t> rows = []
      {
        std::vector<uint32_t> r;

        for (uint32_t h : kPauseUi)
        {
          if (std::find(std::begin(kPauseFrameUi), std::end(kPauseFrameUi), h) == std::end(kPauseFrameUi))
            r.push_back(h);
        }

        return r;
      }();

      if (want == s_level)
      {
        // Keep alpha at 0 despite script animations.
        if (s_level >= 1)
          controls::KeepFaded(ctx, base, rows.data(), rows.size());

        if (s_level == 2)
          controls::KeepFaded(ctx, base, kPauseFrameUi, std::size(kPauseFrameUi));

        return;
      }

      // Hide rows first; restore them last.
      if (want > s_level)
      {
        if (s_level < 1)
          controls::FadeObjects(ctx, base, rows.data(), rows.size(), true);

        if (want == 2)
          controls::FadeObjects(ctx, base, kPauseFrameUi, std::size(kPauseFrameUi), true);
      }
      else
      {
        if (s_level == 2)
          controls::FadeObjects(ctx, base, kPauseFrameUi, std::size(kPauseFrameUi), false);

        if (want < 1)
          controls::FadeObjects(ctx, base, rows.data(), rows.size(), false);
      }

      REXLOG_INFO("[sst-menu] pause menu under TOUCH CONTROLS: {}", want == 2 ? "hidden (layout editor)" : want == 1 ? "rows hidden (panel up)"
                                                                                                                     : "all back");
      s_level = want;
    }

    std::atomic<bool> g_quick_play{false}; // Send QUICK PLAY on the next main menu input read

    // Custom non-page natives
    void HandleOwnNative(const NativeCall &call, uint32_t index, uint32_t id)
    {
      std::lock_guard lock(g_mutex);

      switch (index)
      {
      case kQuitDialogBegin:

      case kQuitDialogEnd:
        SetQuitDialogUp(index == kQuitDialogBegin);
        sst::input::SetDialogUp(index == kQuitDialogBegin);
        call.ReturnInt(0);
        break;

      case kQuit:
        REXLOG_INFO("[sst-menu] QUIT confirmed: closing the game");
        call.ReturnInt(0);
        RequestQuit();

        // Force exit after logging; script-thread shutdown may stall.
        ExitSoon(1000);
        break;

      case kQuitEscape:
        call.ReturnInt(QuitOnEscape(call.Int(0) == 1));
        break;

      case kIntroBegin:
        g_intro_presses = sst::input::ConfirmPresses();
        g_intro_timer = std::chrono::steady_clock::now();
        call.ReturnInt(0);
        break;

      case kIntroTimer:
        g_intro_timer = std::chrono::steady_clock::now();
        call.ReturnInt(0);
        break;

      case kIntroSkip:
        call.ReturnInt(IntroSkip(call.Int(0)));
        break;

      case kPauseStep:
        call.ReturnInt(PauseStep(call.Int(0), call.Int(1) < 0 ? -1 : 1, call.Int(2), call.Int(3)));
        break;

      case kPauseTouchNext:
        page::OpenTouchControlsNext();
        call.ReturnInt(0);
        break;

      case kPausePageRow:
        call.ReturnInt(page::TouchControlsUp() ? pause::kControlsRow : pause::kVideoRow);
        break;

      case kSettingsExtrasNext:
        page::OpenExtrasNext();
        call.ReturnInt(0);
        break;

      case kMainStepUp:
      case kMainStepDown:
      {
        // Script still handles wrapping and Xbox LIVE skip.
        const int cat = call.Int(0), n = int(std::size(quit::kVisualOrder));
        int pos = 0;

        for (int i = 0; i < n; ++i)
        {
          if (quit::kVisualOrder[i] == cat)
            pos = i;
        }

        pos = (pos + (index == kMainStepDown ? 1 : n - 1)) % n;
        call.ReturnInt(quit::kVisualOrder[pos]);
        break;
      }

      case kQuickPlay:
        if (QuickPlayRow())
        {
          g_quick_play.store(true, std::memory_order_release);
          REXLOG_INFO("[sst-menu] QUICK PLAY chosen: sending the quick play event");
        }

        call.ReturnInt(QuickPlayRow() ? 1 : 0);
        break;

      default:
        REXLOG_WARN("[sst-menu] unknown native {:04X}", id);
        call.Return(0, kNil);
        break;
      }
    }

    // Play queued page animations
    void PlayAnims(PPCContext &ctx, uint8_t *base)
    {
      for (const page::Anim &a : page::TakeAnims())
      {
        if (a.key == page::kAnimShow || a.key == page::kAnimHide)
        {
          controls::SceneShow(ctx, base, a.object, a.key == page::kAnimShow);
          continue;
        }

        const uint32_t values[4] = {a.object, a.key, a.key, 0};
        const uint8_t types[4] = {kHash, kHash, kHash, kInt};
        controls::SceneCall(ctx, base, sub_82282AA0, values, types, 4);
      }
    }

    // Pause script check (r4: VM, +8: module)
    bool FromPauseMenu(PPCContext &ctx, uint8_t *base)
    {
      return ctx.r4.u32 && IsPauseMenuModule(Load32(base, ctx.r4.u32 + 8));
    }

    // Pause input (3:18): Esc acts as Back while the menu is up.
    void PauseMenuInput(PPCContext &ctx, uint8_t *base)
    {
      if (FromPauseMenu(ctx, base))
        sst::input::PauseMenuFrame();
    }

    // Restore QUIT from its pushed position when OPTIONS closes.
    void FixQuitRowAnimation(uint8_t *base, uint32_t values, uint32_t vm)
    {
      if (Load32(base, values) != quit::kRow)
        return;

      // Phones: keep QUICK PLAY at rest when categories 2-5 open below it.
      if (QuickPlayRow())
      {
        const uint32_t slots = vm ? Load32(base, vm + 0xC) : 0;
        const int cat = slots ? int32_t(Load32(base, slots + 4 * 13)) : -1;

        const uint32_t from = Load32(base, values + 4), to = Load32(base, values + 8);
        const bool push = (from == kRowPushFrom && to == kRowPushTo) || from == kOptionsCloseFrom || from == quit::kOptionsFrom || from == quit::kOptionsTo;

        if (cat >= 2 && cat <= 5 && push)
        {
          Store32(base, values + 4, kRowRest);
          Store32(base, values + 8, kRowRest);
        }

        return;
      }

      const uint32_t from = Load32(base, values + 4), to = Load32(base, values + 8);
      const bool pushed = g_quit_row_pushed;
      g_quit_row_pushed = to == quit::kOptionsTo;

      if (pushed && from == kOptionsCloseFrom && to == kOptionsCloseTo)
      {
        Store32(base, values + 4, quit::kOptionsTo);
        Store32(base, values + 8, quit::kOptionsFrom);
      }
    }
  }
}

using namespace sst::menu;

// Script VM native ID in r5 (group << 8 | index)
extern "C" REX_FUNC(sub_821DFBC0)
{
  const uint32_t id = ctx.r5.u32 & 0xFFFF;
  sst::frame_rate::NoteScriptNative(); // Track script timing for FPS LIMIT

  if ((id >> 8) == sst::ach::kNativeGroup)
  {
    sst::ach::HandleNative(ctx, base, id);
    return;
  }

  if (sst::ach::OverrideNative(ctx, base, id))
    return;

  if ((id >> 8) == kNativeGroup)
  {
    const NativeCall call(ctx, base);

    if (!page::HandleNative(ctx, call, id & 0xFF))
      HandleOwnNative(call, id & 0xFF, id);

    ctx.r3.u32 = call.out;
    PlayAnims(ctx, base);

    // Dim RESOLUTION values exceeding monitor size.
    if ((id & 0xFF) == kPageFrame || (id & 0xFF) == kPauseEvent || (id & 0xFF) == kEvent)
      page::UpdateDims(ctx, base);

    // Hide pause rows during TOUCH CONTROLS, all UI during layout editing.
    if ((id & 0xFF) == kPauseEvent)
      PauseTouchFade(ctx, base);

    // Hide touch highlight until first tap.
    if ((id & 0xFF) == kQuitEscape)
    {
      MainMenuTouchCursor(ctx, base, ctx.r4.u32, call.Int(0) == 1);
      g_main_list_ms = NowMsNatives();

      if (video::kPhone)
        touch_menus::MainMenuCursorSample(ctx, base, ctx.r4.u32, call.Int(0));
    }

    return;
  }

  // Handle touch input and navbar before controls overrides.
  const touch_menus::Pending touch_call = touch_menus::BeforeNative(ctx, base, id);

  if (controls::OnNative(ctx, base, id))
  {
    touch_menus::AfterNative(ctx, base, touch_call); // Preserve CONTROLS page taps
    return;
  }

  if (id == kNativePauseInput && sst::input::InMatch())
  {
    PauseMenuInput(ctx, base);
    PauseTouchFade(ctx, base); // Restore rows after the touch page closes
  }

  if (id == kSceneAnimateKeys && ctx.r10.u32 >= 3 && ctx.r10.u32 <= 8 && ctx.r8.u32)
    FixQuitRowAnimation(base, ctx.r8.u32, ctx.r4.u32);

  // Hide the pause scroll bar outside VIDEO.
  const vs::Pending vs_call = vs::BeforeNative(ctx, base, id);
  const bool from_pause = sst::input::InMatch() && FromPauseMenu(ctx, base);
  const bool pause_menu = from_pause && !page::ScrollBarShown();

  if (from_pause)
  {
    sst::input::PauseMenuNative(id); // Track pause visibility for touch pad

    // Restore pad at CONTINUE closing animation (4:10), before the 0.5 s wait.
    if (id == 0x40A && ctx.r10.u32 >= 3 && ctx.r8.u32 && Load32(base, ctx.r8.u32) == 0x26F7E3DDu && Load32(base, ctx.r8.u32 + 4) == 0x58FCC9F2u && Load32(base, ctx.r8.u32 + 8) == 0x3E3460A8u)
      sst::input::PauseMenuClosing();

    // Reset effects on RETRY / QUIT fade-out (effects_reset.cpp).
    if (id == 0x40A && ctx.r10.u32 >= 3 && ctx.r8.u32 && Load32(base, ctx.r8.u32) == 0xE93E1BB3u && Load32(base, ctx.r8.u32 + 4) == 0x7D1E2FE1u && Load32(base, ctx.r8.u32 + 8) == 0x0C128FB7u)
      sst::game::effects::Reset(true, "the pause menu's RETRY / QUIT");

    // Mission RETRY (02942): reset effects before how-to-play pages.
    if (id == 0x40A && ctx.r10.u32 >= 3 && ctx.r8.u32 && Load32(base, ctx.r8.u32) == 0xB4C101D3u && Load32(base, ctx.r8.u32 + 4) == 0xFBC94A42u && Load32(base, ctx.r8.u32 + 8) == 0xFBC94A42u)
      sst::game::effects::Reset(true, "the pause menu's RETRY");
  }

  const uint64_t r6 = ctx.r6.u64, r7 = ctx.r7.u64; // Save volatile scene native context for SceneShow

  const uint32_t result_at = ctx.r3.u32, args_at = ctx.r8.u32, arg_count = ctx.r10.u32, vm_at = ctx.r4.u32;

  if ((id >> 8) == 7) // Trace music natives (music_trace.cpp)
    sst::game::music::OnNative(base, id, vm_at, args_at, ctx.r9.u32, arg_count);

  __imp__sub_821DFBC0(ctx, base);

  if (id == 0x701)
    touch_menus::SoundPlayed(base, vm_at);

  // Hide main menu highlight before the first category list frame.
  if (vm_at && NowMsNatives() - g_main_list_ms > 150 && touch_menus::IsMainMenuVm(base, vm_at))
    MainMenuTouchCursor(ctx, base, vm_at, true);

  if (id == 0x993 && args_at && arg_count >= 1 && result_at)
    touch_menus::VibrationRead(base, Load32(base, args_at), result_at);

  // Persist VIBRATION writes (9:146 player 0, 9:86) at save +14024; return saved value on 9:249.
  if (id == 0x992 && args_at && arg_count >= 2 && Load32(base, args_at) == 0)
    KeepVibration(base, Load32(base, args_at + 4) != 0);

  if (id == 0x956 && args_at && arg_count >= 1)
    KeepVibration(base, Load32(base, args_at) != 0);

  if (id == 0x9F9 && result_at)
  {
    if (const int kept = sst::input::touch::SavedVibration(); kept >= 0)
    {
      Store32(base, result_at, uint32_t(kept));
      KeepVibration(base, kept != 0);
    }
  }

  // Planet Superstar: track map logos and camera points via object lookup (14:4).
  if (id == 0xE04 && result_at && args_at && arg_count >= 2 && vm_at)
    planet::ObjectFound(Load32(base, vm_at + 8), Load32(base, args_at + 4), Load32(base, result_at));

  // Return QUICK PLAY event once on main menu input (3:6).
  if (id == 0x306 && result_at && args_at && arg_count >= 1 && Load32(base, args_at) == 0x7074624C && g_quick_play.exchange(false, std::memory_order_acq_rel))
    Store32(base, result_at, quit::kQuickPlayEvent);

  // Phones: 11:21 controls SAVE / LOAD visibility (row 2E3929EE); EXTRAS replaces it when enabled. Autosave remains on.
  if constexpr (video::kPhone)
  {
    if (id == 0xB15 && result_at)
      Store32(base, result_at, sst::cvars::extras_menu.Get() && sst::cvars::graphics_menu.Get() ? 1 : 0);
  }

  vs::AfterNative(base, vs_call);
  touch_menus::AfterNative(ctx, base, touch_call);

  // Hide navbar after layout when touch Back replaces it.
  if (touch_call.hide_navbar)
  {
    ctx.r6.u64 = r6;
    ctx.r7.u64 = r7;
    controls::SceneShow(ctx, base, 0x9B018888, false);
    ctx.r6.u64 = r6;
    ctx.r7.u64 = r7;
    controls::SceneShow(ctx, base, 0x91B6EFF4, false); // Navbar strip
  }
  else if (touch_call.show_navbar)
  {
    for (auto [bit, obj] : {std::pair{1, 0x9B018888u}, std::pair{2, 0x91B6EFF4u}})
    {
      if (touch_call.show_navbar & bit)
      {
        ctx.r6.u64 = r6;
        ctx.r7.u64 = r7;
        controls::SceneShow(ctx, base, obj, true);
      }
    }
  }

  if (pause_menu && !page::ScrollBarShown())
  {
    ctx.r6.u64 = r6;
    ctx.r7.u64 = r7;
    controls::SceneShow(ctx, base, pause::kScrollGroup, false);

    // Move scroll bar off-screen using hidden key.
    const uint32_t values[4] = {pause::kScrollGroup, pause::kScrollHide, pause::kScrollHide, 0};
    const uint8_t types[4] = {kHash, kHash, kHash, kInt};
    controls::SceneCall(ctx, base, sub_82282AA0, values, types, 4);
  }
}

// Scale projected object x (-1..1, sub_82214BD8) by aspect / (16/9) to align 3D markers on wide screens.
extern "C" REX_FUNC(sub_8227C100)
{
  const uint32_t out = ctx.r3.u32;
  __imp__sub_8227C100(ctx, base);

  const float aspect = sst::menu::CameraAspect();

  if (sst::menu::video::Boot().four_three || aspect <= 16.0f / 9.0f + 0.01f || sst::menu::Load32(base, out + 4) != 1) // 1: float
    return;

  const float x = std::bit_cast<float>(sst::menu::Load32(base, out));
  sst::menu::Store32(base, out, std::bit_cast<uint32_t>(x * aspect / (16.0f / 9.0f)));
}

// Scale Virtua Squad aim x (player +0x190, -1..1) about screen centre for widescreen crosshairs; y (9:33) unchanged.
extern "C" REX_FUNC(sub_8227BC40)
{
  const uint32_t out = ctx.r3.u32;
  __imp__sub_8227BC40(ctx, base);

  const float aspect = sst::menu::CameraAspect();
  const uint32_t width = sst::menu::Load32(base, 0x825F0540); // 4:20 width

  if (sst::menu::video::Boot().four_three || aspect <= 16.0f / 9.0f + 0.01f || sst::menu::Load32(base, out + 4) != 2 || width < 320 || width > 16384) // 2: int
    return;

  const float half = 0.5f * float(width);
  const float x = float(int32_t(sst::menu::Load32(base, out)));
  sst::menu::Store32(base, out, uint32_t(int32_t(std::lround(half + (x - half) * aspect / (16.0f / 9.0f)))));
}

extern "C" REX_FUNC(sub_82280E18)
{
  const uint32_t flag = sst::cvars::esrb_notice.Get() ? 1u : uint32_t(*sst::menu::GuestPtr(base, 0x82DB7F2E));
  sst::menu::Store32(base, ctx.r3.u32, flag);
  sst::menu::Store32(base, ctx.r3.u32 + 4, 2); // int
}
// Touch menus: SumoTool layout coordinates normalized to 1280 x 720; moving positions read live.

#include "debug/thread_dump.h"
#include "menu/touch_menus.h"
#include "menu/touch/touch_menus_internal.h"

#include "input/controls.h"
#include "input/touch_controls.h"
#include "menu/menu_internal.h"
#include "menu/main_menu_quit.h"
#include "menu/pause_patch.h"
#include "menu/planet_map.h"
#include "menu/port_text.h"
#include "menu/video_settings.h"

#include "platform/cvars.h"
#include <rex/hid/pad.h>
#include <rex/logging/log_category.h>

#include <algorithm>
#include <array>
#include <set>
#include <atomic>
#include <bit>
#include <chrono>
#include <initializer_list>
#include <cmath>
#include <deque>
#include <mutex>
#include <unordered_map>
#include <vector>

#include <format>

SST_CVAR_DECLARE(bool, touch_menus);

SST_CVAR(bool, touch_trace_unknown, true, "Touch menus diagnostics: log every script that starts, and the input reads (and their answers) of scripts the touch menus don't know yet (to add touch to them)");
SST_CVAR(bool, touch_diagnostics, false, "Touch controls: log what was used to find the menus' items and the match cutscenes (scene shows / hides, script globals, input reads, cameras, SUPERSTAR presses)");
SST_CVAR(int32_t, touch_ball_countdown_ms, 3500, "Touch controls, ball games: the pad stays hidden this long after the how-to-play pages close (the 3-2-1 countdown)");
SST_CVAR(bool, touch_hide_navbar, true, "Touch controls: hide the menus' blue button bar while touch is in use (no controller); a Back button is drawn instead");

namespace sst::menu::touch_menus
{
  using namespace detail;

  namespace detail
  {
    constexpr uint32_t kSettingsScript = 0x10701090; // options_settings: SETTINGS list
    constexpr uint32_t kPageScript = 0x4B585196;     // VIDEO / GENERAL / KEY BINDINGS (3:6 each frame)
    constexpr uint32_t kLoadingScript = 0xD052E6D9;  // loadingscreen: VS screen, navbar visible
    // Planet Superstar: keep navbar visible during the map loading animation.
    constexpr uint32_t kPlanetScript = 0x394ED102, kPlanetLoadingAnim = 0xBAB5C494;

    // msgbox (2804A635): options slot 7, cursor 9 (wrap); layouts in msgbox.dat.
    constexpr uint32_t kMsgBoxScript = 0x2804A635;

    // ballgamehuds (8A7D60F5), stadium global 8F3E14CE: 0 Curien Mansion, 1 Advanced Arena, 2 Space Port, 3 Spring Valley, 4 After Burner, 5 Virtua Squad, 6 Sonic, 7 Jet Set Radio. Hide pad during instructions (3:18 at 042B6) and countdown.
    constexpr uint32_t kBallHudScript = 0x8A7D60F5, kBallStadiumGlobal = 0x8F3E14CE;
    // Tournament STAGE / SCORE / RANK (1F4FCE03): CONTINUE sends A on 3:18 at 010D7.
    constexpr uint32_t kTourStagesScript = 0x1F4FCE03;

    // nameentry (2EDF05C6): 10 x 6 grid in 43A52550 / 9136D29F; rows 0-3 keys, 4 abc / SPACE / DELETE, 5 OK. Cursor slot 4; tap moves and selects.
    constexpr uint32_t kNameScript = 0x2EDF05C6;

    // Settings pages (3:6): AUDIO cursor 2, rows 13; SAVE / LOAD cursor 3; CONTROLLER types A-D and HI-SCORES pages use left / right.
    constexpr uint32_t kAudioScript = 0x67ECEEC0, kSaveLoadScript = 0xECCE342A, kControllerScript = 0x5ABCAE69, kHiscoresScript = 0xCFEB5C3B;

    // mainhud and score card fade Y read (BeforeNative)
    constexpr uint32_t kMainHudScript = 0x2AF836AB, kNativeScreenY = 0x903, kHudFadeScreenY = 0x464B;
    constexpr int kHudLayoutHeight = 720;
    // Highlighted row copies (yellow bar and label)
    constexpr uint32_t kMainHighlights[kMainCategoryCount] = {0xD64BBC0A, 0xF3CAEAAC, 0x87A820DC, 0x3130A799, 0x028A51FF, 0xEFFEC6CD, 0x51554902};

    // RECORDS (92CC7DA7): position slot 0 (0-76), CAREER slot 1. ACHIEVEMENTS (DB57BE7A): position 2, range 1. Scrollbar EAD84AE2 / 8FC4C747, x 0.091, y 0.246-0.789; move one row past target then send event.
    constexpr uint32_t kRecordsScript = 0x92CC7DA7, kAchievementsScript = 0xDB57BE7A;
  }

  bool HideNavbar()
  {
    // Keep the progress / tips bar visible during loading.
    return touch::Supported() && Enabled() && sst::cvars::touch_hide_navbar.Get() && NowMs() - g_loading_ms.load(std::memory_order_relaxed) > 500;
  }

  bool IsMainMenuVm(uint8_t *base, uint32_t vm)
  {
    const uint32_t module = g_main_module.load(std::memory_order_relaxed);
    return module && vm && Load32(base, vm + 8) == module && !g_main_touched.load(std::memory_order_relaxed) && Slot(base, vm, kMainLevel) == 0;
  }

  bool MainMenuHideCursor(uint8_t *base, uint32_t vm, uint32_t &row, uint32_t &highlight)
  {
    if (g_main_touched.load(std::memory_order_relaxed) || !vm || !touch::Active())
      return false;

    const int category = Slot(base, vm, kMainCategory);

    if (category < 0 || category >= kMainCategoryCount)
      return false;

    row = kMainCategories[category].row;
    highlight = kMainHighlights[category];
    return true;
  }

  void MainMenuCursorSample(PPCContext &ctx, uint8_t *base, uint32_t vm, int level)
  {
    // The list and an opened row are asked about in turn: one record each
    struct Watch
    {
      int category = -1, frames = 0;
      float lo[6], hi[6];
    };
    static int s_logged = 0;
    static Watch s_watch[4];

    if (s_logged >= 60 || !vm)
      return;

    const int category = Slot(base, vm, kMainCategory);

    if (category < 0 || category >= kMainCategoryCount)
      return;

    Watch &w = s_watch[std::clamp(level, 0, 3)];

    if (category != w.category)
    {
      w.category = category;
      w.frames = 0;
      return;
    }

    // From half a second after the change, for two seconds
    if (++w.frames < 30 || w.frames > 150)
      return;

    const uint32_t objects[6] = {kMainMenuBall, 0xE516A484u, 0x67B9D635u, kMainCategories[category].parent, kMainCategories[category].row, kMainHighlights[category]};
    float x[6] = {}, y[6] = {};

    for (int i = 0; i < 6; ++i)
    {
      if (!ObjectXY(ctx, base, objects[i], x[i], y[i]))
        y[i] = -9.0f;

      w.lo[i] = w.frames == 30 ? y[i] : std::min(w.lo[i], y[i]);
      w.hi[i] = w.frames == 30 ? y[i] : std::max(w.hi[i], y[i]);
    }

    if (w.frames != 150)
      return;

    ++s_logged;
    REXLOG_INFO("[sst-menu] cursor on category {} (level {}), y over two seconds: ball {:.4f} to {:.4f}, arrow {:.4f} to {:.4f}, bar {:.4f} to {:.4f}, row's group {:.4f} to {:.4f}, row {:.4f} to {:.4f}, highlight {:.4f} to {:.4f}",
                category, level, w.lo[0], w.hi[0], w.lo[1], w.hi[1], w.lo[2], w.hi[2], w.lo[3], w.hi[3], w.lo[4], w.hi[4], w.lo[5], w.hi[5]);
  }

  void Install()
  {
    if (touch::Supported())
    {
      touch::SetTapHandler(OnTap);
      touch::SetSwipeHandler(OnSwipe);
      touch::SetScrollHandler(OnScrollBar);
      touch::SetSliderHandler(OnSlider);
      touch::SetPanHandler(planet::Pan);
    }
  }

  void OnScriptStarted(uint8_t *base, uint32_t front_end, uint32_t script)
  {
    // Show TOUCH SCREEN until another script starts.
    g_title_text_up.store(script == kStartScreenScript, std::memory_order_relaxed);
    g_last_script.store(script, std::memory_order_relaxed);

    // Move Back below titles or banners; tournament ladder (7BC4731A) uses bottom left.
    if (touch::Supported() && script != kMsgBoxScript && script != 0xDDD7D9B8 && script != 0x35F5A32B)
      touch::SetMenuBackY(script == 0x7BC4731A ? 0.875f : script == kMissionScript || script == kBallMenuScript ? 0.205f
                                                      : script == kCharSelectScript                             ? 0.245f
                                                                                                                : -1.0f);

    // Hide Back on the main menu, including profile / autosave overlays.
    if (touch::Supported() && script != kMsgBoxScript && script != 0xDDD7D9B8 && script != 0x35F5A32B && script != 0xDAFA80FC)
      touch::SetMainMenuUp(script == kMainMenuScript);

    if (sst::cvars::touch_trace_unknown.Get())
    {
      const uint32_t node = FindScriptNode(base, front_end, script);
      REXLOG_INFO("[sst-touch] script {:08X} started (module {:08X})", script, node ? Load32(base, node + kNodeModule) : 0);
    }

    if (script == kMainMenuScript && touch::Supported())
    {
      const uint32_t node = FindScriptNode(base, front_end, script);
      g_main_module.store(node ? Load32(base, node + kNodeModule) : 0, std::memory_order_relaxed);
    }

    if (script == kMainHudScript && (video::kPhone || touch::Supported()))
    {
      const uint32_t node = FindScriptNode(base, front_end, script);
      g_hud_module.store(node ? Load32(base, node + kNodeModule) : 0, std::memory_order_relaxed);
      g_hud_doubles = -1;
      touch::SetSuperstarReady(false); // Start with an empty meter

      // Hide the pad from HUD startup through the court intro.
      touch::SetCutscene(true, false);
    }

    // Remove the stage list CONTINUE after its 350 ms fade and a new script starts.
    if (const int64_t t = g_tour_tap_ms.load(std::memory_order_relaxed); script != kTourStagesScript && t && NowMs() - t > 400 && NowMs() - t < 5000)
      touch::ResultsButtonsDrop(); // Clear any held button after its fade

    if (script == kTourStagesScript && video::kPhone)
    {
      const uint32_t node = FindScriptNode(base, front_end, script);
      g_tour_stages_module.store(node ? Load32(base, node + kNodeModule) : 0, std::memory_order_relaxed);
      g_tour_tap_ms.store(0, std::memory_order_relaxed);
      g_tour_unfade.store(true, std::memory_order_relaxed);
    }

    if (script == kBallHudScript && touch::Supported())
    {
      const uint32_t node = FindScriptNode(base, front_end, script);
      g_ball_hud_module.store(node ? Load32(base, node + kNodeModule) : 0, std::memory_order_relaxed);
      g_ball_intro_ms = 0;
      g_ball_start_ms = NowMs();

      // Keep g_ball_goal_hidden: the HUD may already have hidden the bar.
      g_ball_time_ran = false;
      g_ball_time_ms = 0;
      g_ball_emerald_ms = 0;
      g_ball_emerald_box_ms = 0;
      g_jsr_tag_ms = 0;
      g_jsr_bonus_ms = 0;
      uint32_t stadium = 0, type = 0;
      const bool found = ScriptGlobal(base, kBallStadiumGlobal, stadium, type);
      g_ball_stadium = found ? int(stadium) : 8;
      touch::SetBallGame(found ? int(stadium) : 8);
      REXLOG_INFO("[sst-touch] ball game: stadium {} ({})", found ? int(stadium) : -1, found ? "8F3E14CE" : "global not found");
    }
    else if (touch::Supported() && (script == kMainMenuScript || script == kCharSelectScript || script == kBallMenuScript || script == kMissionScript || script == kResultsScript))
    {
      g_ball_hud_module.store(0, std::memory_order_relaxed);
      g_ball_stadium = -1;
      touch::SetBallGame(-1);

      // Preserve HUD state on retry; reset for a new game.
      if (script != kResultsScript)
        g_ball_goal_hidden = false;
    }

    // RECORDS / ACHIEVEMENTS: track modules after script redirection.
    if ((script == kRecordsScript || script == kAchievementsScript) && touch::Supported())
    {
      const uint32_t node = FindScriptNode(base, front_end, script);
      (script == kRecordsScript ? g_records_module : g_ach_module).store(node ? Load32(base, node + kNodeModule) : 0, std::memory_order_relaxed);
      g_list_target = -1;
    }

    if (script == kMainMenuScript)
      g_main_touched = false;

    if (script == kNameScript && touch::Supported())
    {
      const uint32_t node = FindScriptNode(base, front_end, script);
      g_name_module.store(node ? Load32(base, node + kNodeModule) : 0, std::memory_order_relaxed);
      g_name_target = -1;
    }

    if (script == kMsgBoxScript && touch::Supported())
    {
      const uint32_t node = FindScriptNode(base, front_end, script);
      g_msgbox_module.store(node ? Load32(base, node + kNodeModule) : 0, std::memory_order_relaxed);
    }

    if (script == kBallMenuScript && touch::Supported())
    {
      const uint32_t node = FindScriptNode(base, front_end, script);
      g_ball_menu_module.store(node ? Load32(base, node + kNodeModule) : 0, std::memory_order_relaxed);
      g_ball_menu_target = -1;
    }

    if (script == kMissionScript && touch::Supported())
    {
      const uint32_t node = FindScriptNode(base, front_end, script);
      g_mission_module.store(node ? Load32(base, node + kNodeModule) : 0, std::memory_order_relaxed);
      g_mission_target = -1;
    }

    if (script == kPlanetScript && touch::Supported())
    {
      const uint32_t node = FindScriptNode(base, front_end, script);
      g_planet_module.store(node ? Load32(base, node + kNodeModule) : 0, std::memory_order_relaxed);
      g_planet_loading.store(true, std::memory_order_relaxed);
      planet::ScriptStarted(g_planet_module.load(std::memory_order_relaxed));
      g_loading_ms.store(NowMs(), std::memory_order_relaxed);
    }

    if (script == kLoadingScript && touch::Supported())
    {
      const uint32_t node = FindScriptNode(base, front_end, script);
      g_loading_module.store(node ? Load32(base, node + kNodeModule) : 0, std::memory_order_relaxed);
    }

    const int screen = script == kMainMenuScript ? kMainMenu : script == kCharSelectScript                                                                                              ? kCharSelect
                                                           : script == kPosSelectScript                                                                                                 ? kPosSelect
                                                           : script == kResultsScript || script == kScoreRetryScript || script == kMissionResultsScript || script == kScoreAttackScript ? kResults
                                                           : script == kSettingsScript                                                                                                  ? kSettings
                                                           : script == kPageScript                                                                                                      ? kPage
                                                           : script == kAudioScript                                                                                                     ? kAudio
                                                           : script == kSaveLoadScript                                                                                                  ? kSaveLoad
                                                           : script == kControllerScript                                                                                                ? kController
                                                           : script == kHiscoresScript                                                                                                  ? kHiscores
                                                                                                                                                                                        : -1;

    if (screen < 0 || !touch::Supported())
      return;

    const uint32_t node = FindScriptNode(base, front_end, script);
    const uint32_t module = node ? Load32(base, node + kNodeModule) : 0;

    if (!module)
      return;

    std::lock_guard lock(g_mutex);

    if (g_modules.emplace(module, screen).second)
      REXLOG_INFO("[sst-touch] {} module {:08X}", kScreenNames[screen], module);

    if (g_job.screen == screen)
      g_job = Job{}; // Screen restarted

    if (screen == kResults)
    {
      g_res_phase = 0;
      g_res_held = false;
      g_res_event = 0;

      // Phones: hide original results rows (97A4C027) and reset touch buttons on startup.
      g_res_buttons = ResButtons{};
      touch::ResultsButtonsUnfade();

      if (video::kPhone && (script == kResultsScript || script == kMissionResultsScript || script == kScoreRetryScript || script == kScoreAttackScript))
      {
        g_res_hide.store(script == kMissionResultsScript || script == kScoreRetryScript ? 4 : 3, std::memory_order_relaxed);
        g_res_hide_dialog.store(true, std::memory_order_relaxed);
        g_res_hide_ms.store(NowMs() + 60000, std::memory_order_relaxed);
      }

      // Clear stale results modules sharing the reused address.
      for (std::atomic<uint32_t> *m : {&g_score_retry_module, &g_score_attack_module, &g_mission_results_module, &g_res_module})
      {
        uint32_t was = module;
        m->compare_exchange_strong(was, 0, std::memory_order_relaxed);
      }

      if (script == kScoreRetryScript)
        g_score_retry_module.store(module, std::memory_order_relaxed);
      else if (script == kScoreAttackScript)
        g_score_attack_module.store(module, std::memory_order_relaxed);
      else if (script == kMissionResultsScript)
        g_mission_results_module.store(module, std::memory_order_relaxed);
      else
        g_res_module.store(module, std::memory_order_relaxed);

      g_res_started.store(NowMs(), std::memory_order_relaxed);
      g_res_last_read.store(0, std::memory_order_relaxed);
      g_res_vm.store(0, std::memory_order_relaxed);
      g_res_dumps.store(0, std::memory_order_relaxed);
    }
    else if (screen == kMainMenu)
      g_res_module.store(0, std::memory_order_relaxed);

    if (screen == kMainMenu)
      touch::SetDoubles(false); // Default to singles until character select

    if (screen == kCharSelect)
    {
      g_char_module.store(module, std::memory_order_relaxed);
      std::fill(std::begin(g_char_hover), std::end(g_char_hover), -1);
      std::fill(std::begin(g_char_picked), std::end(g_char_picked), false);
      g_jump.done = true;
      g_char_handler = g_char_armed = -1;
      g_char_pick_order.clear();
      g_char_active = -1;
    }
  }

  Pending BeforeNative(PPCContext &ctx, uint8_t *base, uint32_t id)
  {
    Pending p;
    LoadOverlayFont(base);

    // Phones: remap score card fade Y (9:3 at 0x464B) from its old bottom-left position (x < 0.2086 W, lower 0.369 H).
    if (video::kPhone && id == kNativeScreenY && ctx.r4.u32)
    {
      const uint32_t vm = ctx.r4.u32, module = g_hud_module.load(std::memory_order_relaxed);

      if (module && Load32(base, vm + kVmModule) == module && Load32(base, vm + 4) - module == kHudFadeScreenY)
      {
        p.id = id;
        p.result = ctx.r3.u32;
        p.flip_y = true;
        return p;
      }
    }

    if (!touch::Supported())
      return p;

    // Phones: read PRESS START position and alpha (1B9F3779 in 65A7FA20) for TOUCH SCREEN.
    if (video::kPhone && sst::input::TitleScreenUp() && g_title_text_up.load(std::memory_order_relaxed) && Enabled())
    {
      static int64_t s_last = 0;
      const int64_t now = NowMs();

      if (now - s_last >= 8)
      {
        s_last = now;
        constexpr uint32_t kTitleText = 0x1B9F3779, kTitleGroup = 0x65A7FA20;
        float tx, ty, gx, gy;
        const uint32_t state = ObjectState(ctx, base, kTitleText);

        const uint32_t group = ObjectState(ctx, base, kTitleGroup);

        // Multiply text and group alpha.
        if (state && group && ObjectXY(ctx, base, kTitleText, tx, ty) && ObjectXY(ctx, base, kTitleGroup, gx, gy))
          touch::TitleTextFrame(gx + tx, gy + ty, float(*GuestPtr(base, state + 0xB)) / 255.0f * float(*GuestPtr(base, group + 0xB)) / 255.0f);
      }
    }

    ResultsWatch(base, id, ctx.r4.u32);

    // Track RECORDS / ACHIEVEMENTS reads for scrollbar input (ListRead).
    if (id == kNativeInput && ctx.r3.u32 && ctx.r4.u32)
    {
      const uint32_t module = Load32(base, ctx.r4.u32 + kVmModule);
      const uint32_t records = g_records_module.load(std::memory_order_relaxed), ach = g_ach_module.load(std::memory_order_relaxed);

      if (module && (module == records || module == ach))
      {
        p.list = module == records ? 1 : 2;
        p.list_vm = ctx.r4.u32;
        p.list_result = ctx.r3.u32;
      }
    }

    // Track match cutscenes and superstar activation (HUD globals, 9:61).
    if (HudBeforeNative(ctx, base, id, p))
      return p;

    // Keep navbar visible during loading.
    if (const uint32_t loading = g_loading_module.load(std::memory_order_relaxed); loading && ctx.r4.u32 && Load32(base, ctx.r4.u32 + kVmModule) == loading)
      g_loading_ms.store(NowMs(), std::memory_order_relaxed);

    // Keep navbar visible while the Planet Superstar map loads.
    if (g_planet_loading.load(std::memory_order_relaxed) && ctx.r4.u32)
    {
      const uint32_t planet = g_planet_module.load(std::memory_order_relaxed);

      if (planet && Load32(base, ctx.r4.u32 + kVmModule) == planet)
      {
        // End loading when 4:5 hides BAB5C494 or the map reads input.
        const bool anim_hidden = id == kNativeHide && ctx.r8.u32 && ctx.r10.u32 >= 1 && Load32(base, ctx.r8.u32) == kPlanetLoadingAnim;

        if (anim_hidden || id == kNativeInput || id == kNativeChannelInput)
        {
          g_planet_loading.store(false, std::memory_order_relaxed);
          g_loading_ms.store(0, std::memory_order_relaxed);
        }
        else
        {
          g_loading_ms.store(NowMs(), std::memory_order_relaxed);
        }
      }
    }

    // Show the stage list button after the results buttons disappear.
    if (const uint32_t tour = g_tour_stages_module.load(std::memory_order_relaxed); tour && id == kNativeChannelInput && ctx.r4.u32 && Load32(base, ctx.r4.u32 + kVmModule) == tour && touch::Active())
    {
      const int64_t now = NowMs();
      g_tour_frame_ms.store(now, std::memory_order_relaxed);

      // Wait 400 ms after results CONTINUE; hold stage CONTINUE for 500 ms per frame until tapped.
      const int64_t tapped = g_tour_tap_ms.load(std::memory_order_relaxed);

      if (tapped)
      {
        if (now - tapped >= 350) // Fade complete
          touch::ResultsButtonsDrop();
      }
      else if (now - g_res_cont_ms.load(std::memory_order_relaxed) > 400)
      {
        // Reset the stage list button once per script start.
        if (g_tour_unfade.exchange(false, std::memory_order_relaxed))
          touch::ResultsButtonsUnfade();

        touch::ResultsButtonsFrame(0.5f, kResBtnX[1], kResBtnY, kResBtnHalfW, kResBtnHalfH, kResBtnText, "CONTINUE", "", -1);
        touch::ResultsButtonsHold(-1, 500);
      }
    }

    // Ball instructions (3:18) and countdown: hide pad; tap sends A.
    BallHudBeforeNative(ctx, base, id, p);

    // Restore navbar at the next scene native when controller input resumes.
    static bool s_was_hidden = false;
    const bool hiding = HideNavbar();

    if (hiding)
      s_was_hidden = true;
    else if (s_was_hidden && (id >> 8) == 4)
    {
      std::lock_guard lock(g_mutex);
      s_was_hidden = false;
      p.show_navbar = (g_navbar_shown ? 1 : 0) | (g_strip_shown || g_navbar_shown ? 2 : 0); // Restore strip with buttons
      touch::SetMenuBack(false);

      if (p.show_navbar)
        REXLOG_INFO("[sst-touch] a controller is in use: the blue bar is back");
    }

    if (hiding)
    {
      TrackBackSpot(ctx, base);

      // Rehide navbar every 250 ms on scene natives (4:x).
      static int64_t s_rehide = 0;
      const int64_t now = NowMs();

      if ((id >> 8) == 4 && now - s_rehide > 250)
      {
        std::lock_guard lock(g_mutex);

        if (g_navbar_shown || g_strip_shown)
        {
          s_rehide = now;
          p.hide_navbar = true;
        }
      }
    }

    if (id == kNativeInput || id == kNativePlayerInput || id == kNativeChannelInput)
    {
      const uint32_t args = ctx.r8.u32, count = ctx.r10.u32;
      TraceInput(base, id, ctx.r4.u32, 0, args && count >= 1 ? Load32(base, args) : 0, args && count >= 2 ? Load32(base, args + 4) : 0, false);
    }

    if ((id >> 8) == 3)
    {
      const uint32_t args = ctx.r8.u32, count = ctx.r10.u32;
      TraceUnknown(base, id, ctx.r4.u32, 0, args && count >= 1 ? Load32(base, args) : 0, args && count >= 2 ? Load32(base, args + 4) : 0, false);
    }

    // Process generic menu taps at the next native call.
    PendingTapBeforeNative(ctx, base, id, p);

    // Process character select taps and jumps on its native calls.
    if (CharSelectBeforeNative(ctx, base, id, p))
      return p;

    const uint32_t args = ctx.r8.u32, count = ctx.r10.u32;

    // Track navbar Back visibility.
    if (NavbarBeforeNative(ctx, base, id, p, args, count))
      return p;

    p.id = id;
    p.result = ctx.r3.u32;
    p.vm = ctx.r4.u32;
    p.arg0 = args && count >= 1 ? Load32(base, args) : 0;
    p.arg1 = args && count >= 2 ? Load32(base, args + 4) : 0;

    std::lock_guard lock(g_mutex);
    p.screen = ScreenOf(base, p.vm);
    return p;
  }

  void VibrationRead(uint8_t *base, uint32_t player, uint32_t result)
  {
    const int value = result ? int(Load32(base, result)) : -1;

    if (g_vibration_value.exchange(value) != value)
      REXLOG_INFO("[sst-touch] VIBRATION of player {}: {}", player, value == 1 ? "ON" : value == 0 ? "OFF"
                                                                                                   : "?");
  }

  void SoundPlayed(uint8_t *base, uint32_t vm)
  {
    // Restore mission cursor row after scroll sound, before the next description update.
    if (vm && g_mission_restore_row.load(std::memory_order_relaxed) >= 0 && Load32(base, vm + kVmModule) == g_mission_module.load(std::memory_order_relaxed))
      MissionRestoreRow(base, vm);
  }

  void AfterNative(PPCContext &ctx, uint8_t *base, const Pending &p)
  {
    if (p.id && p.vm && !p.flip_y)
    {
      TraceInput(base, p.id, p.vm, p.result, p.arg0, p.arg1, true);
      TraceUnknown(base, p.id, p.vm, p.result, p.arg0, p.arg1, true);
    }

    if (p.trace_only)
      return;

    if (p.list)
    {
      std::lock_guard lock(g_mutex);

      if (ListRead(base, p.list_vm, p.list_result, p.list))
        return;
    }

    if (p.singles)
    {
      const bool doubles = Load32(base, p.result) == 0;

      if (g_hud_doubles.exchange(doubles) != int(doubles))
        REXLOG_INFO("[sst-touch] match: {} (the HUD's 9:38)", doubles ? "doubles" : "singles");

      touch::SetDoubles(doubles);
      return;
    }

    if (p.music)
    {
      if (const int step = touch::TakeMusicStep(); step && !Load32(base, p.result))
      {
        Store32(base, p.result, step < 0 ? kLeft : kRight);
        Store32(base, p.result + 4, kTypeHash);
        REXLOG_INFO("[sst-touch] court intro: music {}", step < 0 ? "previous" : "next");
      }

      return;
    }

    if (p.ball_timer)
    {
      const uint32_t v = Load32(base, p.result);

      if (v != g_ball_time.exchange(v, std::memory_order_relaxed))
      {
        if (g_ball_time_ms.load(std::memory_order_relaxed))
          g_ball_time_ran.store(true, std::memory_order_relaxed);

        g_ball_time_ms.store(NowMs(), std::memory_order_relaxed);
      }
      else if (!g_ball_time_ms.load(std::memory_order_relaxed))
        g_ball_time_ms.store(NowMs(), std::memory_order_relaxed);

      return;
    }

    if (p.superstar)
    {
      const bool on = Load32(base, p.result) != 0;
      g_superstar_ms.store(on ? NowMs() : 0, std::memory_order_relaxed);
      return;
    }

    if (p.flip_y)
    {
      // Score card fade: original c = x - 0.2086 W, d = 0.3694 H - y. Top-left card hides at y <= 330 (720p), fades back over 70 pixels.
      const uint32_t v = Load32(base, p.result), t = Load32(base, p.result + 4);
      const float y = t == 2 ? float(int32_t(v)) : t == 1 ? std::bit_cast<float>(v)
                                                          : -1.0f;

      if (y < -0.5f)
        return;

      constexpr float kUnder = 330.0f, kRamp = 70.0f, kBoxTop = 0.369444f * float(kHudLayoutHeight);
      const float mapped = y <= kUnder ? float(kHudLayoutHeight) : y < kUnder + kRamp ? kBoxTop - (y - kUnder) / kRamp * 255.0f
                                                                                      : 0.0f;

      if (t == 2)
        Store32(base, p.result, uint32_t(int32_t(std::lround(mapped))));
      else
        Store32(base, p.result, std::bit_cast<uint32_t>(mapped));

      static std::once_flag once;
      std::call_once(once, [&]
                     { REXLOG_INFO("[sst-touch] HUD: the score card's fade follows it to the top left (player y {:.0f} -> {:.0f}, type {})", y, mapped, t); });
      return;
    }

    // Unknown menus: send the next drag step on input reads.
    // Include 3:18 on any channel for ball game record entry.
    if (UnknownScreenAfterNative(ctx, base, p))
      return;

    if (p.screen < 0 || !p.id)
      return;

    if (!Enabled())
    {
      std::lock_guard lock(g_mutex);
      g_job = Job{};
      g_tap.valid = false;
      return;
    }

    std::lock_guard lock(g_mutex);
    const int64_t now = NowMs();

    if (now - g_last_read[p.screen] > 1000)
      g_screen_touched[p.screen] = false; // Reset cursor visibility when the screen returns

    g_last_read[p.screen] = now;
    touch::TapScreenFrame(); // Hide pad while menu runs

    if (p.screen == kMainMenu)
      touch::MainMenuFrame(); // Hide Back on main menu

    // Update character select input once per frame.
    if (p.screen == kCharSelect)
    {
      if (now - g_char_tick < 15)
        return;

      g_char_tick = now;

      // Player count slot 30: 2 singles, 4 doubles.
      if (const uint32_t values = Load32(base, p.vm + kVmValues); values)
      {
        const int players = int(Load32(base, values + 4 * 30));

        // During matches, court_collision.cpp controls player count; ignore stale character select reads.
        if ((players == 2 || players == 4) && !sst::input::InMatch())
          touch::SetDoubles(players == 4);
      }

      if (g_job.kind == Kind::kNone)
        TakeTap(ctx, base, p.vm, p.screen, 0);

      if (g_job.kind != Kind::kNone && g_job.screen == kCharSelect)
        CharStep(ctx, base, p.vm);

      return;
    }

    // Pause 3:18: match slot 7 events, alternating event and empty frames.
    if (PauseAfterNative(ctx, base, p, now))
      return;

    // Results: 3:18 sets frame event; 3:5 returns held state on menu channel.
    if (ResultsAfterNative(ctx, base, p, now))
      return;

    // Ball game rankings use 3:18 on player channel; RECORDS uses 3:6.
    if (p.screen == kHiscores && p.id == kNativeChannelInput && p.result)
    {
      if (HiscoresRead(base, p.vm, p.result))
        return;

      if (g_job.kind == Kind::kNone)
        TakeTap(ctx, base, p.vm, p.screen, p.arg0);

      if (g_job.kind != Kind::kNone && g_job.screen == p.screen)
      {
        if (const uint32_t event = GameEvent(base, p.vm))
        {
          Store32(base, p.result, event);
          Store32(base, p.result + 4, kTypeHash);
        }
      }

      return;
    }

    // 3:6: menu event for this frame.
    if (p.id != kNativeInput || !p.result)
      return;

    const bool game_page = p.screen == kAudio || p.screen == kSaveLoad || p.screen == kController || p.screen == kHiscores;

    if ((p.screen == kMainMenu || p.screen == kSettings || p.screen == kPage || game_page) && p.arg0 != kMenuChannel)
      return;

    if (p.screen == kAudio || p.screen == kController)
      touch::MenuConfirmFrame(); // Select saves changes; Back discards

    if (p.screen == kAudio && AudioSliderRead(base, p.vm, p.result))
      return;

    if (p.screen == kHiscores && HiscoresRead(base, p.vm, p.result))
      return;

    // Settings page events from video_page.cpp.
    if (p.screen == kPage)
    {
      if (page::ConfirmOffered())
        touch::MenuConfirmFrame();

      if (g_job.kind == Kind::kNone)
        TakeTap(ctx, base, p.vm, p.screen, p.arg0);

      constexpr uint32_t kPageEvents[6] = {kLeft, kRight, kUp, kDown, kSelect, kBack};
      int code = Load32(base, p.result) ? -1 : page::TouchStep(); // Wait if real input is present

      if (g_job.kind == Kind::kBack && g_job.screen == kPage)
      {
        Done("Back"); // Back tap
        code = 5;
      }

      if (code >= 0 && code < 6)
      {
        Store32(base, p.result, kPageEvents[code]);
        Store32(base, p.result + 4, kTypeHash);
      }

      return;
    }

    if (p.screen == kPosSelect && p.arg0 < 16)
      return; // Skip initial player-number read; the next read replaces it

    // Draw rings at available player positions.
    if (p.screen == kPosSelect && p.arg0 != kMenuChannel)
    {
      int places[4], current = -1;
      float xs[4], ys[4];

      if (const int n = PlaceSpots(base, p.vm, places, xs, ys, current); n > 0)
        touch::PlaceRingsFrame(xs, ys, n, current);
    }

    // Touch row arrows: 674AA15D left (0.070), 61DCDEAE right flipped (0.464); size 0.024 x 0.079, centers 0.082 / 0.476.
    if (p.screen == kPosSelect && p.arg0 == kMenuChannel)
    {
      // Hide cursor until a row is tapped; use overlay arrows on all rows.
      const bool hide = touch::Active() && !g_screen_touched[kPosSelect];
      HoldCursor(ctx, base, kPosSelect, kPosCursorGroup, hide);
      const int row = Slot(base, p.vm, kPosRow);

      if (touch::Active() && row >= 0 && row < kPosRows)
        touch::PosArrowsFrame(kPosRowY, kPosOk, hide ? -1 : row, 0.082f, 0.476f, 0.0205f, 0.036f);
    }

    if (g_job.kind == Kind::kNone)
      TakeTap(ctx, base, p.vm, p.screen, p.arg0);

    if (g_job.kind == Kind::kNone || g_job.screen != p.screen)
      return;

    const uint32_t event = p.screen == kMainMenu ? MainEvent(base, p.vm) : p.screen == kSettings ? SetEvent(base, p.vm)
                                                                       : game_page               ? GameEvent(base, p.vm)
                                                                                                 : PosEvent(base, p.vm);

    if (event)
    {
      Store32(base, p.result, event);
      Store32(base, p.result + 4, kTypeHash);
    }
  }
}

// Read script globals for other modules (replay / celebration effects); game thread only.
bool sst::menu::touch_menus::ReadScriptGlobal(uint8_t *base, uint32_t hash, uint32_t &value)
{
  return ReadGlobal(base, hash, value, NowMs());
}

// UI draw hook (sub_82581FA0): hide original results rows after scripts run.
extern "C" void __imp__sub_82581FA0(PPCContext &__restrict, uint8_t *);

extern "C" REX_FUNC(sub_82581FA0)
{
  using namespace sst::menu::touch_menus;

  // Timer-only mission: raise timer to GOAL bar (y 0.097); scene_files.cpp keys AADAA29C (0.090), B297D149 (0.102, height 0.88).
  if (sst::menu::video::kPhone && g_ball_hud_module.load(std::memory_order_relaxed))
  {
    const bool raise = g_ball_goal_hidden.load(std::memory_order_relaxed);

    if (raise || g_ball_timer_raised.load(std::memory_order_relaxed))
    {
      const PPCContext saved = ctx;

      constexpr struct
      {
        uint32_t hash;
        float key_y, raised_y;
      } kTimers[] = {{0xAADAA29Cu, 0.090f, -0.003f}, {0xB297D149u, 0.102f, 0.009f}};

      for (const auto &tm : kTimers)
      {
        if (const uint32_t s = ObjectState(ctx, base, tm.hash))
          sst::menu::Store32(base, s + kStateY, std::bit_cast<uint32_t>(raise ? tm.raised_y : tm.key_y));
      }

      // Update animated pill keys in bghuds.dat too.
      for (const auto &k : sst::menu::balltimer::Keys())
        sst::menu::Store32(base, k.addr, std::bit_cast<uint32_t>(raise ? k.y - 0.093f : k.y));

      if (g_ball_timer_raised.exchange(raise, std::memory_order_relaxed) != raise)
        REXLOG_INFO("[sst-touch] ball game: the timer {} ({} keys)", raise ? "raised to the GOAL bar's place" : "back under the GOAL bar", sst::menu::balltimer::Keys().size());

      ctx = saved;
    }
  }

  if (g_res_hide.load(std::memory_order_relaxed) && NowMs() - g_res_hide_ms.load(std::memory_order_relaxed) < 250)
  {
    const PPCContext saved = ctx;
    ResHideObjects(ctx, base, true);
    ctx = saved;
  }

  __imp__sub_82581FA0(ctx, base);
}

// Scene animation hook (sub_82581C28, r5 from / r6 to): detect ANIM_START_GO (0x5FF774FE, lookup2).
extern "C" void __imp__sub_82581C28(PPCContext &__restrict, uint8_t *);

extern "C" REX_FUNC(sub_82581C28)
{
  using namespace sst::menu::touch_menus;

  if (ctx.r5.u32 == 0x5FF774FEu || ctx.r6.u32 == 0x5FF774FEu)
  {
    g_ball_go_ms.store(NowMs(), std::memory_order_relaxed);
    REXLOG_INFO("[sst-touch] ball game: GO (the pad comes up)");
  }
  else if (const int64_t go = g_ball_go_ms.load(std::memory_order_relaxed); go && NowMs() - go < 6000 && g_ball_hud_module.load(std::memory_order_relaxed))
  {
    // Track animations after GO for pad timing; identical keys are holds.
    const bool real = ctx.r5.u32 != ctx.r6.u32;
    const int64_t pause_seen = g_ball_pause_seen_ms.load(std::memory_order_relaxed);
    const bool pausing = sst::input::PauseMenuUp() || (pause_seen && NowMs() - pause_seen < 1500); // Pause animations

    if (real && !pausing && ctx.r5.u32 != 0x4A917521u && ctx.r6.u32 != 0x4A917521u && NowMs() - go > 300) // Exclude ANIM_END_GO
      g_ball_anim_after_go_ms.store(NowMs(), std::memory_order_relaxed);

    // Log each object / key pair once per GO.
    static std::mutex seen_mutex;
    static std::vector<std::array<uint32_t, 3>> seen;
    static int64_t seen_go = 0;
    bool fresh = false;

    {
      std::lock_guard lock(seen_mutex);

      if (seen_go != go)
      {
        seen.clear();
        seen_go = go;
      }

      const std::array<uint32_t, 3> k{ctx.r4.u32, ctx.r5.u32, ctx.r6.u32};

      if (seen.size() < 64 && std::find(seen.begin(), seen.end(), k) == seen.end())
      {
        seen.push_back(k);
        fresh = true;
      }
    }

    if (fresh)
      REXLOG_INFO("[sst-touch] ball game: a scene animation {:.1f} s after GO: object {:08X}, keys {:08X} -> {:08X}", (NowMs() - go) / 1000.0, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32);
  }

  __imp__sub_82581C28(ctx, base);
}

bool sst::menu::touch_menus::SuperstarCutscene()
{
  const int64_t at = g_superstar_ms.load(std::memory_order_relaxed);
  return at && NowMs() - at < 300;
}
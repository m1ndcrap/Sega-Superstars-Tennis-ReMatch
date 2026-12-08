// Touch menus: results and touch buttons

#include "menu/touch/touch_menus_internal.h"

namespace sst::menu::touch_menus::detail
{
  std::atomic<uint32_t> g_tour_stages_module{0};
  std::atomic<int64_t> g_tour_frame_ms{0}; // Last stage list input read
  std::atomic<int64_t> g_tour_tap_ms{0};   // Stage list CONTINUE tap time
  std::atomic<int64_t> g_res_frame_ms{0};  // Last results button frame
  std::atomic<int64_t> g_res_cont_ms{0};   // Tournament results CONTINUE tap time
  std::atomic<bool> g_tour_unfade{false};  // Clear results fade on first stage list frame
  constexpr float kScoreRowFallback[2] = {0.688f, 0.742f};
  std::atomic<uint32_t> g_score_retry_module{0};
  std::atomic<uint32_t> g_mission_results_module{0};
  std::atomic<uint32_t> g_score_attack_module{0};

  constexpr uint32_t kResDialogGroup = 0x97A4C027, kResYes = 0x963C8BA3, kResNo = 0xAB1764DE;
  constexpr float kResRowFallback[3] = {0.684f, 0.738f, 0.788f}; // Fallback text y positions
  constexpr float kResTextToCentre = 0.012f, kResRowHalf = 0.027f, kResX0 = 0.29f, kResX1 = 0.71f;
  ResButtons g_res_buttons; // Game thread

  ResLayout ResLayoutOf(uint8_t *base, uint32_t vm)
  {
    const uint32_t module = vm ? Load32(base, vm + 8) : 0;

    if (module && module == g_score_retry_module.load(std::memory_order_relaxed))
      return {2, 1, 3, kScoreRowsGroup, kScoreRows, kScoreRowFallback, true};

    if (module && module == g_mission_results_module.load(std::memory_order_relaxed))
      return {0, 4, 3, kScoreRowsGroup, kScoreRows, kScoreRowFallback, true};

    if (module && module == g_score_attack_module.load(std::memory_order_relaxed))
      return {0, 20, 19, kScoreRowsGroup, kScoreRows, kScoreRowFallback, true};

    return {kResRow, kResDialog, kResChoice, kResRowsGroup, kResRows, kResRowFallback, false};
  }

  uint32_t g_res_gate = 0; // Last 10:92 result; nonzero enables 3:5 input
  int g_res_reads = 0;     // Menu channel 3:5 reads since last tap

  // Detect tapped results item; default to advancing stats
  void ResHit(PPCContext &ctx, uint8_t *base, uint32_t vm, float x, float y, Job &job)
  {
    job.kind = Kind::kSelect;
    const ResLayout lay = ResLayoutOf(base, vm);

    // RETRY (0) / RETURN (1): select and auto-confirm YES
    if (g_res_buttons.on)
    {
      job.kind = Kind::kNone;

      for (int b = 0; b < g_res_buttons.count; ++b)
      {
        if (std::fabs(x - g_res_buttons.x[b]) * (16.0f / 9.0f) <= kResBtnHalfW + 0.01f && std::fabs(y - kResBtnY) <= kResBtnHalfH + 0.015f)
        {
          job.kind = Kind::kResRow;
          job.target = b;
          job.action = kSelect;
          g_res_buttons.yes_ms = NowMs();
          g_res_buttons.pressed = b;

          // Highlight and fade the button until the stage list appears
          touch::ResultsButtonsFadeOut(b, 100);

          if (g_res_buttons.count == 1)
            g_res_cont_ms.store(NowMs(), std::memory_order_relaxed);

          REXLOG_INFO("[sst-touch] results: the {} button", g_res_buttons.count == 1 ? "CONTINUE" : b == 0 ? "RETRY"
                                                                                                           : "RETURN");
        }
      }

      return;
    }

    if (Slot(base, vm, lay.dialog) != 0)
    {
      float gx = 0, gy = -0.056f, yx = 0.407f, yy = 0.819f, nx = 0.582f, ny = 0.819f;
      ObjectXY(ctx, base, kResDialogGroup, gx, gy);
      ObjectXY(ctx, base, kResYes, yx, yy);
      ObjectXY(ctx, base, kResNo, nx, ny);

      // Phones: scale dialog and child positions
      const float k = results::MenuScale();
      const float row = gy + k * (yy - kResTextToCentre);

      if (std::fabs(y - row) <= 0.045f * k && std::fabs(x - (gx + k * (yx + nx) / 2)) <= k * (kResX1 - kResX0) / 2)
      {
        job.kind = Kind::kResChoice;
        job.target = std::fabs(x - (gx + k * yx)) <= std::fabs(x - (gx + k * nx)) ? 0 : 1;
      }
      else
      {
        job.kind = Kind::kNone; // Ignore taps outside YES / NO choices
      }

      return;
    }

    float gx = 0, gy = -0.069f;
    const bool group = ObjectXY(ctx, base, lay.group, gx, gy);
    std::string where;

    // 10:92 = 0: two rows, RETRY / RETURN TO MAIN MENU
    const int rows = !lay.score && g_res_gate ? 3 : 2;

    const float k = results::MenuScale(); // Phones: scale rows and child positions

    for (int r = 0; r < rows; ++r)
    {
      float ix = 0.5f, iy = 0;

      if (!group || !ObjectXY(ctx, base, lay.rows[r], ix, iy))
      {
        ix = (0.5f - gx) / k;
        iy = (0.735f + (lay.fallback[r] - 0.735f) * k - gy) / k;
      }

      // Centre row hitbox on its text
      const float cx = gx + k * ix, cy = gy + k * (iy - kResTextToCentre);
      where += std::format(" ({:.3f}, {:.3f})", cx, cy);

      if (std::fabs(y - cy) <= kResRowHalf * k && std::fabs(x - cx) <= k * (kResX1 - kResX0) / 2)
      {
        REXLOG_INFO("[sst-touch] match results: rows at{}", where);
        job.kind = Kind::kResRow;
        job.target = r;
        return;
      }
    }

    REXLOG_INFO("[sst-touch] match results: rows at{}", where);

    // Ignore taps outside visible rows; stats accept taps anywhere
    if (group)
    {
      if (const uint32_t state = ObjectState(ctx, base, lay.group); state && *GuestPtr(base, state + 0xB) > 0)
        job.kind = Kind::kNone;
    }
  }

  // Hide animated results groups (scene 91756240) each frame and before UI draw (sub_82581FA0)
  std::atomic<int> g_res_hide{0}; // 0: none, 1: match, 2: ball game, 3: all menus, 4: score rows
  std::atomic<int64_t> g_res_hide_ms{0};
  std::atomic<bool> g_res_hide_dialog{true}; // Also hide YES / NO dialog

  // Use scene hide (4:5), not just alpha
  constexpr uint32_t kResGroupsMatch[] = {0x251819A4u, 0x491FFA3Eu, 0x00B467C7u}, kResGroupsBall[] = {0x841C8A16u};
  bool g_res_groups_hidden = false;

  void ResHideObjects(PPCContext &ctx, uint8_t *base, bool hide)
  {
    const int which = g_res_hide.load(std::memory_order_relaxed);

    if (which >= 3)
    {
      // 3: all menu groups, 4: score rows only
      if (hide)
      {
        static constexpr uint32_t kMatchMenus[] = {kScoreRowsGroup, 0x00B467C7u, kResRowsGroup, 0x491FFA3Eu};

        for (size_t i = 0; i < (which == 4 ? 1u : std::size(kMatchMenus)); ++i)
          controls::SetObjectAlpha(ctx, base, kMatchMenus[i], 0);

        if (g_res_hide_dialog.load(std::memory_order_relaxed))
          controls::SetObjectAlpha(ctx, base, kResDialogGroup, 0);
      }

      return;
    }

    const uint32_t *list = which == 2 ? kResGroupsBall : kResGroupsMatch;
    const size_t n = which == 2 ? std::size(kResGroupsBall) : std::size(kResGroupsMatch);

    if (!hide && !g_res_groups_hidden)
      return;

    for (size_t i = 0; i < n; ++i)
      controls::SceneShow(ctx, base, list[i], !hide);

    g_res_groups_hidden = hide;
  }

  // Replace results rows with touch buttons; restore rows when appropriate
  void ResultsButtonsFrame(PPCContext &ctx, uint8_t *base, uint32_t vm)
  {
    ResButtons &b = g_res_buttons;
    const uint32_t module = vm ? Load32(base, vm + 8) : 0;

    if (module != b.module)
      b = ResButtons{.module = module};

    const ResLayout lay = ResLayoutOf(base, vm);
    const bool ball = module && module == g_score_retry_module.load(std::memory_order_relaxed);
    const bool two = ball || (!lay.score && !g_res_gate); // Missions use their own menu
    const bool touch_on = video::kPhone && touch::Active();

    // Match groups: three, two or one row; ball game group: 841C8A16
    const uint32_t match_groups[4] = {kResRowsGroup, 0x491FFA3Eu, 0x00B467C7u, 0};
    const uint32_t ball_groups[4] = {lay.group, 0, 0, 0};
    const uint32_t *groups = lay.score ? ball_groups : match_groups;
    int alpha = -1, alphas[4] = {-1, -1, -1, -1};

    for (int i = 0; i < 4 && groups[i]; ++i)
      alpha = std::max(alpha, alphas[i] = controls::ObjectAlpha(ctx, base, groups[i]));

    const bool dialog = Slot(base, vm, lay.dialog) != 0;

    // Ball game results share the mission button handling
    const bool attack = module && module == g_score_attack_module.load(std::memory_order_relaxed);
    const bool own = ball || attack || (module && module == g_mission_results_module.load(std::memory_order_relaxed));

    if (!(video::kPhone && ((!lay.score && (two || (!lay.score && Slot(base, vm, 30) == 1))) || own)) && g_res_hide.load(std::memory_order_relaxed) >= 3)
    {
      g_res_hide.store(0, std::memory_order_relaxed);
      controls::SetObjectAlpha(ctx, base, kResDialogGroup, 255);
    }

    // Phone buttons: RETRY / RETURN or tournament CONTINUE (slot 30 = 1); highlight controller selection
    const bool mission = module && module == g_mission_results_module.load(std::memory_order_relaxed);
    const bool tournament = !lay.score && Slot(base, vm, 30) == 1;
    const bool one = tournament || (attack && Slot(base, vm, 1) != 0); // Single CONTINUE button

    if (video::kPhone && ((!lay.score && (two || tournament)) || own))
    {
      b.count = one ? 1 : 2;
      b.x[0] = one ? 0.5f : kResBtnX[0];
      b.x[1] = kResBtnX[1];

      if (!b.on)
      {
        b.on = true;
        REXLOG_INFO("[sst-touch] results: {} in place of the game's menu", one ? "one CONTINUE button" : mission      ? "two buttons (mission)"
                                                                                                     : ball || attack ? "two buttons (ball game)"
                                                                                                                      : "two buttons (match)");
      }

      const int lit = touch_on ? b.pressed : (dialog ? -1 : Slot(base, vm, lay.row));

      // Hide original menus before UI draw (sub_82581FA0); show confirmation for controller input only
      const bool hide_dialog = touch_on || !dialog;

      if (!dialog || touch_on)
      {
        touch::ResultsButtonsFrame(b.x[0], b.x[1], kResBtnY, kResBtnHalfW, kResBtnHalfH, kResBtnText, one ? "CONTINUE" : "RETRY", one ? "" : mission      ? "RETURN TO MISSION SELECT"
                                                                                                                                         : ball || attack ? "RETURN"
                                                                                                                                                          : "RETURN TO MAIN MENU",
                                   lit);

        g_res_frame_ms.store(NowMs(), std::memory_order_relaxed);
      }

      g_res_hide_dialog.store(hide_dialog, std::memory_order_relaxed);
      g_res_hide.store(mission || ball ? 4 : 3, std::memory_order_relaxed);
      g_res_hide_ms.store(NowMs(), std::memory_order_relaxed);
      ResHideObjects(ctx, base, true);

      if (!hide_dialog)
        controls::SetObjectAlpha(ctx, base, kResDialogGroup, 255);

      return;
    }

    if (b.on && !touch_on)
    {
      for (int i = 0; i < 4 && groups[i]; ++i)
      {
        if (b.saved[i] > 0)
          controls::SetObjectAlpha(ctx, base, groups[i], uint32_t(b.saved[i]));
      }

      b.on = false;
      ResHideObjects(ctx, base, false);
      g_res_hide.store(0, std::memory_order_relaxed);
      REXLOG_INFO("[sst-touch] results: a controller is in use - the game's rows back");
      return;
    }

    if (!b.on)
    {
      if (!touch_on || !two || dialog)
        return;

      b.on = true;
      REXLOG_INFO("[sst-touch] results: two buttons in place of the rows ({})", ball ? "ball game" : "match");
    }

    for (int i = 0; i < 4 && groups[i]; ++i)
    {
      if (alphas[i] > 0)
        b.saved[i] = alphas[i]; // Save alpha for restoration

      if (alphas[i] >= 0)
        controls::SetObjectAlpha(ctx, base, groups[i], 0);
    }

    g_res_hide.store(lay.score ? 2 : 1, std::memory_order_relaxed);
    g_res_hide_ms.store(NowMs(), std::memory_order_relaxed);
    ResHideObjects(ctx, base, true);

    if (dialog && b.yes_ms)
      controls::SetObjectAlpha(ctx, base, kResDialogGroup, 0);

    if (!dialog || b.yes_ms)
    {
      touch::ResultsButtonsFrame(kResBtnX[0], kResBtnX[1], kResBtnY, kResBtnHalfW, kResBtnHalfH, kResBtnText, "RETRY", ball ? "RETURN" : "RETURN TO MAIN MENU", b.pressed);
      g_res_frame_ms.store(NowMs(), std::memory_order_relaxed);
    }
  }

  // Next results event (0: none). Under g_mutex
  uint32_t ResEvent(uint8_t *base, uint32_t vm)
  {
    if (++g_job.steps > 20)
      return Done("gave up"), 0;

    const ResLayout lay = ResLayoutOf(base, vm);
    const int row = Slot(base, vm, lay.row), dialog = Slot(base, vm, lay.dialog), choice = Slot(base, vm, lay.choice);

    switch (g_job.kind)
    {
    case Kind::kBack:
      Done("Back");
      return kBack;

    case Kind::kSelect:
      Done("select");
      return kSelect;

    case Kind::kResRow:
      if (dialog != 0)
        return Done("a yes / no box is up"), 0;

      // Move to target row, then select if requested
      if (row == g_job.target)
      {
        const bool choose = g_job.action == kSelect;
        Done(choose ? "selected" : "moved");
        return choose ? kSelect : 0;
      }

      return g_job.target > row ? kDown : kUp;

    case Kind::kResChoice:
      if (dialog == 0)
        return Done("the yes / no box closed"), 0;

      if (choice == g_job.target)
        return Done("chosen"), kSelect;

      return kLeft; // Toggle choice

    default:
      return Done(nullptr), 0;
    }
  }

  // Input: 3:18 at 01F56; 10:92 nonzero uses 3:5 release at 008F4 (two frames), zero acts directly at 0277E
  uint32_t g_res_event = 0; // Current 3:18 event
  bool g_res_held = false;  // Current 3:5 held state
  int g_res_phase = 0;      // 1: release next frame

  // Track results stalls; dump threads after 10 s without input reads
  std::atomic<uint32_t> g_res_module{0}, g_res_vm{0}, g_res_pc{0}, g_res_native{0};
  std::atomic<int64_t> g_res_started{0}, g_res_last_read{0}, g_res_dumped_at{0};
  std::atomic<int> g_res_dumps{0};
  constexpr uint32_t kResReadyGlobal = 0x07B56733; // Results wait for this global to become 1

  void ResultsWatch(uint8_t *base, uint32_t id, uint32_t vm)
  {
    const uint32_t module = g_res_module.load(std::memory_order_relaxed);

    if (!module)
      return;

    if (vm && Load32(base, vm + kVmModule) == module)
    {
      g_res_vm.store(vm, std::memory_order_relaxed);
      g_res_pc.store(Load32(base, vm + 4) - module, std::memory_order_relaxed);
      g_res_native.store(id, std::memory_order_relaxed);
    }

    const int64_t now = NowMs(), since = std::max(g_res_started.load(std::memory_order_relaxed), g_res_last_read.load(std::memory_order_relaxed));

    if (now - since < 10000 || now - g_res_dumped_at.load(std::memory_order_relaxed) < 10000 || g_res_dumps.load(std::memory_order_relaxed) >= 3)
      return;

    g_res_dumped_at.store(now, std::memory_order_relaxed);
    g_res_dumps.fetch_add(1, std::memory_order_relaxed);

    uint32_t value = 0, type = 0;
    const bool found = ScriptGlobal(base, kResReadyGlobal, value, type);
    const uint32_t rvm = g_res_vm.load(std::memory_order_relaxed);
    REXLOG_INFO("[sst-touch] match results: no input read for {} s; its last native {}:{} at {:05X} (VM {:08X}, now at {:05X}); global 07B56733 (results ready) {}", (now - since) / 1000, g_res_native.load() >> 8, g_res_native.load() & 0xFF, g_res_pc.load(), rvm, rvm ? Load32(base, rvm + 4) - module : 0, found ? std::format("= {:08X} (type {})", value, type) : std::string("not found"));

    // Native group table: 0x82646A78, 8-byte entries, function table pointer at +0
    for (const uint32_t nid : {0x0A5Cu, 0x0F44u, 0x0F1Du, 0x0A62u})
    {
      uint32_t group = Load32(base, 0x82646A78 + 8 * (nid >> 8)); // sub_821DFBC0
      group = group >= 0x82000000u && group < 0x84000000u ? group : 0;
      const uint32_t entry = group ? group + 4 * (nid & 0xFF) : 0;
      REXLOG_INFO("[sst-touch] native {}:{}: group table {:08X}, entry {:08X} -> {:08X} (next words {:08X} {:08X})", nid >> 8, nid & 0xFF, group, entry, entry ? Load32(base, entry) : 0, entry ? Load32(base, entry + 4) : 0, entry ? Load32(base, entry + 8) : 0);
    }

    sst::debug::DumpThreads("match results not reading input");
    sst::debug::SampleThreadsAsync("match results not reading input", 25, 40);
  }

  // Handle results input under g_mutex (true: handled)
  bool ResultsAfterNative(PPCContext &ctx, uint8_t *base, const Pending &p, int64_t now)
  {
    if (p.screen == kResults)
    {
      if (!p.result)
        return true;

      if (p.id == kNativeChannelInput)
      {
        g_res_last_read.store(now, std::memory_order_relaxed);

        if (g_res_phase == 1)
        {
          g_res_phase = 0;
          g_res_held = false; // Release to register press

          // 10:92 = 0: clear 3:18 on release to avoid double toggling (02A15)
          if (!g_res_gate || ResLayoutOf(base, p.vm).score)
            g_res_event = 0;
        }
        else
        {
          ResultsButtonsFrame(ctx, base, p.vm);

          if (g_job.kind == Kind::kNone)
            TakeTap(ctx, base, p.vm, p.screen, kMenuChannel);

          // Auto-confirm YES after button tap
          if (g_job.kind == Kind::kNone && g_res_buttons.yes_ms && NowMs() - g_res_buttons.yes_ms < 4000)
          {
            const ResLayout lay = ResLayoutOf(base, p.vm);

            if (Slot(base, p.vm, lay.dialog) != 0)
            {
              g_job = Job{};
              g_job.kind = Kind::kResChoice;
              g_job.target = 0;
              g_job.screen = kResults;
              g_job.started = NowMs();
              g_res_buttons.yes_ms = 0;
              REXLOG_INFO("[sst-touch] results: the YES / NO box answered YES (no \"are you sure\" with the buttons)");
            }
          }

          g_res_event = g_job.kind != Kind::kNone && g_job.screen == kResults ? ResEvent(base, p.vm) : 0;
          g_res_held = g_res_event != 0;
          g_res_phase = g_res_event ? 1 : 0;
        }

        // 3:18 returns an int (select: 799746378 at 029EC)
        if (g_res_event)
        {
          Store32(base, p.result, g_res_event);
          Store32(base, p.result + 4, 2);
        }

        return true;
      }

      if (p.id == kNativeResultsGate)
      {
        g_res_gate = Load32(base, p.result);
        return true;
      }

      if (p.id != kNativePlayerInput)
        return true;

      const uint32_t event = p.arg1 == kMenuChannel ? p.arg0 : p.arg0 == kMenuChannel ? p.arg1
                                                                                      : 0;

      if (event == kUp)
        ++g_res_reads;

      if (g_res_held && event && event == g_res_event)
      {
        Store32(base, p.result, 1);
        Store32(base, p.result + 4, 2);
      }

      return true;
    }

    return false;
  }
}
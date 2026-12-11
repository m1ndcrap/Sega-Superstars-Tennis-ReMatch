// Touch menus: pause menu

#include "menu/touch/touch_menus_internal.h"

namespace sst::menu::touch_menus::detail
{
  // Pause slots: cursor (4), events (7), first row / count (10 / 11), state (16: 1 rows, 2 dialog), choice (17: 0 left, 1 right)
  constexpr int16_t kPauseCursor = 4, kPauseEvents = 7, kPauseFirst = 10, kPauseCount = 11, kPauseState = 16, kPauseChoiceSlot = 17;
  constexpr uint32_t kPauseRowGroups[7] = {0x67D16D27, 0x8A139936, 0x8D0D485A, 0xF8A9F905, 0x29150F3E, 0x8DB964AC, 0x53560006};
  constexpr auto kPauseVisual = pause::kVisualOrder; // Phones: CONTROLLER last, hidden
  constexpr uint32_t kPauseBox = 0xF73595A0, kPauseBoxLeft = 0x778A36F5, kPauseBoxRight = 0x97B856AC;

  // Last vibration value (native 9:147)
  std::atomic<int> g_vibration_value{-1};

  int g_pause_unlight = -1, g_pause_light = -1; // PauseHighlight

  int PausePos(int row)
  {
    for (int i = 0; i < 7; ++i)
    {
      if (kPauseVisual[i] == row)
        return i;
    }

    return -1;
  }

  bool PauseRowShown(uint8_t *base, uint32_t vm, int row)
  {
    if (pause::RowHidden(row))
      return false; // Phones: CONTROLLER and VIBRATION

    if (row == 6)
      return true; // Custom VIDEO row

    const int first = Slot(base, vm, kPauseFirst), count = Slot(base, vm, kPauseCount);
    return row >= first && row < first + count;
  }

  void PauseHit(PPCContext &ctx, uint8_t *base, uint32_t vm, float x, float y, Job &job)
  {
    const int state = Slot(base, vm, kPauseState);

    if (state == 2)
    {
      float gx = 0, gy = -0.038f, lx = 0.362f, ly = 0.667f, rx = 0.627f, ry = 0.667f;
      ObjectXY(ctx, base, kPauseBox, gx, gy);
      ObjectXY(ctx, base, kPauseBoxLeft, lx, ly);
      ObjectXY(ctx, base, kPauseBoxRight, rx, ry);

      if (std::fabs(y - (gy + ly - 0.012f)) <= 0.045f && x >= gx + lx - 0.15f && x <= gx + rx + 0.15f)
      {
        job.kind = Kind::kPauseChoice;
        job.target = std::fabs(x - (gx + lx)) <= std::fabs(x - (gx + rx)) ? 0 : 1;
      }

      return;
    }

    if (state != 1)
      return;

    std::string where;

    for (int row = 0; row < 7; ++row)
    {
      float gx, gy;

      if (!PauseRowShown(base, vm, row) || !ObjectXY(ctx, base, kPauseRowGroups[row], gx, gy))
        continue;

      const float cy = gy + 0.433f, x0 = gx + 0.426f, x1 = gx + 0.934f;
      where += std::format(" {}:{:.3f}", row, cy);

      if (std::fabs(y - cy) <= 0.025f && x >= x0 - 0.02f && x <= x1 + 0.02f)
      {
        job.kind = Kind::kPauseRow;
        job.target = row;
        job.action = kSelect; // Select on tap
        break;
      }
    }

    REXLOG_INFO("[sst-touch] pause menu: state {}, cursor {}, rows{}", state, Slot(base, vm, kPauseCursor), where);
  }

  int PauseEvent(uint8_t *base, uint32_t vm)
  {
    if (++g_job.steps > 16)
      return Done("gave up"), -1;

    const int state = Slot(base, vm, kPauseState), choice = Slot(base, vm, kPauseChoiceSlot);
    int cursor = Slot(base, vm, kPauseCursor);

    switch (g_job.kind)
    {
    case Kind::kBack:
      Done("Back");
      return 5;

    case Kind::kPauseRow:
    {
      if (state != 1)
        return Done("the list is not up"), -1;

      // Jump directly to the tapped row
      if (g_job.action == kSelect && cursor != g_job.target)
      {
        SetSlotNumber(base, vm, kPauseCursor, float(g_job.target), false);

        // Update the highlight manually
        g_pause_unlight = cursor;
        g_pause_light = g_job.target;
        cursor = g_job.target;
      }

      if (cursor == g_job.target)
      {
        // Save action and target before Done clears the job
        const bool choose = g_job.action == kSelect;
        const int target = g_job.target;
        Done(choose ? "selected" : "moved");

        // VIBRATION (row 3) toggles with left / right, not select
        return choose ? (target == 3 ? 3 : 4) : -1;
      }

      const int from = PausePos(cursor), to = PausePos(g_job.target);
      return from < 0 || to < 0 ? (Done("row not in the order"), -1) : to > from ? 1
                                                                                 : 0;
    }

    case Kind::kPauseChoice:
      if (state != 2)
        return Done("the yes / no box closed"), -1;

      if (choice == g_job.target)
        return Done("chosen"), 4;

      return 2; // Toggle choice

    default:
      return Done(nullptr), -1;
    }
  }

  int g_pause_phase = 0; // 1: skip a frame after each event

  // Move the highlight manually using off / on keys (native 4:10)
  void PauseHighlight(PPCContext &ctx, uint8_t *base)
  {
    constexpr uint32_t kOff = 0x7489CC95u, kOn = 0xB60DDF33u;
    const int from = std::exchange(g_pause_unlight, -1), to = std::exchange(g_pause_light, -1);

    if (from < 0 || to < 0 || from == to || from >= 7 || to >= 7)
      return;

    const uint32_t off[4] = {kPauseRowGroups[from], kOn, kOff, 1}, on[4] = {kPauseRowGroups[to], kOff, kOn, 0};
    const uint8_t types[4] = {kHash, kHash, kHash, kInt};
    controls::SceneCall(ctx, base, sub_82282AA0, off, types, 4);
    controls::SceneCall(ctx, base, sub_82282AA0, on, types, 4);
    REXLOG_INFO("[sst-touch] pause menu: highlight moved from row {} to row {}", from, to);
  }

  // Handle pause menu input under g_mutex (true: handled)
  bool PauseAfterNative(PPCContext &ctx, uint8_t *base, const Pending &p, int64_t now)
  {
    if (p.screen == kPause)
    {
      if (p.id != kNativeChannelInput || !p.result)
        return true;

      // Keep the cursor visible
      HoldCursor(ctx, base, kPause, kPauseCursorGroup, false);

      if (g_pause_phase == 1)
      {
        g_pause_phase = 0;
        return true;
      }

      if (g_job.kind == Kind::kNone)
        TakeTap(ctx, base, p.vm, p.screen, 0);

      if (g_job.kind == Kind::kNone || g_job.screen != kPause)
        return true;

      const int event = PauseEvent(base, p.vm);
      PauseHighlight(ctx, base);
      const uint32_t e = event >= 0 ? ArrayElem(base, p.vm, kPauseEvents, event) : 0;

      if (e)
      {
        Store32(base, p.result, Load32(base, e));
        Store32(base, p.result + 4, Load32(base, e + 4));
        g_pause_phase = 1;
      }

      return true;
    }

    return false;
  }
}
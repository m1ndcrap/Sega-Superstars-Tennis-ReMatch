// Touch menus: Planet Superstar mission list

#include "menu/touch/touch_menus_internal.h"

namespace sst::menu::touch_menus::detail
{
  constexpr int kMissionRow = 1, kMissionTop = 2, kMissionLast = 4, kMissionCount = 18;
  constexpr float kMissionX0 = 0.085f, kMissionX1 = 0.475f, kMissionY0 = 0.169f, kMissionPitch = 0.0833f, kMissionTile = 0.064f;
  constexpr float kMissionBarX = 0.494f, kMissionBarY0 = 0.172f, kMissionBarY1 = 0.817f; // Layout x, frame y
  std::atomic<uint32_t> g_mission_module{0};
  std::atomic<int64_t> g_mission_ms{0};                                                       // Last menu read
  std::atomic<int> g_mission_top{0}, g_mission_last{7}, g_mission_count{0}, g_mission_row{0}; // Cached slots
  std::atomic<int> g_mission_target{-1};                                                      // Target mission (-1: none)
  std::atomic<bool> g_mission_select{false};                                                  // Select on arrival
  std::atomic<int64_t> g_mission_job_ms{0};

  // Scroll directly using a cursor step, restore on sound (7:1), then refresh mission state
  constexpr float kMissionBarHalfWidth = 0.020f; // Frame heights
  std::atomic<int> g_mission_scroll_to{-1};      // Target top row
  std::atomic<int64_t> g_mission_scroll_ms{0};
  std::atomic<int> g_mission_restore_row{-1}; // Saved cursor row
  std::atomic<uint32_t> g_mission_restore_vm{0};
  std::atomic<bool> g_mission_refresh{false}; // Refresh cursor state

  bool MissionMenuUp()
  {
    return g_mission_module.load(std::memory_order_relaxed) && NowMs() - g_mission_ms.load(std::memory_order_relaxed) < 500;
  }

  // Select the tapped mission tile
  bool MissionTap(float x, float y)
  {
    // Phones: scale tiles around their centres
    const float grow = kMissionTile * (listrows::MissionRowScale() - 1.0f), y0 = kMissionY0 - 0.5f * grow, tile = std::min(kMissionTile + grow, kMissionPitch);

    if (!MissionMenuUp() || x < kMissionX0 || x > kMissionX1 || y < y0)
      return false;

    const int row = int((y - y0) / kMissionPitch);

    if (row < 0 || row > g_mission_last.load() || y - y0 - float(row) * kMissionPitch > tile)
      return false;

    const int target = g_mission_top.load() + row;

    if (target >= g_mission_count.load())
      return false;

    // Highlight and select with one tap
    const bool pick = true;
    g_mission_select = pick;
    g_mission_target = target;
    g_mission_job_ms = NowMs();
    REXLOG_INFO("[sst-touch] missions: tap at {:.3f}, {:.3f} -> mission {} (row {}){}; cursor row {} top {} last {} count {}", x, y, target, row, pick ? ", picked" : ", highlighted", g_mission_row.load(), g_mission_top.load(), g_mission_last.load(), g_mission_count.load());
    return true;
  }

  // Restore cursor row after scrolling
  void MissionRestoreRow(uint8_t *base, uint32_t vm)
  {
    const int row = g_mission_restore_row.exchange(-1);

    if (row >= 0 && vm == g_mission_restore_vm.load())
      Store32(base, Load32(base, vm + kVmValues) + 4 * uint32_t(kMissionRow), uint32_t(row));
  }

  // Menu input (3:6): handle mission selection and scrolling
  void MissionRead(uint8_t *base, uint32_t vm, uint32_t result)
  {
    MissionRestoreRow(base, vm); // Fallback if sound was missed
    const int row = Slot(base, vm, kMissionRow), top = Slot(base, vm, kMissionTop), last = Slot(base, vm, kMissionLast), count = Slot(base, vm, kMissionCount);
    const int64_t now = NowMs();
    g_mission_ms = now;
    g_mission_top = top;
    g_mission_row = row;
    g_mission_last = std::clamp(last, 0, 7);
    g_mission_count = count;

    if (count > last + 1 && count > 0)
      touch::MenuScrollBarFrame(kMissionBarX, kMissionBarY0, kMissionBarY1, float(top) / float(count), float(last + 1) / float(count), true, kMissionBarHalfWidth);

    // Scroll directly to the target top row
    if (g_mission_scroll_to.load() >= 0 && !Load32(base, result))
    {
      const int want = g_mission_scroll_to.exchange(-1);
      const int span = count - (last + 1);

      if (want != top && span > 0 && want <= span && row >= 0 && row <= last)
      {
        const bool up = want < top;
        const uint32_t values = Load32(base, vm + kVmValues);
        Store32(base, values + 4 * uint32_t(kMissionRow), uint32_t(up ? 0 : last));
        Store32(base, values + 4 * uint32_t(kMissionTop), uint32_t(up ? want + 1 : want - 1));
        g_mission_restore_vm = vm;
        g_mission_restore_row = row;
        g_mission_refresh = true;
        Store32(base, result, up ? kUp : kDown);
        Store32(base, result + 4, kTypeHash);
        REXLOG_INFO("[sst-touch] missions: scroll bar -> top {} (was {}, cursor row {})", want, top, row);
      }

      return;
    }

    // Refresh mission state with a cursor step after dragging
    if (g_mission_refresh.load() && now - g_mission_scroll_ms.load() > 150 && g_mission_scroll_to.load() < 0 && !Load32(base, result) && last >= 1)
    {
      g_mission_refresh = false;
      const bool from_above = row > 0;
      Store32(base, Load32(base, vm + kVmValues) + 4 * uint32_t(kMissionRow), uint32_t(from_above ? row - 1 : row + 1));
      Store32(base, result, from_above ? kDown : kUp);
      Store32(base, result + 4, kTypeHash);
      return;
    }

    const int target = g_mission_target.load();

    if (target < 0 || Load32(base, result))
      return;

    if (now - g_mission_job_ms.load() > 4000)
    {
      g_mission_target = -1;
      return;
    }

    int cur = row + top;
    uint32_t event = 0;

    // Move cursor (E4F22A51, native 4:10) beside the target so one step updates mission details
    if (const int want = target - top; std::abs(cur - target) > 1 && last >= 1 && want >= 0 && want <= last)
    {
      const int from = want > 0 ? want - 1 : 1;
      Store32(base, Load32(base, vm + kVmValues) + 4 * uint32_t(kMissionRow), uint32_t(from));
      cur = top + from;
    }

    if (cur < target)
      event = kDown;
    else if (cur > target)
      event = kUp;
    else
    {
      event = g_mission_select.load() ? kSelect : 0;
      g_mission_target = -1;
    }

    if (event)
    {
      REXLOG_INFO("[sst-touch] missions: {} (cursor row {} top {} last {} count {}, target {})", event == kDown ? "down" : event == kUp ? "up"
                                                                                                                                        : "select",
                  row, top, last, count, target);

      Store32(base, result, event);
      Store32(base, result + 4, kTypeHash);
    }
  }
}
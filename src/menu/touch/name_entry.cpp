// Touch menus: tournament name entry

#include "menu/touch/touch_menus_internal.h"

namespace sst::menu::touch_menus::detail
{
  constexpr uint32_t kNamePanels[2] = {0x9136D29Fu, 0x43A52550u};
  constexpr int16_t kNameCursorSlot = 4;
  constexpr float kNameRowY[6] = {0.376f, 0.440f, 0.506f, 0.569f, 0.639f, 0.715f};
  constexpr float kNameColX0 = 0.124f, kNameColStep = 0.0358f;
  std::atomic<uint32_t> g_name_module{0};
  std::atomic<int64_t> g_name_ms{0};
  std::atomic<float> g_name_panel_x{0.214f}, g_name_panel_y{0.0f};
  std::atomic<int> g_name_target{-1}; // Target cell (row * 10 + col)
  std::atomic<int64_t> g_name_job_ms{0};
  std::atomic<int> g_name_steps{0};

  // Map cells to keys, including wide keys in rows 4-5
  int NameKey(int cell)
  {
    const int row = cell / 10, col = cell % 10;

    if (row == 4)
      return 40 + (col <= 1 ? 0 : col <= 6 ? 1
                                           : 2);

    return row == 5 ? 50 : cell;
  }

  bool NameEntryUp()
  {
    return g_name_module.load(std::memory_order_relaxed) && NowMs() - g_name_ms.load(std::memory_order_relaxed) < 500;
  }

  // Select tapped key; ignore taps outside the keyboard
  bool NameEntryTap(float x, float y)
  {
    if (!NameEntryUp())
      return false;

    const float lx = x - g_name_panel_x.load(), ly = y - g_name_panel_y.load();
    int row = -1;

    for (int r = 0; r < 6; ++r)
    {
      if (std::fabs(ly - kNameRowY[r]) <= 0.034f)
        row = r;
    }

    const float c = (lx - kNameColX0) / kNameColStep;

    if (row < 0 || c < -0.6f || c > 9.6f)
    {
      REXLOG_INFO("[sst-touch] name entry: tap at {:.3f}, {:.3f} (panel {:.3f}, {:.3f}) beside the keys", x, y, lx, ly);
      return true;
    }

    const int cell = row * 10 + std::clamp(int(std::lround(c)), 0, 9);
    g_name_target = cell;
    g_name_steps = 0;
    g_name_job_ms = NowMs();
    REXLOG_INFO("[sst-touch] name entry: tap at {:.3f}, {:.3f} -> row {} col {} (key {})", x, y, row, cell % 10, NameKey(cell));
    return true;
  }

  void NameEntryRead(PPCContext &ctx, uint8_t *base, uint32_t vm, uint32_t result)
  {
    g_name_ms = NowMs();

    // 1P panel: leftmost visible panel
    float best = 9;

    for (uint32_t panel : kNamePanels)
    {
      const uint32_t state = ObjectState(ctx, base, panel);

      if (!state || *GuestPtr(base, state + 0xB) == 0)
        continue;

      const float px = LoadF(base, state + kStateX), py = LoadF(base, state + kStateY);

      if (std::isfinite(px) && std::isfinite(py) && px < best && px > -0.3f && px < 0.8f)
      {
        best = px;
        g_name_panel_x = px;
        g_name_panel_y = py;
      }
    }

    const int target = g_name_target.load();

    if (target < 0 || Load32(base, result))
      return;

    const int cur = ArrayInt(base, vm, kNameCursorSlot, 0);

    if (cur < 0 || cur >= 60 || NowMs() - g_name_job_ms.load() > 5000 || ++g_name_steps > 40)
    {
      REXLOG_INFO("[sst-touch] name entry: stopped (cursor {}, {} steps)", cur, g_name_steps.load());
      g_name_target = -1;
      return;
    }

    uint32_t event;
    const int cr = cur / 10, tr = target / 10;

    if (NameKey(cur) == NameKey(target))
      event = kSelect;
    else if (cr != tr)
      event = tr > cr ? kDown : kUp;
    else
      event = target % 10 > cur % 10 ? kRight : kLeft;

    if (event == kSelect)
      g_name_target = -1;

    REXLOG_INFO("[sst-touch] name entry: {} (cursor {}, target {})", event == kSelect ? "select" : event == kUp ? "up"
                                                                                               : event == kDown ? "down"
                                                                                               : event == kLeft ? "left"
                                                                                                                : "right",
                cur, target);

    Store32(base, result, event);
    Store32(base, result + 4, kTypeHash);
  }
}
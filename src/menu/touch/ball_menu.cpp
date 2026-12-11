// Touch menus: the ball games list

#include "menu/touch/touch_menus_internal.h"

namespace sst::menu::touch_menus::detail
{
  constexpr int kBallMenuCursor = 19;
  constexpr float kBallMenuX0 = 0.055f, kBallMenuX1 = 0.445f, kBallMenuTileH = 0.064f;
  constexpr float kBallMenuY[8] = {0.167f, 0.247f, 0.326f, 0.412f, 0.496f, 0.578f, 0.658f, 0.742f};
  std::atomic<uint32_t> g_ball_menu_module{0};
  std::atomic<int64_t> g_ball_menu_ms{0};
  std::atomic<int> g_ball_menu_target{-1};
  std::atomic<int64_t> g_ball_menu_job_ms{0};

  bool BallMenuUp()
  {
    return g_ball_menu_module.load(std::memory_order_relaxed) && NowMs() - g_ball_menu_ms.load(std::memory_order_relaxed) < 500;
  }

  bool BallMenuTap(float x, float y)
  {
    if (!BallMenuUp() || x < kBallMenuX0 || x > kBallMenuX1)
      return false;

    const float grow = 0.5f * kBallMenuTileH * (listrows::BallRowScale() - 1.0f); // phones' tiles taller about their centres

    for (int i = 0; i < 8; ++i)
    {
      if (y >= kBallMenuY[i] - 0.008f - grow && y <= kBallMenuY[i] + kBallMenuTileH + 0.008f + grow)
      {
        g_ball_menu_target = i;
        g_ball_menu_job_ms = NowMs();
        REXLOG_INFO("[sst-touch] ball games: tap at {:.3f}, {:.3f} -> game {}", x, y, i);
        return true;
      }
    }

    return false;
  }

  void BallMenuRead(uint8_t *base, uint32_t vm, uint32_t result)
  {
    g_ball_menu_ms = NowMs();
    const int target = g_ball_menu_target.load();

    if (target < 0 || Load32(base, result))
      return;

    if (NowMs() - g_ball_menu_job_ms.load() > 4000)
    {
      g_ball_menu_target = -1;
      return;
    }

    int cur = Slot(base, vm, kBallMenuCursor);

    // A tap picks at once: the cursor (4:19 858AD356) is put beside the tapped tile so one move brings it there (the script updates the tile's picture / scores) and the select comes the next frame)
    if (std::abs(cur - target) > 1 && target >= 0 && target <= 7)
    {
      const int from = target > 0 ? target - 1 : 1;
      SetSlotNumber(base, vm, kBallMenuCursor, float(from), false);
      cur = from;
    }

    const uint32_t event = cur < target ? kDown : cur > target ? kUp
                                                               : kSelect;

    if (event == kSelect)
      g_ball_menu_target = -1;

    REXLOG_INFO("[sst-touch] ball games: {} (cursor {}, target {})", event == kDown ? "down" : event == kUp ? "up"
                                                                                                            : "select",
                cur, target);
    Store32(base, result, event);
    Store32(base, result + 4, kTypeHash);
  }
}
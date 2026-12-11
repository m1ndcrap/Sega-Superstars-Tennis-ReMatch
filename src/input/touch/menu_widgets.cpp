// Touch controls: menu widgets

#include "input/touch/touch_controls_internal.h"

namespace sst::input::touch::detail
{
  ScrollBar g_scroll_bar; // g_mutex
  std::atomic<ScrollHandler> g_scroll_handler{nullptr};

  bool ScrollBarShownLocked()
  {
    return NowMsEarly() - g_scroll_bar.ms < 300 && g_scroll_bar.size < 1.0f;
  }
  std::atomic<bool> g_menu_back{false};
  std::atomic<float> g_back_lx{0.262f}, g_back_ly{0.895f}; // Default Back position
  std::atomic<int64_t> g_main_menu_ms{0};                  // Last main menu input frame
  std::atomic<bool> g_main_menu_up{false};                 // Main menu script active
  std::atomic<int64_t> g_no_back_ms{0};                    // Last dialog input frame
  std::atomic<int64_t> g_confirm_ms{0};                    // Last Confirm frame
  PlaceRings g_place_rings;                                // g_mutex
  PosArrows g_pos_arrows;                                  // g_mutex
  ResultButtons g_result_buttons;                          // g_mutex
  std::atomic<SliderFn> g_slider_handler{nullptr};
  std::atomic<PanHandler> g_pan_handler{nullptr};
  std::atomic<float> g_back_fy{-1.0f}; // Custom Back height (< 0: top left)

  float BackFy()
  {
    const float fy = g_back_fy.load(std::memory_order_relaxed);
    return fy < 0 ? kBackTopFy : fy;
  }

  // Court intro music bar (mainhud 3:18): arrows change tracks instead of skipping.
  // 16:9 positions: previous x 0.507, next x 0.914, y 0.80.
  std::atomic<int64_t> g_music_bar_ms{0};
  std::atomic<int> g_music_step{0};
  std::atomic<float> g_title_lx{0.5f}, g_title_ly{0.9f}, g_title_alpha{0.0f}; // TitleTextFrame
  std::atomic<int64_t> g_title_ms{0};

  float ConfirmBtnFx()
  {
    return kConfirmBtnRight - kConfirmBtnHw / g_frame_aspect.load(std::memory_order_relaxed);
  }

  bool MenuConfirmShown()
  {
    return NowMs() - g_confirm_ms.load(std::memory_order_relaxed) < 300;
  }

  bool MenuBackShown()
  {
    // Hide Back on the main menu and dialogs
    if (g_main_menu_up.load(std::memory_order_relaxed) || NowMs() - g_no_back_ms.load(std::memory_order_relaxed) < 400)
      return false;

    // Phones: hide Back when Confirm or TOUCH CONTROLS is shown
    if (sst::menu::video::kPhone && (MenuConfirmShown() || HelpShown()))
      return false;

    // Phones: pause menus use their own navigation
    const bool pause = InMatch() && PauseMenuUp();

    if (pause && sst::menu::video::kPhone)
      return false;

    return (g_menu_back.load(std::memory_order_relaxed) || pause) && (pause || NowMs() - g_main_menu_ms.load(std::memory_order_relaxed) > 400);
  }
}
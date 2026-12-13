// Touch controls: shared state (fingers, handlers, the screen showing) and frame / layout coordinates

#include "input/touch/touch_controls_internal.h"


namespace sst::input::touch::detail
{
  int64_t NowMsEarly()
  {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
  }

  int64_t NowMs()
  {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
  }

  std::atomic<int> g_screen{int(Screen::kBoot)};
  std::atomic<TapHandler> g_tap_handler{nullptr};
  std::atomic<SwipeHandler> g_swipe_handler{nullptr};
  std::atomic<int64_t> g_tap_screen_ms{0}; // the last frame a menu that handles taps read input (no pad while recent)

  std::mutex g_mutex;
  std::unordered_map<SDL_FingerID, Finger> g_fingers;
  std::atomic<float> g_frame_aspect{16.0f / 9.0f};
  std::mutex g_font_mutex;
  OverlayFont g_font; // (g_font_mutex: the game's font for the overlay's text)
  std::atomic<bool> g_watching{false};
  // A controller is connected but the screen was touched after it was last used: touch plays (and the pad shows) until the pad is used again
  std::atomic<bool> g_touch_preferred{false};
  std::atomic<bool> g_physical_pad{false};
  std::atomic<bool> g_driver_made{false};

  bool OnPhone()
  {
#if (defined(__APPLE__) && TARGET_OS_IPHONE) || defined(__ANDROID__)
    return true;
#else
    return false;
#endif
  }

  std::string Mode()
  {
    return Lower(sst::cvars::touch_controls.Get());
  }

  // Window (0..1) -> frame coordinates: the frame sits centred and letterboxed in the window
  void ToFrame(SDL_WindowID window_id, float wx, float wy, float &fx, float &fy)
  {
    int w = 0, h = 0;

    if (SDL_Window *window = SDL_GetWindowFromID(window_id))
      SDL_GetWindowSizeInPixels(window, &w, &h);

    const float window_aspect = w > 0 && h > 0 ? float(w) / float(h) : 16.0f / 9.0f;
    const float frame_aspect = g_frame_aspect.load(std::memory_order_relaxed);

    if (window_aspect > frame_aspect)
    {
      const float span = frame_aspect / window_aspect;
      fx = (wx - (1.0f - span) * 0.5f) / span;
      fy = wy;
    }
    else
    {
      const float span = window_aspect / frame_aspect;
      fx = wx;
      fy = (wy - (1.0f - span) * 0.5f) / span;
    }
  }

  // Button centres for the frame's shape: the layout is made for 16:9; on a wider frame controls keep their distance from the edges (in frame heights)
  float LayoutX(float x)
  {
    const float aspect = g_frame_aspect.load(std::memory_order_relaxed);
    const float from_edge = (x < 0.5f ? x : 1.0f - x) * (16.0f / 9.0f) / aspect;
    return x < 0.5f ? from_edge : 1.0f - from_edge;
  }

  // 16:9 layout x -> the frame's x
  float FrameX(float lx)
  {
    const float aspect = g_frame_aspect.load(std::memory_order_relaxed);
    return 0.5f + (lx - 0.5f) * (16.0f / 9.0f) / aspect;
  }

  // PARTNER only in doubles (the menus say which: menu/touch_menus.cpp)
  std::atomic<bool> g_doubles{false};

  // A ball game being played (its stadium; -1 none): no SUPERSTAR, PARTNER or camera there, and its own shot buttons - Sonic (6) none, Virtua Squad (5) TOPSPIN only, the others both
  std::atomic<int> g_ball_game{-1};

  bool Shown(const Button &b)
  {
    const int ball = g_ball_game.load(std::memory_order_relaxed);

    if (ball >= 0 && !g_editing.load())
    {
      if (b.shape == kStar || b.shape == kPartner)
        return false;

      // (no camera views in the ball games)
      if (b.shape == kCamera)
        return false;

      if (ball == 6 && (b.shape == kCross || b.shape == kSquare))
        return false;

      // (Virtua Squad 5 and Space Harrier 4: one shot button, the green one)
      if ((ball == 5 || ball == 4) && b.shape == kSquare)
        return false;
    }

    const bool doubles = g_doubles.load(std::memory_order_relaxed);

    // (doubles matches have one camera view)
    if (b.shape == kCamera && doubles && !g_editing.load())
      return false;

    return b.shape != kPartner || doubles;
  }

  // Virtua Squad (5) aims like the Wii pointer: no stick; the newest finger off the buttons is the pointer (Role::kPoint), read by PointAim
  bool PointMode()
  {
    return sst::cvars::touch_point_aim.Get() && g_ball_game.load(std::memory_order_relaxed) == 5 && !g_editing.load();
  }
}
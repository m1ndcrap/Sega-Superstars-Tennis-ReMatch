// Touch controls: layout editor

#include "input/touch/touch_controls_internal.h"

namespace sst::input::touch::detail
{
  // Drag to move, pinch to resize, confirm to save, or cancel to restore.
  // Game input is disabled while editing.
  std::atomic<bool> g_editing{false};
  Spot g_edit_backup[kSpots]; // g_layout_mutex
  int g_edit_selected = -1;   // g_mutex: last selected control

  std::unordered_map<SDL_FingerID, EditFinger> g_edit_fingers; // g_mutex
  float g_pinch_distance = 0, g_pinch_scale = 1;               // g_mutex: initial pinch state

  void EndLayoutEdit(bool keep)
  {
    {
      std::lock_guard lock(g_layout_mutex);

      if (!keep)
        std::copy(std::begin(g_edit_backup), std::end(g_edit_backup), g_layout);
    }

    g_edit_fingers.clear();
    g_edit_selected = -1;
    g_editing.store(false);
    REXLOG_INFO("[sst-input] touch layout editor closed: {}", keep ? "changes kept" : "changes discarded");

    if (keep)
      SaveLayout();
  }

  // Handle editor touches with g_mutex held
  void EditEvent(const SDL_Event *e, float fx, float fy)
  {
    const float aspect = g_frame_aspect.load(std::memory_order_relaxed);
    const SDL_FingerID id = e->tfinger.fingerID;

    if (e->type == SDL_EVENT_FINGER_DOWN)
    {
      // Confirm / cancel buttons
      for (auto [x, keep] : {std::pair{kEditKeepX, true}, std::pair{kEditDiscardX, false}})
      {
        const float dx = (fx - FrameX(x)) * aspect, dy = fy - kEditButtonsY;

        if (dx * dx + dy * dy < (kEditButtonRadius * 1.4f) * (kEditButtonRadius * 1.4f))
        {
          EndLayoutEdit(keep);
          return;
        }
      }

      // Second finger resizes the selected control
      if (!g_edit_fingers.empty() && g_edit_selected >= 0)
      {
        const auto it = g_fingers.find(g_edit_fingers.begin()->first); // First finger's position

        if (it != g_fingers.end())
        {
          const float dx = (fx - it->second.x) * aspect, dy = fy - it->second.y;
          g_pinch_distance = std::max(0.02f, std::sqrt(dx * dx + dy * dy));
          g_pinch_scale = SpotOf(size_t(g_edit_selected)).scale;
        }

        g_edit_fingers[id] = EditFinger{};
        return;
      }

      // Find the touched control, including PARTNER
      int best = -1;
      float best_d = 1e9f;

      for (size_t i = 0; i < kSpots; ++i)
      {
        const Spot sp = SpotOf(i);
        const float dx = (fx - LayoutX(sp.x)) * aspect, dy = fy - sp.y;
        const float d = std::sqrt(dx * dx + dy * dy);

        if (d < SpotRadius(i, sp) * 1.3f && d < best_d)
          best = int(i), best_d = d;
      }

      EditFinger ef;

      if (best >= 0)
      {
        const Spot sp = SpotOf(size_t(best));
        ef.spot = best;
        ef.grab_dx = fx - LayoutX(sp.x);
        ef.grab_dy = fy - sp.y;
        g_edit_selected = best;
      }

      g_edit_fingers[id] = ef;
      return;
    }

    if (e->type == SDL_EVENT_FINGER_UP || e->type == SDL_EVENT_FINGER_CANCELED)
    {
      g_edit_fingers.erase(id);
      g_pinch_distance = 0;
      return;
    }

    // Two fingers resize; one finger moves
    const auto me = g_edit_fingers.find(id);

    if (me == g_edit_fingers.end())
      return;

    if (g_edit_fingers.size() >= 2 && g_edit_selected >= 0 && g_pinch_distance > 0)
    {
      float pts[2][2];
      int k = 0;

      for (const auto &[fid, ef] : g_edit_fingers)
      {
        const auto it = g_fingers.find(fid);

        if (it != g_fingers.end() && k < 2)
          pts[k][0] = it->second.x, pts[k][1] = it->second.y, ++k;
      }

      if (k == 2)
      {
        const float dx = (pts[0][0] - pts[1][0]) * aspect, dy = pts[0][1] - pts[1][1];
        const float scale = std::clamp(g_pinch_scale * std::sqrt(dx * dx + dy * dy) / g_pinch_distance, kMinScale, kMaxScale);
        std::lock_guard lock(g_layout_mutex);
        g_layout[g_edit_selected].scale = scale;
      }

      return;
    }

    if (me->second.spot >= 0)
    {
      const float x = std::clamp(FromFrameX(fx - me->second.grab_dx), 0.02f, 0.98f);
      const float y = std::clamp(fy - me->second.grab_dy, 0.05f, 0.95f);
      std::lock_guard lock(g_layout_mutex);
      g_layout[me->second.spot].x = x;
      g_layout[me->second.spot].y = y;
    }
  }

  // Requires g_mutex
  void BeginLayoutEditLocked()
  {
    if (g_editing.load())
      return;

    {
      std::lock_guard layout(g_layout_mutex);
      std::copy(std::begin(g_layout), std::end(g_layout), g_edit_backup);
    }

    g_edit_fingers.clear();
    g_edit_selected = -1;
    g_presses.clear();

    for (auto &[id, f] : g_fingers)
      f.role = Role::kNone; // Ignore existing touches

    g_editing.store(true);
    REXLOG_INFO("[sst-input] touch layout editor opened");
  }
}
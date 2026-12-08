// Touch menus: options, settings, records, achievements, audio and high scores

#include "menu/touch/touch_menus_internal.h"

namespace sst::menu::touch_menus::detail
{
  // High scores (CFEB5C3B): slot 4 holds the first place; 20 places, 5 per page, with wrapping and scrollbar paging.
  constexpr int16_t kHsTopSlot = 4;
  constexpr int kHsPage = 5, kHsPlaces = 20, kHsPages = kHsPlaces / kHsPage;
  constexpr float kHsArrowHalfW = 0.13f, kHsUpY0 = 0.07f, kHsUpY1 = 0.215f, kHsDownY0 = 0.765f, kHsDownY1 = 0.90f; // Arrow hit areas
  std::atomic<int64_t> g_hs_ms{0};
  std::atomic<int> g_hs_target{-1};
  std::atomic<int64_t> g_hs_job_ms{0};
  constexpr int16_t kAudioCursor = 2, kAudioCount = 13, kSaveLoadCursor = 3, kControllerCursor = 1; // Controller: 0 TYPE, 1 VIBRATION
  constexpr float kGameFirst = 0.333f, kGameStep = 0.087f, kGameHalf = 0.040f, kGameValueX0 = 0.53f, kGameValueMid = 0.676f;
  constexpr float kListBarX = 0.091f, kListBarY0 = 0.246f, kListBarY1 = 0.789f, kListThumb = 0.12f;
  constexpr int kRecordsMax = 76;
  std::atomic<uint32_t> g_records_module{0}, g_ach_module{0};
  std::atomic<int> g_list_target{-1}, g_list_max{0};
  std::atomic<int64_t> g_list_ms{0}, g_list_job_ms{0};
  std::atomic<int64_t> g_records_ms{0}; // Last RECORDS read; left / right changes CAREER / ONLINE PLAY pages

  // AUDIO: slots 4 (music) and 6 (effects), floats 0-100. Drag sets volume using a left step.
  constexpr float kAudioX0 = 0.600f, kAudioX1 = 0.788f, kAudioGrab = 0.012f;
  constexpr int16_t kAudioVolume[2] = {4, 6};
  std::atomic<int> g_audio_row{-1}, g_audio_value{-1};
  std::atomic<int64_t> g_audio_ms{0};

  int GameCursor(uint8_t *base, uint32_t vm, int screen)
  {
    return Slot(base, vm, screen == kAudio ? kAudioCursor : screen == kController ? kControllerCursor
                                                                                  : kSaveLoadCursor);
  }

  // Handle taps on game settings pages
  void GameHit(uint8_t *base, uint32_t vm, int screen, float x, float y, Job &job)
  {
    if (screen == kController)
    {
      // Move cursor to TYPE A-D or VIBRATION; cycle type or toggle vibration.
      if (x > 0.45f && x < 1.0f && y > 0.12f && y < 0.40f)
        job.kind = Kind::kGameRow, job.target = 0, job.action = x < 0.714f ? kLeft : kRight;
      else if (x > 0.45f && x < 1.0f && y > 0.70f && y < 0.86f)
        job.kind = Kind::kGameRow, job.target = 1, job.action = kRight;
    }
    else if (screen == kHiscores)
    {
      // HiScore.DAT arrows (47AB0533 / D7AF98FE) turn pages; no post-game scrollbar.
      if (std::fabs(x - 0.5f) < kHsArrowHalfW && y > kHsUpY0 && y < kHsUpY1)
        job.kind = Kind::kGameAction, job.action = kUp;
      else if (std::fabs(x - 0.5f) < kHsArrowHalfW && y > kHsDownY0 && y < kHsDownY1)
        job.kind = Kind::kGameAction, job.action = kDown;
      // Side arrows (0F558506 / 4A0E610F); larger hit areas on phones.
      else if (y > 0.33f && y < 0.67f && (x < 0.18f || x > 0.81f))
        job.kind = Kind::kGameAction, job.action = x < 0.5f ? kLeft : kRight;
    }
    else
    {
      const int rows = screen == kAudio ? std::clamp(Slot(base, vm, kAudioCount), 1, 4) : 3;
      const int cursor = GameCursor(base, vm, screen);

      for (int i = 0; i < rows && x > -0.25f && x < 0.95f; ++i)
      {
        if (std::fabs(y - (kGameFirst + kGameStep * float(i))) > kGameHalf)
          continue;

        const bool values = screen == kAudio || i == 0; // SAVE / LOAD: only AUTO SAVE has a value
        job.kind = Kind::kGameRow;
        job.target = i;

        if (values && x >= kGameValueX0)
          job.action = x < kGameValueMid ? kLeft : kRight; // Value arrows
        else if (i == cursor)
          job.action = values ? kRight : kSelect; // Selected row: cycle value or activate SAVE / LOAD
      }
    }

    REXLOG_INFO("[sst-touch] {}: tap at {:.3f}, {:.3f} -> {}", kScreenNames[screen], x, y, job.kind == Kind::kNone ? "nothing" : job.kind == Kind::kGameAction ? (job.action == kLeft ? "left" : job.action == kRight ? "right"
                                                                                                                                                                                             : job.action == kUp      ? "up"
                                                                                                                                                                                                                      : "down")
                                                                                                                                                               : std::format("row {}", job.target));
  }

  // Next game page event (0: none). Under g_mutex
  uint32_t GameEvent(uint8_t *base, uint32_t vm)
  {
    if (++g_job.steps > 12)
      return Done("gave up"), 0;

    switch (g_job.kind)
    {
    case Kind::kBack:
      Done("Back");
      return kBack;

    case Kind::kGameAction:
    {
      const uint32_t action = g_job.action;
      Done("done");
      return action;
    }

    case Kind::kGameRow:
    {
      const int cursor = GameCursor(base, vm, g_job.screen);

      if (cursor == g_job.target)
      {
        const uint32_t action = g_job.action;
        Done(action ? "done" : "moved");
        return action;
      }

      return g_job.target > cursor ? kDown : kUp;
    }

    default:
      return Done(nullptr), 0;
    }
  }

  // Next Settings event (0: none). Under g_mutex
  uint32_t SetEvent(uint8_t *base, uint32_t vm)
  {
    if (++g_job.steps > 16)
      return Done("gave up"), 0;

    switch (g_job.kind)
    {
    case Kind::kBack:
      Done("Back");
      return kBack;

    case Kind::kSetRow:
    {
      const int cursor = Slot(base, vm, kSetCursor);

      if (cursor == g_job.target)
        return Done("selected"), kSelect;

      return g_job.target > cursor ? kDown : kUp;
    }

    default:
      return Done(nullptr), 0;
    }
  }

  // RECORDS / ACHIEVEMENTS input (3:6): scrollbar and target position. Under g_mutex; true if handled.
  bool ListRead(uint8_t *base, uint32_t vm, uint32_t result, int list)
  {
    const int16_t pos_slot = list == 1 ? 0 : 2;

    if (list == 1)
      g_records_ms.store(NowMs(), std::memory_order_relaxed);
    const int max = list == 1 ? (Slot(base, vm, 1) ? kRecordsMax : 0) : std::clamp(Slot(base, vm, 1), 0, 200);
    const int pos = int(std::lround(SlotNumber(base, vm, pos_slot)));
    g_list_max.store(max, std::memory_order_relaxed);

    if (max <= 0)
      return false;

    g_list_ms.store(NowMs(), std::memory_order_relaxed);
    touch::MenuScrollBarFrame(kListBarX, kListBarY0, kListBarY1, float(pos) / float(max) * (1.0f - kListThumb), kListThumb, false);
    const int target = g_list_target.load();

    if (target < 0 || g_job.kind != Kind::kNone || Load32(base, result))
      return false;

    if (target == pos || NowMs() - g_list_job_ms.load() > 2000)
    {
      g_list_target = -1;
      return false;
    }

    // Step back from one row past the target to update the list and thumb.
    const bool up = target < max;
    SetSlotNumber(base, vm, pos_slot, float(up ? target + 1 : target - 1), false);
    Store32(base, result, up ? kUp : kDown);
    Store32(base, result + 4, kTypeHash);
    return true;
  }

  // Apply dragged volume under g_mutex; true if handled.
  bool AudioSliderRead(uint8_t *base, uint32_t vm, uint32_t result)
  {
    const int row = g_audio_row.load(), value = g_audio_value.load();

    if (row < 0 || value < 0 || g_job.kind != Kind::kNone || Load32(base, result))
      return false;

    if (NowMs() - g_audio_ms.load() > 2000)
    {
      g_audio_value = -1;
      return false;
    }

    const int cursor = Slot(base, vm, kAudioCursor);
    uint32_t event = 0;

    if (cursor != row)
      event = row > cursor ? kDown : kUp;
    else if (int(std::lround(SlotNumber(base, vm, kAudioVolume[row]))) != value)
    {
      SetSlotNumber(base, vm, kAudioVolume[row], float(value + 1), true);
      event = kLeft;
    }
    else
    {
      g_audio_value = -1;
      return false;
    }

    Store32(base, result, event);
    Store32(base, result + 4, kTypeHash);
    return true;
  }

  // Capture a volume slider on touch down and update it while dragging.
  bool OnSlider(float x, float y, bool down)
  {
    static int s_row = -1;

    if (down)
    {
      {
        std::lock_guard lock(g_mutex);

        if (NowMs() - g_last_read[kAudio] > 400 || g_job.kind != Kind::kNone)
          return false;
      }

      s_row = -1;

      for (int i = 0; i < 2; ++i)
      {
        if (std::fabs(y - (kGameFirst + kGameStep * float(i))) <= kGameHalf && x >= kAudioX0 - 0.011f - kAudioGrab && x <= kAudioX1 + 0.011f + kAudioGrab)
          s_row = i;
      }

      if (s_row < 0)
        return false;
    }

    if (s_row < 0)
      return false;

    const int value = std::clamp(int(std::lround((x - kAudioX0) / (kAudioX1 - kAudioX0) * 100.0f)), 0, 100);

    if (down || value != g_audio_value.load())
    {
      g_audio_row = s_row;
      g_audio_value = value;
      g_audio_ms = NowMs();

      if (down)
        REXLOG_INFO("[sst-touch] audio: {} slider -> {}", s_row == 0 ? "MUSIC VOLUME" : "SOUND EFFECTS", value);
    }

    return true;
  }

  void OnScrollBar(float f)
  {
    // VIDEO lists (Settings / pause)
    if (page::TouchScrollTo(f))
      return;

    // RECORDS / ACHIEVEMENTS scroll position
    if (NowMs() - g_list_ms.load(std::memory_order_relaxed) < 400)
    {
      const int max = g_list_max.load(std::memory_order_relaxed);
      g_list_target = std::clamp(int(std::lround(f * float(max))), 0, max);
      g_list_job_ms = NowMs();
      return;
    }

    // High scores: 20 places, 5 per page
    if (NowMs() - g_hs_ms.load(std::memory_order_relaxed) < 500)
    {
      g_hs_target = std::clamp(int(std::lround(f * float(kHsPages - 1))), 0, kHsPages - 1);
      g_hs_job_ms = NowMs();
      return;
    }

    if (!MissionMenuUp())
      return;

    const int count = g_mission_count.load(), last = g_mission_last.load(), top = g_mission_top.load();
    const int span = count - (last + 1);

    if (span <= 0)
      return;

    const int want = std::clamp(int(std::lround(f * float(span))), 0, span);
    g_mission_scroll_ms = NowMs();

    if (want == top && g_mission_scroll_to.load() < 0)
      return;

    g_mission_target = -1; // Cancel tile selection
    g_mission_scroll_to = want;
  }

  // High-score scrollbar paging under g_mutex; true if handled.
  bool HiscoresRead(uint8_t *base, uint32_t vm, uint32_t result)
  {
    const int top = Slot(base, vm, kHsTopSlot);
    g_hs_ms.store(NowMs(), std::memory_order_relaxed);

    if (const int target = g_hs_target.load(); target >= 0 && g_job.kind == Kind::kNone && !Load32(base, result))
    {
      const int page = top / kHsPage;

      if (page == target || NowMs() - g_hs_job_ms.load() > 3000)
        g_hs_target = -1;
      else
      {
        // Shortest path through wrapping pages
        const int down = (target - page + kHsPages) % kHsPages;
        const uint32_t event = down <= kHsPages - down ? kDown : kUp;
        REXLOG_INFO("[sst-touch] records: scroll bar -> page {} (on page {}): {}", target, page, event == kDown ? "down" : "up");
        Store32(base, result, event);
        Store32(base, result + 4, kTypeHash);
        return true;
      }
    }

    // No swipe paging; use arrow taps or scrollbar.
    return false;
  }
}
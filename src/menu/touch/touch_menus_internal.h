// Touch menus: shared screen IDs, tap jobs and script / scene helpers

#pragma once

#include "debug/thread_dump.h"
#include "input/controls.h"
#include "input/touch_controls.h"
#include "menu/menu_internal.h"
#include "menu/main_menu_quit.h"
#include "menu/pause_patch.h"
#include "menu/planet_map.h"
#include "menu/port_text.h"
#include "menu/touch_menus.h"
#include "menu/video_settings.h"

#include "platform/cvars.h"
#include <rex/hid/pad.h>
#include <rex/logging/log_category.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <deque>
#include <initializer_list>
#include <mutex>
#include <set>
#include <unordered_map>
#include <vector>

#include <format>

SST_CVAR_DECLARE(bool, touch_menus);
SST_CVAR_DECLARE(bool, touch_trace_unknown);
SST_CVAR_DECLARE(bool, touch_diagnostics);
SST_CVAR_DECLARE(int32_t, touch_ball_countdown_ms);
SST_CVAR_DECLARE(bool, touch_hide_navbar);

namespace sst::menu::touch_menus::detail
{
  namespace touch = sst::input::touch;

  // Script hashes (lookup2) by screen
  constexpr uint32_t kMainMenuScript = 0x9E754704, kCharSelectScript = 0x4BC618A9, kPosSelectScript = 0x2EC0986E, kResultsScript = 0x1CC9C24A;

  // BallGames (ballgame_menu): 8 tiles, cursor slot 19 wraps; tap to select.
  constexpr uint32_t kBallMenuScript = 0x00D48D36;
  constexpr int kMsgBoxCount = 7, kMsgBoxLayout = 8, kMsgBoxSelected = 9;

  // Mission list (challengeipselect, challsel): 8 tiles; slots 1 cursor, 2 top, 4 last, 18 count. Select picks top + cursor.
  constexpr uint32_t kMissionScript = 0xC46F3B7A;

  enum Screen : int
  {
    kMainMenu,
    kCharSelect,
    kPosSelect,
    kResults,
    kPause,
    kSettings,
    kPage,
    kAudio,
    kSaveLoad,
    kController,
    kHiscores,
    kScreens
  };

  constexpr const char *kScreenNames[kScreens] = {"main menu", "character select", "match setup", "match results", "pause menu", "settings", "settings page", "audio", "save / load", "controller", "hi-scores"};

  // SETTINGS (options_settings, scene 4F0DD79B): cursor slot 0, count 3 (5-7 rows); bars start at y 0.226, height 0.068, pitch 0.087; input 3:6.
  constexpr int16_t kSetCursor = 0, kSetCount = 3;

  // Native IDs (group << 8 | index)
  constexpr uint32_t kNativeShow = 0x404, kNativeHide = 0x405, kNativePlay = 0x40A, kNativePlayerInput = 0x305, kNativeInput = 0x306, kNativeChannelInput = 0x312, kNativeResultsGate = 0xA5C;

  // Input event hashes (3:6)
  constexpr uint32_t kUp = 0xB0A4EB7F, kDown = 0xA3AD84E1, kLeft = 0xF5BF6BF3, kRight = 0x5856F909, kSelect = 0x2FAB294A, kBack = 0xA979AAA1;
  constexpr uint32_t kMenuChannel = 0x7074624C; // Any-controller menu channel (3:6)
  constexpr uint32_t kTypeHash = 3;
  constexpr uint32_t kStateX = 0xC, kStateY = 0x10;

  // VM offsets: module +8, slot values +0xC
  constexpr uint32_t kVmModule = 8, kVmValues = 0xC;

  // Main menu slots: level 12 (1 categories, 0 items), category 13, item 14
  constexpr int16_t kMainLevel = 12, kMainCategory = 13, kMainItem = 14;

  struct MainItem
  {
    uint32_t group; // Animated item group
    float text_y;   // Text Y within group
  };

  struct MainCategory
  {
    uint32_t parent, row; // Category and row groups
    float bar_y;          // Bar Y within row (height 0.07)
    MainItem items[3];
    int item_count;
  };

  // Main menu categories (tables 2 rows, 6 items), plus custom row
  constexpr MainCategory kMainCategories[] = {
      {0xB8D5494F, 0xAF170ADE, 0.048f, {{0x9488D840, 0.161f}, {0x5CF5E3DE, 0.202f}}, 2},
      {0x64A6FB1B, 0x305C9488, 0.120f, {{0x2F83153E, 0.189f}, {0x2EADF4CD, 0.230f}}, 2},
      {0x4158933F, 0xA12BD623, 0.194f, {{0xEE3564E1, 0.263f}, {0x1C689F9A, 0.304f}}, 2},
      {0x512FBE5B, 0x827CD1C0, 0.269f, {{0x6CE15A2F, 0.337f}, {0x19ED50F0, 0.378f}}, 2},
      {0x244E79C8, 0xDE3CBB75, 0.343f, {}, 0},
      {0xADD85F3F, 0x285E3B73, 0.340f, {{0x7A1AD743, 0.411f}, {0x28CA9D83, 0.452f}, {0x1D8CB154, 0.493f}}, 3},
      {0x51554900, 0x51554901, 0.343f, {}, 0}, // Custom row (QUICK PLAY on phones; main_menu_quit.h)
  };
  constexpr int kMainCategoryCount = int(std::size(kMainCategories));

  // Cursor groups: hide until touch or controller input when requested. Pause bar 3F82AFE7, arrow 82FFA4D7.
  constexpr uint32_t kPauseCursorGroup = 0x4373DD11, kPosCursorGroup = 0x628997D0;

  // Match setup (posselect): row slot 1 after player placement (no wrap)
  constexpr int16_t kPosRow = 1;
  // Hit nearest row within kPosRowHalf
  constexpr float kPosRowY[6] = {0.421f, 0.505f, 0.587f, 0.669f, 0.751f, 0.818f}; // Row centres
  constexpr int kPosRows = 6, kPosOk = 5;

  // Match results (results_match): slots 18 row, 19 dialog, 21 choice (0 YES). Input 3:5 at 008f4 uses press / release frames.
  constexpr int16_t kResRow = 18, kResDialog = 19, kResChoice = 21;
  constexpr uint32_t kResRowsGroup = 0x251819A4, kResRows[3] = {0x6AC85A8E, 0x71C224FA, 0x4664D167};

  // Ball game retry (results_scoreattack_retry): slots 2 row, 1 dialog, 3 choice (0 YES); input 3:18 menu channel.
  constexpr uint32_t kScoreRetryScript = 0xF40FB5E4, kScoreRowsGroup = 0x841C8A16, kScoreRows[2] = {0xBF78CDA2, 0xBBA166DD};

  // Mission results (results_mission): same rows and dialog; slots 0 row, 4 dialog, 3 choice (0 YES); input 3:18 player channel.
  constexpr uint32_t kMissionResultsScript = 0x0BE84691;

  // Score attack results (results_scoreattack): slot 1 nonzero = CONTINUE (00B467C7 / CBC034E4); otherwise RETRY / RETURN, slots 0 row, 20 dialog, 19 choice; input 3:18 player channel.
  constexpr uint32_t kScoreAttackScript = 0xB504251A;

  // Phone touch results: replace rows with buttons and auto-confirm YES.
  constexpr float kResBtnY = 0.665f, kResBtnHalfW = 0.30f, kResBtnHalfH = 0.045f, kResBtnText = 0.034f; // Frame coordinates; half sizes in frame heights
  constexpr float kResBtnX[2] = {0.32f, 0.68f};                                                         // 16:9 layout
  struct ResButtons
  {
    uint32_t module = 0;
    bool on = false;                 // Custom buttons active
    int saved[4] = {-1, -1, -1, -1}; // Saved row group alpha for controller input
    int64_t yes_ms = 0;              // Auto-confirm YES within 4 s of tap
    int pressed = -1;
    int count = 2;                           // 1: CONTINUE
    float x[2] = {kResBtnX[0], kResBtnX[1]}; // Button centres (16:9 layout)
  };

  struct ResLayout
  {
    int16_t row, dialog, choice;
    uint32_t group;
    const uint32_t *rows;
    const float *fallback;
    bool score; // Score / mission results layout
  };

  // Tap jobs processed over subsequent frames
  enum class Kind
  {
    kNone,
    kBack,         // Back button
    kSelect,       // Single select (player placement)
    kMainCategory, // Select category target; close open category first
    kMainItem,     // Select item target in category
    kPosRow,       // Setup row target, then action (0: none)
    kCharacter,    // Character target, then A
    kResRow,       // Results row target, then select
    kResChoice,    // Results choice (0 YES, 1 NO)
    kPauseRow,     // Pause row target; select if action
    kPauseChoice,  // Pause choice (0 left, 1 right)
    kSetRow,       // Select settings row target
    kGameRow,      // Audio / save-load row target, then action (0: none)
    kGameAction,   // Controller / high-score action
    kPlace,        // Move to target place with up steps, without confirming
  };

  struct Job
  {
    Kind kind = Kind::kNone;
    int screen = -1;
    int target = 0, category = 0;
    uint32_t action = 0;
    int steps = 0;
    int64_t started = 0, next_ms = 0;
    int64_t moved_ms = 0; // Character select: last move time
    int player = -1;      // Character select: active player
  };

  struct Tap
  {
    float x = 0, y = 0;
    int64_t at = 0;
    bool valid = false;
  };

  // Pending character jump (CharNative)
  struct CharJump
  {
    int player = -1, target = -1;
    bool done = true;
  };
  extern CharJump g_jump;

  struct CachedGlobal
  {
    uint32_t node = 0;
    int64_t missed_ms = 0;
    uint32_t last = 0;
    bool seen = false;
  };

  // common.cpp
  extern std::atomic<uint32_t> g_loading_module;
  extern std::atomic<int64_t> g_loading_ms;
  int64_t NowMs();
  extern std::mutex g_mutex;
  extern std::unordered_map<uint32_t, int> g_modules;
  extern Tap g_tap;
  extern bool g_tap_generic;
  extern std::atomic<bool> g_tap_pending;
  extern Job g_job;
  extern int64_t g_last_read[kScreens];
  extern bool g_screen_touched[kScreens];
  void HoldCursor(PPCContext &ctx, uint8_t *base, int screen, uint32_t hash, bool want);
  extern bool g_navbar_shown, g_back_shown, g_strip_shown;
  extern std::atomic<uint32_t> g_last_script;
  extern std::atomic<bool> g_title_text_up;
  bool Enabled();
  uint32_t ObjectState(PPCContext &ctx, uint8_t *base, uint32_t hash);
  float LoadF(uint8_t *base, uint32_t addr);
  bool ObjectXY(PPCContext &ctx, uint8_t *base, uint32_t hash, float &x, float &y);
  int32_t Slot(uint8_t *base, uint32_t vm, int16_t slot);
  bool BackHit(PPCContext &ctx, uint8_t *base, float x, float y);
  void TrackBackSpot(PPCContext &ctx, uint8_t *base);
  extern std::unordered_map<uint32_t, CachedGlobal> g_globals;
  bool ReadGlobal(uint8_t *base, uint32_t hash, uint32_t &value, int64_t now);
  void LoadOverlayFont(uint8_t *base);
  void TakeTap(PPCContext &ctx, uint8_t *base, uint32_t vm, int screen, uint32_t channel);
  void Done(const char *why);
  bool ScriptGlobal(uint8_t *base, uint32_t hash, uint32_t &value, uint32_t &type);
  uint32_t ArrayElem(uint8_t *base, uint32_t vm, int16_t slot, int index);
  int ArrayInt(uint8_t *base, uint32_t vm, int16_t slot, int index);
  bool ArrayTrue(uint8_t *base, uint32_t vm, int16_t slot, int index);
  float SlotNumber(uint8_t *base, uint32_t vm, int16_t slot);
  void SetSlotNumber(uint8_t *base, uint32_t vm, int16_t slot, float value, bool as_float);
  bool OnTap(float x, float y);
  int ScreenOf(uint8_t *base, uint32_t vm);
  bool NavbarBeforeNative(PPCContext &ctx, uint8_t *base, uint32_t id, Pending &p, uint32_t args, uint32_t count);

  // main_menu.cpp
  extern std::atomic<bool> g_main_touched;
  extern std::atomic<uint32_t> g_main_module;
  bool MainHit(PPCContext &ctx, uint8_t *base, uint32_t vm, float x, float y, Job &job);
  uint32_t MainEvent(uint8_t *base, uint32_t vm);

  // char_select.cpp
  extern int64_t g_char_tick;
  extern std::atomic<uint32_t> g_char_module;
  extern int g_char_hover[4];
  extern int64_t g_char_hover_ms[4], g_char_change_ms[4];
  extern int g_char_active;
  extern bool g_char_picked[4];
  extern std::vector<int> g_char_pick_order;
  bool CharHit(float x, float y, Job &job);
  extern int g_char_handler;
  extern int g_char_armed;
  void CharStep(PPCContext &ctx, uint8_t *base, uint32_t vm);
  bool CharSelectBeforeNative(PPCContext &ctx, uint8_t *base, uint32_t id, Pending &p);

  // match_setup.cpp
  bool PosHit(float x, float y, Job &job);
  uint32_t PosEvent(uint8_t *base, uint32_t vm);
  int PlaceSpots(uint8_t *base, uint32_t vm, int places[4], float xs[4], float ys[4], int &current);
  bool PlaceHit(uint8_t *base, uint32_t vm, float x, float y, Job &job);

  // option_lists.cpp
  extern std::atomic<uint32_t> g_records_module, g_ach_module;
  extern std::atomic<int> g_list_target, g_list_max;
  extern std::atomic<int64_t> g_records_ms;
  void GameHit(uint8_t *base, uint32_t vm, int screen, float x, float y, Job &job);
  uint32_t GameEvent(uint8_t *base, uint32_t vm);
  uint32_t SetEvent(uint8_t *base, uint32_t vm);
  bool ListRead(uint8_t *base, uint32_t vm, uint32_t result, int list);
  bool AudioSliderRead(uint8_t *base, uint32_t vm, uint32_t result);
  bool OnSlider(float x, float y, bool down);
  void OnScrollBar(float f);
  bool HiscoresRead(uint8_t *base, uint32_t vm, uint32_t result);

  // results.cpp
  extern std::atomic<uint32_t> g_tour_stages_module;
  extern std::atomic<int64_t> g_tour_frame_ms;
  extern std::atomic<int64_t> g_tour_tap_ms;
  extern std::atomic<int64_t> g_res_cont_ms;
  extern std::atomic<bool> g_tour_unfade;
  extern std::atomic<uint32_t> g_score_retry_module;
  extern std::atomic<uint32_t> g_mission_results_module;
  extern std::atomic<uint32_t> g_score_attack_module;
  extern ResButtons g_res_buttons;
  ResLayout ResLayoutOf(uint8_t *base, uint32_t vm);
  extern uint32_t g_res_gate;
  extern int g_res_reads;
  void ResHit(PPCContext &ctx, uint8_t *base, uint32_t vm, float x, float y, Job &job);
  extern std::atomic<int> g_res_hide;
  extern std::atomic<int64_t> g_res_hide_ms;
  extern std::atomic<bool> g_res_hide_dialog;
  void ResHideObjects(PPCContext &ctx, uint8_t *base, bool hide);
  void ResultsButtonsFrame(PPCContext &ctx, uint8_t *base, uint32_t vm);
  extern uint32_t g_res_event;
  extern bool g_res_held;
  extern int g_res_phase;
  extern std::atomic<uint32_t> g_res_module, g_res_vm, g_res_pc, g_res_native;
  extern std::atomic<int64_t> g_res_started, g_res_last_read, g_res_dumped_at;
  extern std::atomic<int> g_res_dumps;
  void ResultsWatch(uint8_t *base, uint32_t id, uint32_t vm);
  bool ResultsAfterNative(PPCContext &ctx, uint8_t *base, const Pending &p, int64_t now);

  // pause_menu.cpp
  extern std::atomic<int> g_vibration_value;
  void PauseHit(PPCContext &ctx, uint8_t *base, uint32_t vm, float x, float y, Job &job);
  bool PauseAfterNative(PPCContext &ctx, uint8_t *base, const Pending &p, int64_t now);

  // match_hud.cpp
  extern std::atomic<uint32_t> g_hud_module;
  extern std::atomic<int> g_hud_doubles;
  extern std::atomic<int64_t> g_superstar_ms;
  void WatchHudGlobals(uint8_t *base, uint32_t vm);
  bool HudBeforeNative(PPCContext &ctx, uint8_t *base, uint32_t id, Pending &p);

  // ball_hud.cpp
  extern std::atomic<uint32_t> g_ball_hud_module;
  extern std::atomic<int64_t> g_ball_intro_ms;
  extern std::atomic<bool> g_ball_goal_hidden;
  extern std::atomic<bool> g_ball_timer_raised;
  extern std::atomic<int64_t> g_ball_start_ms;
  extern std::atomic<int64_t> g_ball_go_ms;
  extern std::atomic<int64_t> g_ball_pause_seen_ms;
  extern std::atomic<int64_t> g_ball_anim_after_go_ms;
  extern std::atomic<uint32_t> g_ball_time;
  extern std::atomic<int64_t> g_ball_time_ms;
  extern std::atomic<bool> g_ball_time_ran;
  extern std::atomic<int64_t> g_ball_emerald_ms;
  extern std::atomic<int64_t> g_ball_emerald_box_ms;
  extern std::atomic<int> g_ball_stadium;
  extern std::atomic<int64_t> g_jsr_tag_ms, g_jsr_bonus_ms;
  void BallHudBeforeNative(PPCContext &ctx, uint8_t *base, uint32_t id, Pending &p);

  // message_box.cpp
  extern std::atomic<uint32_t> g_msgbox_module;
  void MsgBoxDiag(PPCContext &ctx, uint8_t *base, uint32_t vm);
  bool MsgBoxUp();
  bool MsgBoxTap(float x, float y);
  void MsgBoxRead(PPCContext &ctx, uint8_t *base, uint32_t vm, uint32_t result);

  // name_entry.cpp
  extern std::atomic<uint32_t> g_name_module;
  extern std::atomic<int> g_name_target;
  bool NameEntryUp();
  bool NameEntryTap(float x, float y);
  void NameEntryRead(PPCContext &ctx, uint8_t *base, uint32_t vm, uint32_t result);

  // ball_menu.cpp
  extern std::atomic<uint32_t> g_ball_menu_module;
  extern std::atomic<int> g_ball_menu_target;
  bool BallMenuUp();
  bool BallMenuTap(float x, float y);
  void BallMenuRead(uint8_t *base, uint32_t vm, uint32_t result);

  // mission_list.cpp
  extern std::atomic<uint32_t> g_mission_module;
  extern std::atomic<int> g_mission_top, g_mission_last, g_mission_count, g_mission_row;
  extern std::atomic<int> g_mission_target;
  extern std::atomic<int> g_mission_scroll_to;
  extern std::atomic<int64_t> g_mission_scroll_ms;
  extern std::atomic<int> g_mission_restore_row;
  bool MissionMenuUp();
  bool MissionTap(float x, float y);
  void MissionRestoreRow(uint8_t *base, uint32_t vm);
  void MissionRead(uint8_t *base, uint32_t vm, uint32_t result);

  // generic_menus.cpp
  extern std::atomic<uint32_t> g_planet_module;
  extern std::atomic<bool> g_planet_loading;
  bool OnSwipe(int rows, int cols, float, float);
  void PendingTapBeforeNative(PPCContext &ctx, uint8_t *base, uint32_t id, Pending &p);
  bool UnknownScreenAfterNative(PPCContext &ctx, uint8_t *base, const Pending &p);

  // input_trace.cpp
  void TraceInput(uint8_t *base, uint32_t id, uint32_t vm, uint32_t result, uint32_t arg0, uint32_t arg1, bool after);
  void TraceUnknown(uint8_t *base, uint32_t id, uint32_t vm, uint32_t result, uint32_t arg0, uint32_t arg1, bool after);
}
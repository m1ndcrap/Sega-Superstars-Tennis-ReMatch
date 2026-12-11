// The port's changes to the game's SumoTool scenes as they load: wide layouts (scene_widen.cpp), menu rows and arrows (scene_rows.cpp), achievements (scene_achievements.cpp). Each returns new files, or false and why (format: scene_format.h)

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace sst::menu::scenes
{
  using Bytes = std::vector<uint8_t>;

  // Should scene 'name' (lower-case file name, e.g. "sstmainmenu.dat") get a wide layout? (not the in-match HUD scenes: those are anchored instead)
  bool WantsWideLayout(const std::string &name);

  struct Stats
  {
    int bars = 0, strips = 0, cropped = 0, swoosh = 0, stars = 0;
    int Total() const { return bars + strips + cropped + swoosh + stars; }
  };

  // Rewrites the scene for a screen 'shift' wider on each side. False (out untouched) on anything unexpected, 'error' says why. Nothing to do is success with stats.Total() == 0
  bool Widen(const std::string &name, const uint8_t *dat, size_t dat_size, const uint8_t *rel, size_t rel_size, float shift, Bytes &out_dat, Bytes &out_rel, Stats &stats, std::vector<std::string> *log, std::string &error);

  // Main menu: a new category row below OPTIONS (a copy of the Xbox LIVE row: no sub-items). Hashes and labels are the caller's (the main menu script's tables refer to them)
  struct MainMenuRow
  {
    uint32_t parent, row, highlight;   // position group, row group (the script's category list), highlight group
    uint32_t first_child;              // the copied children get first_child, first_child + 1, ...
    uint32_t text;                     // text id of the row's label
    uint32_t bar_label;                // cursor bar key for the row
    uint32_t options_from, options_to; // row keys: pushed down while OPTIONS is open (y 0 -> options_shift)
    float options_shift;
    bool after_match = false; // the row goes between MATCH and TOURNAMENT (the rows below move down one; phones' QUICK PLAY)
  };

  bool AddMainMenuRow(const uint8_t *dat, size_t dat_size, const uint8_t *rel, size_t rel_size, const MainMenuRow &row, Bytes &out_dat, Bytes &out_rel, std::string &error);

  // Phones: page texts in one of 'fonts' (TEXT blob +0: font hash) made 'scale' times bigger, each about its own position (the main menu's labels, not its bars or panels)
  bool ScaleTexts(const uint8_t *dat, size_t dat_size, const uint8_t *rel, size_t rel_size, uint32_t page, const std::vector<uint32_t> &fonts, float scale, float dx, Bytes &out_dat, Bytes &out_rel, std::string &error, int &scaled);

  // Page 'page' spread out vertically: every object's key y (local) times 'factor', top-level objects moved so the page grows about y = pivot (layout). Sizes stay (spacing grows, not text)
  bool SpacePage(const uint8_t *dat, size_t dat_size, const uint8_t *rel, size_t rel_size, uint32_t page, float factor, float pivot, Bytes &out_dat, Bytes &out_rel, std::string &error);

  // Every key of these objects moved dx (layout x) 'objects' moved dy down (layout heights), every key
  bool ShiftObjectsY(const uint8_t *dat, size_t dat_size, const uint8_t *rel, size_t rel_size, const std::vector<uint32_t> &objects, float dy, Bytes &out_dat, Bytes &out_rel, std::string &error, int &moved);

  // 'objects' 'scale' times bigger: about_pivot (groups) keeps their children's point (pivot_x, pivot_y) where it was on screen; otherwise keys scale about (pivot_x, pivot_y) of the parent's space
  bool ScaleObjects(const uint8_t *dat, size_t dat_size, const uint8_t *rel, size_t rel_size, const std::vector<uint32_t> &objects, float scale, float pivot_x, float pivot_y, bool about_pivot, Bytes &out_dat, Bytes &out_rel, std::string &error, int &scaled);

  // 'objects' drawn rectangles moved / resized vertically: per key 'f' gets the object, its type and its top / height in the parent's space (TXTR about its pivot, GORD from its top, TEXT / group height 0); the key is set to match
  bool RemapRectsY(const uint8_t *dat, size_t dat_size, const uint8_t *rel, size_t rel_size, const std::vector<uint32_t> &objects, const std::function<void(uint32_t object, uint32_t type, float &top, float &height)> &f, Bytes &out_dat, Bytes &out_rel, std::string &error, int &edited);

  // 'objects' 'factor' wider about x = pivot_x of their parent's space (position and x scale only: a scissor's clip, x .. x + sx)
  bool WidenObjectsX(const uint8_t *dat, size_t dat_size, const uint8_t *rel, size_t rel_size, const std::vector<uint32_t> &objects, float factor, float pivot_x, Bytes &out_dat, Bytes &out_rel, std::string &error, int &widened);

  // 'objects' 'factor' taller: every key's y scale (a rectangle keeps its y - for a GORD drawn upward, its bottom - and grows from there)
  bool ScaleHeights(const uint8_t *dat, size_t dat_size, const uint8_t *rel, size_t rel_size, const std::vector<uint32_t> &objects, float factor, Bytes &out_dat, Bytes &out_rel, std::string &error, int &scaled);

  // The children of 'groups' (their keys: y and y scale) 'factor' taller, about the group's top
  bool StretchChildrenY(const uint8_t *dat, size_t dat_size, const uint8_t *rel, size_t rel_size, const std::vector<uint32_t> &groups, float factor, Bytes &out_dat, Bytes &out_rel, std::string &error, int &stretched);

  // Pages 'pages': gradient rectangles (GORD) whose right edge is in [lo, hi] made 'dx' longer, every scissor (SCIS) 'scissor_dx' wider, so they still meet a shape moved right over their ends
  bool StretchRight(const uint8_t *dat, size_t dat_size, const uint8_t *rel, size_t rel_size, const std::vector<uint32_t> &pages, float lo, float hi, float dx, float scissor_dx, Bytes &out_dat, Bytes &out_rel, std::string &error, int &stretched);
  bool ShiftObjects(const uint8_t *dat, size_t dat_size, const uint8_t *rel, size_t rel_size, const std::vector<uint32_t> &objects, float dx, Bytes &out_dat, Bytes &out_rel, std::string &error, int &moved);

  // Phones: a page zoomed (the main menu's category list): its objects move into new group 'wrapper' keyed at pivot * (1 - scale), so the page grows about (pivot_x, pivot_y); hashes and local keys stay
  bool ScalePage(const uint8_t *dat, size_t dat_size, const uint8_t *rel, size_t rel_size, uint32_t page, uint32_t wrapper, float scale, float pivot_x, float pivot_y, Bytes &out_dat, Bytes &out_rel, std::string &error);

  // Settings > VIDEO (the GENERAL layout, four rows): small up / down arrows above the first and below the last row (the value arrow turned 90 degrees), hidden (key 'hide') until animated to 'show'
  struct ListCarets
  {
    uint32_t up, down;   // new objects
    uint32_t hide, show; // their key labels
    uint32_t colour;     // RGB in the top 24 bits (the arrow texture is white)
  };

  bool AddListCarets(const uint8_t *dat, size_t dat_size, const uint8_t *rel, size_t rel_size, const ListCarets &carets, Bytes &out_dat, Bytes &out_rel, std::string &error);

  // Settings > GENERAL: a fifth row copied from SPEED one row lower (bar in cursor group AF90E2C8, value row at page level); the cursor timeline gets frames 400 (cursor_from: row 3) to 409 (cursor_to: row 4). Four-row pages hide it
  struct GeneralRow
  {
    uint32_t bar, values;            // new groups: the row's bar (cursor group child) and its value row (page level)
    uint32_t label, value;           // their label text and the text shown at value 0 (the page script sets their texts)
    uint32_t cursor_from, cursor_to; // cursor group keys (frames 400 and 409)
  };

  bool AddGeneralRow(const uint8_t *dat, size_t dat_size, const uint8_t *rel, size_t rel_size, const GeneralRow &row, Bytes &out_dat, Bytes &out_rel, std::string &error);

  // Settings list (scene 4F0DD79B): a seventh row. A copy of SAVE / LOAD's row takes its place, SAVE / LOAD moves one row down; new cursor frames: row 5 -> 6, row 6 -> 0, row 6 chosen
  struct SettingsRow
  {
    uint32_t row, bar, label;                                                // new objects: the copy's group, bar picture and label
    uint32_t text;                                                           // the copy's label text id
    uint32_t down_from, down_to, wrap_from, wrap_to, choose_from, choose_to; // cursor group keys of the new frames
  };

  bool AddSettingsRow(const uint8_t *dat, size_t dat_size, const uint8_t *rel, size_t rel_size, const SettingsRow &row, Bytes &out_dat, Bytes &out_rel, std::string &error);

  // A new texture entry 'to': the part [u0, u1] x [v0, v1] (fractions) of texture 'from'
  bool AddSubTexture(const uint8_t *dat, size_t dat_size, const uint8_t *rel, size_t rel_size, uint32_t from, uint32_t to, float u0, float u1, float v0, float v1, Bytes &out_dat, Bytes &out_rel, std::string &error);

  // Achievement icons: a linear 32-bit ARGB texture page added to a scene (pixels written after the scene's .GPU file, at 'data_offset' in its buffer), split into square slots side by side
  struct IconPage
  {
    uint32_t data_offset = 0;       // in the .GPU buffer (4 KB aligned)
    uint32_t width = 0, height = 0; // pixels (width a multiple of 32)
    std::vector<uint32_t> slots;    // texture hash per slot (slot k: columns [k * height, (k + 1) * height))
  };

  // Options > ACHIEVEMENTS: a scrolling list on the RECORDS page (scene 487BEEA2) in its clipped panel. Row i: group row_group + i (y i x pitch) with panel, icon (colour / greyed), name, description, gamerscore; texts start blank
  struct AchievementList
  {
    uint32_t page_hash = 0;                                                                                              // new scene page holding the list and the summary
    uint32_t list = 0;                                                                                                   // the rows' group (in the records' content group's place; scrolls with keys d32c49f0 (top) .. 03ccad8d (bottom))
    uint32_t summary = 0;                                                                                                // TEXT right of the page title
    uint32_t row_group = 0, row_panel = 0, row_icon = 0, row_icon_locked = 0, row_name = 0, row_desc = 0, row_score = 0; // + row
    uint32_t text_blank = 0;
    IconPage page;
    std::vector<int> icon_slot; // per row: colour slot (locked: icon_slot + locked_offset)
    int locked_offset = 4;
    std::vector<float> desc_scale; // per row
    int visible_rows = 5;
    float pitch = 0; // out: row spacing (layout heights)
  };

  bool AddAchievementList(const uint8_t *dat, size_t dat_size, const uint8_t *rel, size_t rel_size, AchievementList &list, Bytes &out_dat, Bytes &out_rel, std::string &error);

  // Unlock popup: a MsgBox.DAT page ('page_hash') with one group sliding from above the screen (hide_label, frame 0) to its top (show_label, frame 10): title, header, icon per slot, name, up to 3 description lines; panel[n - 1] per line count
  struct AchievementPopup
  {
    static constexpr int kLines = 3;
    uint32_t page_hash = 0, group = 0, bar = 0, header = 0, name = 0, icon_base = 0;
    uint32_t panel[kLines] = {}, desc[kLines] = {};
    uint32_t hide_label = 0, show_label = 0;
    uint32_t text_blank = 0;
    IconPage page;
  };

  // The popup's description: lines of at most this width (font units of the MsgBox body font at scale 1)
  constexpr float kPopupDescWidth = 535.0f;

  bool AddAchievementPopup(const uint8_t *dat, size_t dat_size, const uint8_t *rel, size_t rel_size, const AchievementPopup &popup, Bytes &out_dat, Bytes &out_rel, std::string &error);

  // Extra buffer room to reserve when reading a scene file that may be widened.
  inline uint32_t ExtraRoom(uint32_t size, bool rel)
  {
    return rel ? size / 2 + 0x2000 : size / 3 + 0x8000;
  }
}
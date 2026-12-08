// Adds a VIDEO row to the in-match pause menu

#pragma once

#include "video_settings.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace sst::menu::pause
{
  using Bytes = std::vector<uint8_t>;

  constexpr int kRows = 7;     // rows after the patch
  constexpr int kVideoRow = 6; // index of the new row (the game hard-codes 0-5)

  // Rows top to bottom: VIDEO above RETURN TO ... (index 6). Phones: CONTROLLER (2) is CONTROLS below VIDEO, opening TOUCH CONTROLS; VIBRATION (3) moves under it
  constexpr int kControlsRow = 2;

  // (VIBRATION on phones, under CONTROLS: the phone's own vibration plays the rumble while no controller is connected)
  constexpr int kLines = kRows; // rows shown
  constexpr std::array<int, kRows> kVisualOrder = video::kPhone ? std::array<int, kRows>{0, 1, 6, 2, 3, 4, 5} : std::array<int, kRows>{0, 1, 2, 3, 6, 4, 5};

  // Where row r is in kVisualOrder (its line on screen; kLines or more: not shown)
  constexpr int LineOf(int r)
  {
    for (int v = 0; v < kRows; ++v)
    {
      if (kVisualOrder[v] == r)
        return v;
    }

    return r;
  }

  constexpr bool RowHidden(int r) { return LineOf(r) >= kLines; }

  // Text ids used by the patched scene; the port's text hook resolves them.
  constexpr uint32_t kTextBlank = 0x5354FF00;
  constexpr uint32_t kTextVideo = 0x5354FF01;

  // Spare label / value texts the VIDEO page writes + the row's place on screen (0-6, top to bottom)
  constexpr uint32_t kSpareLabel = 0x53560020, kSpareValue = 0x53560030;

  // The VIDEO page's scroll bar (added to the scene; kScrollGroup (4:5) hidden except on the VIDEO page; thumb key kScrollPos + i is scroll position i)
  constexpr uint32_t kScrollGroup = 0x53560040, kScrollTrack = 0x53560041, kScrollThumb = 0x53560042;
  constexpr uint32_t kScrollHide = 0x53560048, kScrollShow = 0x53560049, kScrollPos = 0x53560050;
  constexpr uint32_t kScrollShowFrame = 1000;                                   // (the shown key: past any frame the panel's animations play)
  constexpr float kScrollHiddenX = 4.0f;                                        // (hidden: this far right of the frame)
  constexpr uint32_t kYellowTag = 0x2A3BDF69;                                   // the yellow (3P) tag texture
  constexpr uint32_t kThumbTex = 0x53560060;                                    // its middle (a bright yellow strip: the whole tag, squeezed thin, samples a blurred mip level)
  constexpr int kScrollCount = video::kPauseRowCount + (video::kPhone ? 1 : 0); // rows on the pause menu's VIDEO page: its settings (no ASPECT RATIO / SHADER QUALITY / COURT DETAIL), phones then CONFIRM
  constexpr int kScrollVisible = kLines;                                        // rows shown

  // Natives the trampoline calls (group 0x53).
  constexpr uint32_t kNativeResult = 4;     // (k) -> see graphics_menu.cpp
  constexpr uint32_t kNativeEventHash = 5;  // (input event hash)
  constexpr uint32_t kNativeBegin = 6;      // ()
  constexpr uint32_t kNativeLabel = 7;      // (visible row 0 .. kLines-1) -> text id
  constexpr uint32_t kNativeValue = 8;      // (visible row 0 .. kLines-1) -> text id
  constexpr uint32_t kNativeStep = 10;      // (row, -1 / +1, first, count) -> next row
  constexpr uint32_t kNativeTouchNext = 33; // () phones: the next page start is TOUCH CONTROLS
  constexpr uint32_t kNativePageRow = 34;   // () -> the row the page was opened from (CONTROLS or VIDEO)
  constexpr uint32_t kNativePageTitle = 18; // () -> the page's title text id

  constexpr uint32_t kScriptHash = 0xEF8CD98C; // lookup2("pausemenu_match")

  // Relocation lists for PatchRel, filled by PatchDat: chunk tag -> offsets.
  struct Relocs
  {
    std::vector<std::pair<uint32_t, std::vector<uint32_t>>> chunks;
  };

  // thumb_tex: the scroll thumb's texture (kThumbTex once scenes::AddSubTexture made it; else the whole yellow tag)
  std::optional<Bytes> PatchDat(const uint8_t *data, size_t size, Relocs &relocs, std::string &error, uint32_t thumb_tex = kYellowTag);
  std::optional<Bytes> PatchRel(const uint8_t *data, size_t size, const Relocs &relocs, std::string &error);
  std::optional<Bytes> PatchScript(const uint8_t *module, size_t size, std::string &error);
}
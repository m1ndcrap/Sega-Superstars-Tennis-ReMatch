// Main menu: QUIT / QUICK PLAY category

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace sst::menu::quit
{
  using Bytes = std::vector<uint8_t>;

  constexpr uint32_t kScriptHash = 0x9E754704; // lookup2("mainmenu")

  // Scene objects and keyframe labels
  constexpr uint32_t kParent = 0x51554900, kRow = 0x51554901, kHighlight = 0x51554902, kFirstChild = 0x51554910;
  constexpr uint32_t kBarLabel = 0x51554920, kOptionsFrom = 0x51554921, kOptionsTo = 0x51554922;
  constexpr uint32_t kAction = 0x51554930; // Custom action table entry

  // Text hook IDs
  constexpr uint32_t kTextLabel = 0x5354FF10;       // "QUIT"
  constexpr uint32_t kTextDescription = 0x5354FF11; // Menu description

  // Reuse the RETURN TO ONLINE MENU dialog with custom text
  constexpr uint32_t kMessage = 0x3AE99363;
  constexpr uint32_t kMessageBody = 0x0DFACC62, kMessageTitle = 0x252270C9;

  // Native IDs (group 0x53)
  constexpr uint32_t kNativeDialogBegin = 14, kNativeDialogEnd = 15, kNativeQuit = 16;
  constexpr uint32_t kNativeEscape = 17;    // Detect Esc on category list (level 1)
  constexpr uint32_t kNativeQuickPlay = 30; // 1: quick play (phones), 0: quit dialog

  // Quick play event (Square / X, mainmenu 029c2)
  constexpr uint32_t kQuickPlayEvent = 0x607A3C22;

  // Phones: navigation order with QUICK PLAY after MATCH
  constexpr uint32_t kNativeStepUp = 31, kNativeStepDown = 32;
  constexpr int kVisualOrder[7] = {0, 1, 6, 2, 3, 4, 5};

  // Patch mainmenu; nullopt on failure. after_match inserts the row after MATCH.
  std::optional<Bytes> PatchScript(const uint8_t *module, size_t size, std::string &error);
  std::optional<Bytes> PatchScript(const uint8_t *module, size_t size, std::string &error, bool after_match);
}
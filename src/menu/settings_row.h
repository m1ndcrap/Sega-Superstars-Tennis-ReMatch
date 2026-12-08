// Settings > EXTRAS on desktop: a seventh Settings row, above SAVE / LOAD (scene: scene_settings_row.cpp, script: settings_row.cpp). Phones keep EXTRAS in SAVE / LOAD's place

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace sst::menu::settings_row
{
  using Bytes = std::vector<uint8_t>;

  // Scene objects of the new row: a copy of SAVE / LOAD's row in its place (EXTRAS); SAVE / LOAD moves one row down
  constexpr uint32_t kRow = 0x53455801, kBar = 0x53455802, kLabel = 0x53455803;
  constexpr uint32_t kTextLabel = 0x5354FF20; // "EXTRAS"

  // Cursor keys of the new frames: row 5 -> 6, row 6 -> 0 (wrap), row 6 chosen
  constexpr uint32_t kDownFrom = 0x53455810, kDownTo = 0x53455811, kWrapFrom = 0x53455812, kWrapTo = 0x53455813, kChooseFrom = 0x53455814, kChooseTo = 0x53455815;

  // What the EXTRAS page leaves in the Settings cursor global (the others leave their row + 1; SAVE / LOAD 6): the patched list maps it to row 5
  constexpr int kExtrasReturn = 8;

  // Native (group 0x53) the patched list calls before starting the page: the next page start is EXTRAS
  constexpr uint32_t kNativeExtrasNext = 35;

  // The patched "options_settings" module, or nullopt (error says why)
  std::optional<Bytes> PatchScript(const uint8_t *module, size_t size, std::string &error);
}
// Port text localization (French, German, Spanish, Italian).
// Fit replaces or removes characters unsupported by the game's fonts.

#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace sst::text
{
  // Translate to the game's language; fall back to English
  std::string Tr(std::string_view english);

  // Track loaded language files (<stem>_<xx>.dat)
  void OnSceneFile(const std::string &name, uint32_t buffer);

  // Track loaded texture pages (.gpu)
  void OnGpuFile(const std::string &name, uint32_t buffer);

  // Fit text to supported glyphs (font 0: any); unchanged if not loaded. Base may be null.
  std::string Fit(uint8_t *base, const std::string &text, std::string_view stem, uint32_t font = 0);

  // Check if the font is loaded
  bool FontKnown(uint8_t *base, std::string_view stem, uint32_t font);

  // Check character support (true if font is unknown)
  bool HasChar(uint8_t *base, std::string_view stem, uint32_t font, uint32_t cp);

  // Font atlas for overlay text: host-endian fetch constants and pixel-based glyph metrics
  struct FontGlyph
  {
    uint16_t x = 0, y = 0, w = 0, h = 0; // Atlas rectangle
    int16_t xoff = 0;                    // Left bearing
    uint16_t advance = 0;                // Pen advance
    int16_t ascent = 0;                  // Height above baseline (negative: below)
  };

  struct FontAtlas
  {
    uint32_t fetch[6] = {};
    uint32_t page_w = 0, page_h = 0;
    uint32_t cell = 0, ascent = 0; // Line height and baseline
    FontGlyph glyphs[96];          // ' ' .. '~'
    bool has[96] = {};
  };

  // Read a loaded font atlas; false if unavailable or invalid
  bool ReadFontAtlas(uint8_t *base, std::string_view stem, uint32_t font, FontAtlas &out, std::string *why = nullptr);

  // Format unlock time in the game's language
  std::string DateTime(int year, int month, int day, int hour, int minute);
}
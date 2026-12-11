// Track CRI's MPEG pictures in display order rather than stream order.
// Picture index = GOP base + temporal_reference. Advance the base by the
// largest reference + 1; returning to the first timecode indicates a loop.
// Standalone C++ for use in test harnesses.

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace sst::movie
{
  class MpegIndex
  {
  public:
    // Parse picture headers at stream address `at`; true if a picture header is found
    bool Feed(const uint8_t *p, size_t n, uint64_t at = 0)
    {
      bool picture = false;
      fed_sequence = fed_gop = false;

      for (size_t i = 0; i + 3 < n; ++i)
      {
        if (p[i] != 0 || p[i + 1] != 0 || p[i + 2] != 1)
          continue;

        const uint8_t code = p[i + 3];
        const uint8_t *b = p + i + 4;
        const size_t left = n - (i + 4);

        if (code >= 0x01 && code <= 0xAF) // First slice
          break;

        if (code == 0xB3 && left >= 4) // Sequence header
        {
          width = (b[0] << 4) | (b[1] >> 4);
          height = ((b[1] & 15) << 8) | b[2];
          frame_rate_code = b[3] & 15;
          sequences++;
          fed_sequence = true;
        }
        else if (code == 0xB8 && left >= 4) // GOP header
        {
          Gop(b, at + i);
        }
        else if (code == 0x00 && left >= 2) // Picture header
        {
          const int tref = (b[0] << 2) | (b[1] >> 6);
          type = (b[1] >> 3) & 7;
          picture_structure = 3; // Default frame picture (MPEG-1)
          index = gop_base + tref;
          gop_max_tref = std::max(gop_max_tref, tref);
          pictures_since_gop++;
          picture = true;
        }
        else if (code == 0xB5 && left >= 3 && (b[0] >> 4) == 8) // Picture coding extension
        {
          // Bits: ID (4), f_codes (16), DC precision (2), picture structure (2)
          picture_structure = b[2] & 3;
        }

        i += 3;
      }

      return picture;
    }

    // Last Feed's sequence / GOP headers and GOP timecode in frames
    bool fed_sequence = false, fed_gop = false;
    int64_t gop_timecode = -1;

    // First I-frame with sequence and GOP headers at timecode 0 or `first`
    bool StartOfMovie(int64_t first = 0) const { return fed_sequence && fed_gop && (gop_timecode == 0 || gop_timecode == first) && type == 1; }

    // Display index, picture type (1 I, 2 P, 3 B), structure (3 frame, otherwise field)
    int64_t index = -1;
    int type = 0, picture_structure = 3;

    int width = 0, height = 0, frame_rate_code = 0;
    uint32_t sequences = 0, gops = 0, timecode_agreed = 0, timecode_disagreed = 0, loops = 0;

  private:
    // Convert GOP timecode to frames (drop flag, hours, minutes, marker, seconds, pictures)
    int64_t Timecode(const uint8_t *b) const
    {
      const uint32_t v = (uint32_t(b[0]) << 24 | uint32_t(b[1]) << 16 | uint32_t(b[2]) << 8 | b[3]) >> 7;
      const bool drop = (v >> 24) & 1;
      const int64_t hours = (v >> 19) & 31, minutes = (v >> 13) & 63, seconds = (v >> 6) & 63, pics = v & 63;
      static const int kNominal[16] = {30, 24, 24, 25, 30, 30, 50, 60, 60, 30, 30, 30, 30, 30, 30, 30};
      const int64_t fps = kNominal[frame_rate_code & 15];
      const int64_t total_minutes = hours * 60 + minutes;
      int64_t frames = (total_minutes * 60 + seconds) * fps + pics;

      if (drop) // Drop 2 / 4 frame numbers each minute except every tenth
        frames -= (fps / 15) * (total_minutes - total_minutes / 10);

      return frames;
    }

    void Gop(const uint8_t *b, uint64_t at)
    {
      const int64_t tc = Timecode(b);
      fed_gop = true;
      gop_timecode = tc;

      // Ignore duplicate GOP headers
      if (at && at == last_gop_at && tc == last_gop_tc)
        return;

      last_gop_at = at;
      last_gop_tc = tc;
      gops++;

      if (first_tc < 0)
      {
        first_tc = tc;
        gop_base = 0;
      }
      else if (pictures_since_gop > 0) // Advance after decoded pictures
      {
        const int64_t counted = gop_base + gop_max_tref + 1;
        const int64_t rel = tc - first_tc;

        if (rel == counted)
        {
          timecode_agreed++;
          gop_base = counted;
        }
        else if (rel == 0 && timecode_agreed > 0) // Movie loop
        {
          loops++;
          gop_base = 0;
        }
        else
        {
          timecode_disagreed++;
          gop_base = counted;
        }
      }

      gop_max_tref = -1;
      pictures_since_gop = 0;
    }

    int64_t first_tc = -1, gop_base = 0, last_gop_tc = -1;
    uint64_t last_gop_at = 0;
    int gop_max_tref = -1;
    uint32_t pictures_since_gop = 0;
  };
}
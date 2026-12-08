// Convert AVCC (4-byte big-endian NAL lengths) to Annex B start codes for stream decoders.

#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace sst::movie::native
{
  inline void AppendNal(std::vector<uint8_t> &out, const uint8_t *nal, size_t size)
  {
    static constexpr uint8_t kStart[4] = {0, 0, 0, 1};
    out.insert(out.end(), kStart, kStart + 4);
    out.insert(out.end(), nal, nal + size);
  }

  // Prepend optional SPS / PPS, then frame NAL units. False if a NAL exceeds the buffer.
  inline bool AnnexB(const uint8_t *avcc, size_t size, const std::vector<uint8_t> *sps, const std::vector<uint8_t> *pps, std::vector<uint8_t> &out)
  {
    out.clear();

    if (sps && pps)
    {
      AppendNal(out, sps->data(), sps->size());
      AppendNal(out, pps->data(), pps->size());
    }

    for (size_t at = 0; at + 4 <= size;)
    {
      const size_t n = size_t(avcc[at]) << 24 | size_t(avcc[at + 1]) << 16 | size_t(avcc[at + 2]) << 8 | avcc[at + 3];
      at += 4;

      if (n > size - at)
        return false;

      AppendNal(out, avcc + at, n);
      at += n;
    }

    return true;
  }
}
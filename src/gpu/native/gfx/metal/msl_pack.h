// Prebuilt MSL shader pack to avoid runtime SPIRV-Cross conversion.
// tools/msl_bake builds shaders/msl.pack using recorded requests (cache/msl_requests.txt) and standard pixel shader options. The app checks the pack before converting shaders.
// Header-only, cross-platform, no Metal dependencies.
// Layout (little-endian): Header, sorted Entry[count], and LZ-compressed "<entry point>\0<MSL source>" data.

#pragma once

#include "gpu/native/gfx/metal/metal_shaders.h"
#include "gpu/native/shader_pack.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace sst::gfx::metal::mslpack
{
  inline constexpr uint32_t kMagic = 0x4C4D5353; // "SSML"
  inline constexpr uint32_t kFormat = 1;
  inline constexpr const char *kFile = "shaders/msl.pack";
  inline constexpr const char *kRequestsFile = "msl_requests.txt"; // App cache folder

  struct Header
  {
    uint32_t magic;
    uint32_t format;
    uint32_t convert_version; // MSL conversion version
    uint32_t count;
  };

  struct Entry
  {
    uint64_t key;        // SPIR-V hash and request key
    uint32_t offset;     // Pack-relative offset
    uint32_t size;       // Compressed size
    uint32_t raw_size;   // "<entry>\0<source>" size
    uint32_t spirv_size; // Hash collision check
  };

  static_assert(sizeof(Header) == 16 && sizeof(Entry) == 24);

  // Hash SPIR-V words without external dependencies
  inline uint64_t SpirvHash(const void *data, size_t bytes)
  {
    const auto *p = static_cast<const uint8_t *>(data);
    uint64_t h = 0x9E3779B97F4A7C15ull ^ (uint64_t(bytes) * 0xFF51AFD7ED558CCDull);

    for (size_t i = 0; i + 4 <= bytes; i += 4)
    {
      uint32_t w;
      std::memcpy(&w, p + i, 4);
      h = (h ^ w) * 0x100000001B3ull;
      h ^= h >> 29;
    }

    h ^= h >> 33;
    h *= 0xC4CEB9FE1A85EC53ull;
    h ^= h >> 33;
    return h;
  }

  // Conversion flags and target platform (excluding compile-time math mode)
  inline uint32_t RequestFlags(const MslRequest &r, bool ios) { return (r.vertex ? 1u : 0u) | (r.color ? 2u : 0u) | (r.depth ? 4u : 0u) | (ios ? 8u : 0u); }

  inline uint64_t Key(uint64_t spirv_hash, uint32_t flags, uint64_t keep_outputs)
  {
    uint64_t k = spirv_hash ^ (uint64_t(flags) * 0x9E3779B97F4A7C15ull);
    k ^= (keep_outputs + 0x632BE59BD9B4E019ull) * 0xD6E8FEB86659FD93ull;
    k ^= k >> 31;
    return k;
  }

  inline bool EntryLess(const Entry &a, const Entry &b) { return a.key < b.key; }

  class View
  {
  public:
    bool Open(const void *data, size_t size)
    {
      count_ = 0;

      if (!data || size < sizeof(Header))
        return false;

      Header h;
      std::memcpy(&h, data, sizeof(h));

      if (h.magic != kMagic || h.format != kFormat || h.convert_version != kMslConvertVersion || size < sizeof(Header) + size_t(h.count) * sizeof(Entry))
        return false;

      const auto *entries = reinterpret_cast<const Entry *>(static_cast<const uint8_t *>(data) + sizeof(Header));

      for (uint32_t i = 0; i < h.count; ++i)
      {
        if (size_t(entries[i].offset) + entries[i].size > size)
          return false;
      }

      data_ = static_cast<const uint8_t *>(data);
      entries_ = entries;
      count_ = h.count;
      return true;
    }

    bool empty() const { return count_ == 0; }
    uint32_t count() const { return count_; }

    // Retrieve a shader by key; false on failure
    bool Get(uint64_t key, size_t spirv_size, std::string &entry_point, std::string &source) const
    {
      const Entry probe{key, 0, 0, 0, 0};
      const Entry *end = entries_ + count_;
      const Entry *it = std::lower_bound(entries_, end, probe, EntryLess);

      if (it == end || it->key != key || it->spirv_size != spirv_size)
        return false;

      std::vector<uint8_t> raw;

      if (!sst::native::pack::lz::Decompress(data_ + it->offset, it->size, raw, it->raw_size) || raw.size() != it->raw_size)
        return false;

      const auto zero = std::find(raw.begin(), raw.end(), uint8_t(0));

      if (zero == raw.end())
        return false;

      entry_point.assign(raw.begin(), zero);
      source.assign(zero + 1, raw.end());
      return !source.empty();
    }

  private:
    const uint8_t *data_ = nullptr;
    const Entry *entries_ = nullptr;
    uint32_t count_ = 0;
  };
}
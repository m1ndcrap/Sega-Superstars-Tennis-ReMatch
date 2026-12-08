// Snapshot textures at draw time to prevent the game from overwriting data before rendering.
// - Changing textures: always copy once per frame.
// - Other known textures: copy for UI draws only if the hash changes and budget allows.
//
// Small 3D draws (like some parts of court's detail and effects) use static textures.

#include "gpu/native/capture.h"
#include "gpu/native/guest_memory.h"
#include "gpu/native/write_watch.h"

#include "platform/cvars.h"
#include <rex/logging/log_category.h>

SST_CVAR_DECLARE(bool, native_texture_watch);

namespace sst::native::capture
{
  namespace
  {
    constexpr uint32_t kTextureFetchConstants = 32;
    constexpr uint32_t kFetchConstantBytes = 24;     // 6 dwords
    constexpr uint32_t kFetchTypeTexture = 2;        // dword 0 bits 0-1
    constexpr uint32_t kMaxTextures = 64;            // Per draw, including mips
    constexpr uint64_t kFrameBudget = 16ull << 20;   // Static texture copy budget
    constexpr uint32_t kPhysicalView = 0xA0000000u;  // CPU physical memory view
    constexpr uint32_t kPhysicalLimit = 0x20000000u; // 512 MB
  }

  struct Capture::TextureList
  {
    TextureSnap items[kMaxTextures];
    uint32_t n = 0;
  };

  void Capture::Textures(uint32_t dev, bool ui)
  {
    if (!Plausible(dev))
      return;

    RefreshWatched();
    const auto &watched = s_.watched.set.textures;

    if (watched.empty())
      return;

    TextureCapture &t = s_.textures;

    // Skip unchanged fetch constants within the same frame
    {
      const uint32_t first = dev + kDevFetchConstants, bytes = kTextureFetchConstants * kFetchConstantBytes;
      static_assert(sizeof(t.last_fetch) == kTextureFetchConstants * kFetchConstantBytes);
      ++t.scans;

      // Ensure the range stays within one host memory view
      if ((first < 0xE0000000u) == (first + bytes - 1 < 0xE0000000u) && first + bytes > first)
      {
        const uint8_t *host = HostPtr(s_.base, first);

        if (t.last_valid && t.last_frame == s_.frame && t.last_ui == ui && t.last_version == s_.watched.version && std::memcmp(host, t.last_fetch, bytes) == 0)
        {
          ++t.scans_skipped;
          return;
        }

        std::memcpy(t.last_fetch, host, bytes);
        t.last_valid = true;
        t.last_frame = s_.frame;
        t.last_ui = ui;
        t.last_version = s_.watched.version;
      }
      else
      {
        t.last_valid = false;
      }
    }

    TextureList out;

    for (uint32_t i = 0; i < kTextureFetchConstants; ++i)
    {
      const uint32_t fetch = dev + kDevFetchConstants + kFetchConstantBytes * i;

      if ((Be32(fetch) & 3) != kFetchTypeTexture)
        continue;

      const uint32_t page = (Be32(fetch + 4) >> 12) & 0x1FFFF; // Base address in 4 KB pages
      auto it = watched.find(page);

      if (it == watched.end())
        continue;

      const guest_watch::TextureRange &r = it->second;

      if (r.external)
        continue; // Handled by the renderer

      if (!r.changing && (!ui || t.frame_bytes + r.base_size + r.mip_size > kFrameBudget))
        continue;

      if (!t.copied_this_frame.insert(page).second)
        continue;

      // Copy only changed textures; otherwise reuse the hash
      if (!r.changing)
      {
        const bool readable = GuestPhysicalReadable(r.base_addr, r.base_size) && (!r.mip_size || GuestPhysicalReadable(r.mip_addr, r.mip_size));

        if (!r.base_addr || !r.base_size || out.n >= kMaxTextures || !readable)
          continue;

        TextureCapture::Check &check = t.checks[page];

        // Retry write watching after the cooldown
        if (check.no_watch && s_.frame >= check.rewatch_frame)
        {
          check.no_watch = check.armed = false;
          check.false_alarms = 0;
        }

        // Stamp, arm, then hash to avoid missing writes
        const bool watch = !t.watch_off && !check.no_watch && sst::cvars::native_texture_watch.Get() && write_watch::Enabled();
        const uint32_t bulk = watch ? write_watch::BulkCount() : 0;
        const uint32_t stamp = watch ? TextureStamp(r) : 0;

        if (watch && check.known && check.armed && stamp == check.stamp && s_.frame - check.verified_frame < TextureCapture::kTextureReverifyFrames)
        {
          out.items[out.n++] = {r.base_addr, r.base_addr + r.base_size, nullptr, check.hash};
          ++t.checks_unchanged;
          ++t.checks_by_watch;
          continue;
        }

        if (watch)
          ArmTexture(r);

        const uint64_t hash = HashTexture(r);
        ++t.checks_hashed;

        if (check.known && check.hash == hash)
        {
          // Temporarily disable watching after repeated shared-page false alarms.
          // Bulk memory releases do not count against the texture.
          if (watch && check.armed && stamp != check.stamp)
          {
            const bool by_bulk = bulk != check.bulk;
            ++(by_bulk ? t.false_alarms_bulk : t.false_alarms_pages);

            if (!by_bulk && ++check.false_alarms > 8)
            {
              check.no_watch = true;
              check.rewatch_frame = s_.frame + TextureCapture::kTextureRewatchFrames;
              ++t.unwatched;

              if (t.unwatched_logged < 8)
              {
                ++t.unwatched_logged;
                REXLOG_INFO("[sst-native] UI texture {:08X} ({} KB{}; {} KB into its 16 KB page) not write-watched for 30 s: its pages were written 9 times with its bytes unchanged", r.base_addr,
                            r.base_size >> 10, r.mip_size ? std::format(" + {} KB of mips at {:08X}", r.mip_size >> 10, r.mip_addr) : std::string(), (r.base_addr & 0x3FFFu) >> 10);
              }
            }
          }

          check.armed = watch && !check.no_watch;
          check.stamp = stamp;
          check.bulk = bulk;
          check.verified_frame = s_.frame;
          out.items[out.n++] = {r.base_addr, r.base_addr + r.base_size, nullptr, hash};
          ++t.checks_unchanged;
          continue;
        }

        if (watch && check.known && check.armed && stamp == check.stamp)
        {
          t.watch_off = true;
          REXLOG_WARN("[sst-native] UI texture changed without the write watch seeing it (page {:05X}); UI textures are hashed every time again for this session", page);
        }

        const bool no_watch = check.no_watch;
        const uint64_t rewatch = check.rewatch_frame;
        check = {hash, true};
        check.no_watch = no_watch;
        check.rewatch_frame = rewatch;
      }

      CopyTextureRange(r.base_addr, r.base_size, out);
      CopyTextureRange(r.mip_addr, r.mip_size, out);
      TextureCapture::Stat &stat = t.stats[page];
      ++stat.copies;
      stat.bytes += uint64_t(r.base_size) + r.mip_size;
      stat.changing = r.changing;
    }

    if (!out.n)
      return;

    auto *list = reinterpret_cast<TextureSnap *>(s_.arena->Alloc(sizeof(TextureSnap) * out.n));
    std::copy(out.items, out.items + out.n, list);
    cmd_.tex = list;
    cmd_.tex_count = out.n;
  }

  uint32_t Capture::TextureStamp(const guest_watch::TextureRange &r)
  {
    uint32_t stamp = write_watch::Stamp(r.base_addr & 0x1FFFFFFFu, r.base_size);

    if (r.mip_addr && r.mip_size)
      stamp += write_watch::Stamp(r.mip_addr & 0x1FFFFFFFu, r.mip_size) * 3;

    return stamp;
  }

  void Capture::ArmTexture(const guest_watch::TextureRange &r)
  {
    write_watch::Arm(r.base_addr & 0x1FFFFFFFu, r.base_size);

    if (r.mip_addr && r.mip_size)
      write_watch::Arm(r.mip_addr & 0x1FFFFFFFu, r.mip_size);
  }

  // Match TextureCache::HashGuest: hash base and mips in one stream
  uint64_t Capture::HashTexture(const guest_watch::TextureRange &r)
  {
    TextureCapture &t = s_.textures;

    if (!t.hash_state)
      t.hash_state = XXH3_createState();

    XXH3_64bits_reset(t.hash_state);
    XXH3_64bits_update(t.hash_state, HostPtr(s_.base, r.base_addr | kPhysicalView), r.base_size);

    if (r.mip_addr && r.mip_size)
      XXH3_64bits_update(t.hash_state, HostPtr(s_.base, r.mip_addr | kPhysicalView), r.mip_size);

    return XXH3_64bits_digest(t.hash_state);
  }

  void Capture::CopyTextureRange(uint32_t phys, uint32_t size, TextureList &out)
  {
    if (!phys || !size || uint64_t(phys) + size > kPhysicalLimit || out.n >= kMaxTextures || !GuestPhysicalReadable(phys, size))
      return;

    uint8_t *copy = s_.arena->Alloc(size);
    std::memcpy(copy, HostPtr(s_.base, phys | kPhysicalView), size);
    out.items[out.n++] = {phys, phys + size, copy};
    s_.textures.bytes += size;
    s_.textures.frame_bytes += size;
  }
}
// Native renderer: textures and samplers

#include "gpu/native/texture_cache.h"
#include "gpu/native/guest_watch.h"
#include "gpu/native/texture_formats.h"
#include "gpu/native/texture_rows.h"
#include "gpu/native/texture_bc_decode.h"
#include "gpu/native/guest_memory.h"
#include "gpu/native/app_memory.h"
#include "gpu/native/write_watch.h"

#include <atomic>
#include <mutex>

#include "gpu/native/prompts.h"

#include "platform/cvars.h"
#include <rex/xenos/texture.h>
#include <rex/xenos/format.h>
#include <rex/xenos/state.h>
#include <rex/logging/log_category.h>

#include <xxhash.h>
#include <format>

#include <algorithm>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <cstring>

SST_CVAR(bool, native_texture_watch, true, "Native renderer: textures whose guest pages the write watch saw unwritten are not hashed again (re-checked every 60 frames); false: hashed as before (CPU load)");
SST_CVAR(bool, native_textures, true, "Native renderer: emulate textures (false = white placeholders)");
#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif
#if (defined(__APPLE__) && TARGET_OS_IPHONE) || defined(__ANDROID__)
#define SST_ANISO_CAP_DEFAULT 4 // (phones: the court seen at a grazing angle fills most of the 3D scene, and each anisotropic tap there costs)
#else
#define SST_ANISO_CAP_DEFAULT 16
#endif
SST_CVAR(int32_t, native_anisotropy_max, SST_ANISO_CAP_DEFAULT, "Native renderer: the most anisotropic filtering the game's own requests get (1 = none; phones default to 4, others 16)");
SST_CVAR(int32_t, native_anisotropy, -1, "Native renderer: anisotropic filtering. -1 = as the game asks, 0 = off, 2 / 4 / 8 / 16 = force that level on mipmapped linear textures");
SST_CVAR(int32_t, native_texture_budget_mb, 1536, "Native renderer: video memory for textures before unused ones are freed");
SST_CVAR(bool, native_texture_srgb, false, "Native renderer: sample gamma textures as sRGB (linearised). Off until render targets are emulated with gamma, which re-encodes the result");

SST_CVAR(bool, native_bc1_16bit, true, "Native renderer: on GPUs without BC formats (iPhone), DXT1 textures are kept in 16 bits a texel (5:6:5, or 5:5:5:1 with transparency) instead of 32 - half the memory and bandwidth (read at start)");

namespace sst::native
{
  void TextureCache::AddSnapshot(uint32_t begin, uint32_t end, const uint8_t *data)
  {
    if (data && end > begin)
      snapshots_.push_back({begin, end, data});
  }

  const uint8_t *TextureCache::Source(uint32_t addr, uint32_t size) const
  {
    for (const Snapshot &s : snapshots_)
    {
      if (addr >= s.begin && uint64_t(addr) + size <= s.end)
        return s.data - s.begin;
    }

    return membase_;
  }

  namespace xenos = rex::xenos;
  namespace texture_util = rex::xenos;
  using namespace texture_format;
  using rex::xenos::FormatInfo;

  namespace
  {
    constexpr uint32_t kGuestPhysicalSize = 0x20000000u;
    constexpr uint64_t kFrameUploadLimit = 64ull << 20; // new textures per frame (bytes)

  }

  bool TextureCache::Initialize(gfx::Device &device, const uint8_t *physical_membase, uint32_t srv_first, uint32_t srv_count, uint32_t sampler_first, uint32_t sampler_count)
  {
    device_ = &device;
    membase_ = physical_membase;
    srv_next_ = srv_first;
    srv_end_ = srv_first + srv_count;
    sampler_first_ = sampler_first;
    sampler_next_ = sampler_first;
    sampler_end_ = sampler_first + sampler_count;

    bc1_16bit_ = sst::cvars::native_bc1_16bit.Get() && device.SupportsSampling(DXGI_FORMAT_B5G5R5A1_UNORM) && device.SupportsSampling(DXGI_FORMAT_B5G6R5_UNORM);

    // BC formats the GPU can't sample are decoded on the CPU (iPhone GPUs through MoltenVK have none)
    static const DXGI_FORMAT kBc[] = {DXGI_FORMAT_BC1_UNORM, DXGI_FORMAT_BC2_UNORM, DXGI_FORMAT_BC3_UNORM, DXGI_FORMAT_BC4_UNORM, DXGI_FORMAT_BC5_UNORM};
    decode_mask_ = 0;

    for (uint32_t i = 0; i < 5; ++i)
    {
      if (!device.SupportsSampling(kBc[i]))
        decode_mask_ |= 1u << i;
    }

    if (decode_mask_)
      REXLOG_WARN("[sst-native] this GPU can't sample {}{}{}{}{}: those textures are decoded on the CPU (RGBA8{})", decode_mask_ & 1 ? "BC1 " : "", decode_mask_ & 2 ? "BC2 " : "", decode_mask_ & 4 ? "BC3 " : "", decode_mask_ & 8 ? "BC4 " : "", decode_mask_ & 16 ? "BC5 " : "", bc1_16bit_ && (decode_mask_ & 1) ? "; BC1 in 16 bits: 5:6:5, or 5:5:5:1 with transparency" : "");

    return true;
  }

  texture_format::HostFormat TextureCache::Host(uint32_t guest_format) const
  {
    HostFormat hf = GetHostFormat(guest_format);

    if (!hf.block || !decode_mask_)
      return hf;

    int kind = -1;

    switch (hf.unorm)
    {
    case DXGI_FORMAT_BC1_UNORM:
      kind = 0;
      break;
    case DXGI_FORMAT_BC2_UNORM:
      kind = 1;
      break;
    case DXGI_FORMAT_BC3_UNORM:
      kind = 2;
      break;
    case DXGI_FORMAT_BC4_UNORM:
      kind = 3;
      break;
    case DXGI_FORMAT_BC5_UNORM:
      kind = 4;
      break;
    default:
      break;
    }

    if (kind < 0 || !(decode_mask_ & (1u << kind)))
      return hf;

    // Still sized in whole 4x4 blocks (Create), stored as texels; host_bpb is a 4x4 texel block, so the row copier (texture_rows.h) stays out of it
    const uint32_t channels = bc_decode::Channels(bc_decode::Kind(kind));
    hf.unorm = channels == 4 ? DXGI_FORMAT_R8G8B8A8_UNORM : channels == 2 ? DXGI_FORMAT_R8G8_UNORM
                                                                          : DXGI_FORMAT_R8_UNORM;
    hf.snorm = DXGI_FORMAT_UNKNOWN;
    hf.host_bpb = uint8_t(16 * channels);
    hf.decode = uint8_t(kind + 1);

    // BC1 (DXT1) at 16 bits a texel instead of 32 (halves its memory): 5:6:5 holds its endpoints and blends; a texture using transparent texels gets 5:5:5:1 (Create picks from the data)
    if (kind == 0 && bc1_16bit_)
    {
      hf.unorm = DXGI_FORMAT_B5G5R5A1_UNORM;
      hf.host_bpb = 32;
    }

    return hf;
  }

  void TextureCache::Shutdown()
  {
    textures_.clear();
    deferred_.clear();
    samplers_.clear();
    srv_free_.clear();
  }

  void TextureCache::BeginFrame(uint64_t frame, uint64_t completed_fence, uint64_t frame_fence)
  {
    frame_ = frame;
    frame_fence_ = frame_fence;
    frame_upload_bytes_ = 0;

    if ((frame & 63) == 0)
      guest_watch::Prune(frame);

    for (size_t i = 0; i < deferred_.size();)
    {
      if (deferred_[i].fence <= completed_fence)
      {
        srv_free_.insert(srv_free_.end(), deferred_[i].slots.begin(), deferred_[i].slots.end());
        deferred_[i] = std::move(deferred_.back());
        deferred_.pop_back();
      }
      else
      {
        ++i;
      }
    }

    if (total_bytes_ > Budget())
      Evict();

#if defined(SST_APP_MEMORY_LIMITED)
    // Textures not drawn for 10 s go, whatever the budget (otherwise the last courts' textures stay until Metal refuses a heap)
    if ((frame & 63) == 0 && total_bytes_ > (96ull << 20))
      EvictUnused(600);
#endif
  }

  void TextureCache::EvictUnused(uint64_t frames)
  {
    for (auto it = textures_.begin(); it != textures_.end();)
    {
      if (it->second->used_frame + frames >= frame_)
      {
        ++it;
        continue;
      }

      Deferred d;
      d.fence = frame_fence_;
      d.resource = std::move(it->second->resource);

      for (const auto &[view, slot] : it->second->views)
        d.slots.push_back(slot);

      total_bytes_ -= std::min(total_bytes_, it->second->bytes);
      deferred_.push_back(std::move(d));
      it = textures_.erase(it);
      ++stats_.evicted;
    }
  }

  uint64_t TextureCache::Budget() const
  {
    uint64_t budget = uint64_t(std::max(sst::cvars::native_texture_budget_mb.Get(), 64)) << 20;

#if defined(SST_APP_MEMORY_LIMITED)
    budget = std::min(budget, kLimitedTextureBudget);

    // Close to the app's limit: down to what's in use (textures not drawn in the last 4 frames go)
    if (AppMemoryHeadroom() < kLowHeadroom || MemoryShortRecently() || (device_ && device_->GpuMemoryUsed() > GpuMemoryHigh()))
      budget = std::min(budget, std::max<uint64_t>(total_bytes_ / 2, 64ull << 20));
#endif

    return budget;
  }

  void TextureCache::Evict()
  {
    const uint64_t budget = Budget();
    const uint64_t target = budget - budget / 5;
    std::vector<std::pair<uint64_t, uint64_t>> candidates; // (used frame, key hash)

    for (const auto &[hash, t] : textures_)
    {
      if (t->used_frame + 4 < frame_)
        candidates.emplace_back(t->used_frame, hash);
    }

    std::sort(candidates.begin(), candidates.end());

    for (const auto &[used, hash] : candidates)
    {
      if (total_bytes_ <= target)
        break;

      auto it = textures_.find(hash);
      Deferred d;
      d.fence = frame_fence_;
      d.resource = std::move(it->second->resource);

      for (const auto &[view, slot] : it->second->views)
        d.slots.push_back(slot);

      total_bytes_ -= std::min(total_bytes_, it->second->bytes);
      deferred_.push_back(std::move(d));
      textures_.erase(it);
      ++stats_.evicted;
    }
  }

  uint32_t TextureCache::AllocateSrvSlot()
  {
    if (!srv_free_.empty())
    {
      const uint32_t s = srv_free_.back();
      srv_free_.pop_back();
      return s;
    }

    if (srv_next_ < srv_end_)
      return srv_next_++;

    ++stats_.srv_full;
    return kNone;
  }

  // Does this BC1 texture use transparent texels (3-colour block, c0 <= c1, index 3)? Scans up to 4 MB of guest blocks in place (tiling only moves blocks); unknown -> true
  bool TextureCache::Bc1Transparent(const Key &k) const
  {
    const auto dim = xenos::DataDimension(k.dimension);
    const texture_util::GuestTextureLayout layout = texture_util::GetGuestTextureLayout(dim, k.pitch, k.width, k.height, k.depth_or_array, k.tiled != 0, xenos::TextureFormat(k.format), k.packed != 0, k.base_page != 0, k.mip_max);
    const uint64_t begin = k.base_page ? uint64_t(k.base_page) << 12 : uint64_t(k.mip_page) << 12;
    const uint64_t size = k.base_page ? layout.base.level_data_extent_bytes : layout.mips_total_extent_bytes;

    if (!begin || !size || size > (4u << 20) || begin + size > kGuestPhysicalSize)
      return true;

    const uint8_t *p = membase_ + begin;

    for (uint64_t off = 0; off + 8 <= size; off += 8)
    {
      uint8_t b[8];
      std::memcpy(b, p + off, 8);
      texture_format::SwapEndian(b, 8, k.endian);
      const uint16_t c0 = uint16_t(b[0] | (b[1] << 8)), c1 = uint16_t(b[2] | (b[3] << 8));

      if (c0 > c1)
        continue;

      const uint32_t bits = uint32_t(b[4]) | (uint32_t(b[5]) << 8) | (uint32_t(b[6]) << 16) | (uint32_t(b[7]) << 24);

      // (any 2-bit index equal to 3: both bits of a pair set)
      if (bits & (bits >> 1) & 0x55555555u)
        return true;
    }

    return false;
  }

  TextureCache::Texture *TextureCache::Create(const Key &k, uint64_t hash)
  {
    const HostFormat hf = Host(k.format);
    DXGI_FORMAT format = k.signed_mode == 1 ? hf.snorm : hf.unorm;

    if (k.signed_mode == 2)
      format = SrgbVariant(hf.unorm);

    const auto dim = xenos::DataDimension(k.dimension);
    const bool is3d = dim == xenos::DataDimension::k3D;

    if (format == DXGI_FORMAT_B5G5R5A1_UNORM && hf.decode == 1 && !Bc1Transparent(k))
      format = DXGI_FORMAT_B5G6R5_UNORM;

    auto t = std::make_unique<Texture>();
    t->key = k;
    t->dxgi_format = uint32_t(format);
    t->host_width = hf.block ? (k.width + 3) & ~3u : k.width;
    t->host_height = hf.block ? (k.height + 3) & ~3u : k.height;
    t->levels = k.mip_max + 1;
    t->array_size = is3d ? 1 : k.depth_or_array;
    t->depth = is3d ? k.depth_or_array : 1;

    D3D12_RESOURCE_DESC desc = {};
    desc.Dimension = is3d ? D3D12_RESOURCE_DIMENSION_TEXTURE3D : D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = t->host_width;
    desc.Height = t->host_height;
    desc.DepthOrArraySize = UINT16(is3d ? t->depth : t->array_size);
    desc.MipLevels = UINT16(t->levels);
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    t->resource = device_->CreateTexture(desc, D3D12_RESOURCE_STATE_COPY_DEST);

    if (!t->resource)
    {
      ++stats_.failed;

      if (LogOnce(0x100000000ull | hash))
        REXLOG_WARN("[sst-native] texture: failed to create {}x{}x{} {} mips {} (DXGI {})", t->host_width, t->host_height, desc.DepthOrArraySize, FormatName(k.format), t->levels, uint32_t(format));

      return nullptr;
    }

    {
      t->resource->SetName(std::format("sst texture {:08X} {}x{} {}", k.base_page << 12, k.width, k.height, FormatName(k.format)));
    }

    t->bytes = device_->TextureBytes(desc);
    total_bytes_ += t->bytes;

    const texture_util::GuestTextureLayout layout = texture_util::GetGuestTextureLayout(dim, k.pitch, k.width, k.height, k.depth_or_array, k.tiled != 0, xenos::TextureFormat(k.format), k.packed != 0, k.base_page != 0, k.mip_max);
    t->base_size = k.base_page ? layout.base.level_data_extent_bytes : 0;
    t->mip_size = k.mip_page ? layout.mips_total_extent_bytes : 0;

    if (t->base_size <= (16u << 20) && t->mip_size <= (16u << 20))
      guest_watch::KnownTexture(k.base_page, {k.base_page << 12, t->base_size, k.mip_page << 12, t->mip_size, false});

    ++stats_.created;

    // The first 48
    if (stats_.logged < 48)
    {
      ++stats_.logged;
      REXLOG_INFO("[sst-native] texture #{}: {}x{}{} {} {} {}, mips {}-{}{}, base {:08X} ({} bytes), mips {:08X} ({} bytes), endian {}{} -> DXGI {}", stats_.created, k.width, k.height,
                  dim == xenos::DataDimension::k3D ? std::format("x{}", k.depth_or_array) : dim == xenos::DataDimension::kCube ? std::string(" cube")
                                                                                        : k.depth_or_array > 1                 ? std::format(" [{}]", k.depth_or_array)
                                                                                                                               : std::string(),
                  FormatName(k.format), k.tiled ? "tiled" : "linear", std::format("pitch {}", k.pitch << 5), k.mip_min, k.mip_max, k.packed ? " (packed tail)" : "", k.base_page << 12, t->base_size, k.mip_page << 12, t->mip_size, k.endian,
                  k.signed_mode == 1 ? ", signed" : k.signed_mode == 2 ? ", sRGB"
                                                                       : "",
                  uint32_t(format));
    }

    Texture *raw = t.get();
    textures_.emplace(hash, std::move(t));
    return raw;
  }

  bool TextureCache::WatchUsable(const Texture &t) const
  {
    return !watch_off_ && !t.no_watch && sst::cvars::native_texture_watch.Get() && write_watch::Enabled() && t.key.base_page && t.base_size;
  }

  uint32_t TextureCache::WatchStamp(const Texture &t) const
  {
    uint32_t stamp = write_watch::Stamp(t.key.base_page << 12, t.base_size);

    if (t.key.mip_page && t.mip_size)
      stamp += write_watch::Stamp(t.key.mip_page << 12, t.mip_size) * 3;

    return stamp;
  }

  void TextureCache::WatchArm(const Texture &t) const
  {
    write_watch::Arm(t.key.base_page << 12, t.base_size);

    if (t.key.mip_page && t.mip_size)
      write_watch::Arm(t.key.mip_page << 12, t.mip_size);
  }

  uint64_t TextureCache::HashGuest(const Texture &t) const
  {
    // (one hashing state, reused: creating one per check allocated)
    if (!hash_state_)
      hash_state_ = XXH3_createState();

    XXH3_state_t *st = static_cast<XXH3_state_t *>(hash_state_);
    XXH3_64bits_reset(st);

    auto add = [&](uint32_t page, uint32_t size)
    {
      const uint32_t addr = page << 12;

      if (!page || !size || addr >= kGuestPhysicalSize)
        return;

      size = std::min(size, kGuestPhysicalSize - addr);
      XXH3_64bits_update(st, Source(addr, size) + addr, size);
    };

    add(t.key.base_page, t.base_size);
    add(t.key.mip_page, t.mip_size);
    return XXH3_64bits_digest(st);
  }

  bool TextureCache::Upload(gfx::CommandList &list, const AllocateFn &allocate, Texture &t)
  {
    const Key &k = t.key;
    const HostFormat hf = Host(k.format);
    const FormatInfo *fi = FormatInfo::Get(k.format);

    if (!fi || hf.load == Load::kNone)
      return false;

    const uint32_t bw = fi->block_width, bh = fi->block_height, bpb = fi->GetBytesPerBlock();

    if (!bpb || bpb > 16)
      return false;

    const uint32_t bpb_log2 = Log2Floor(bpb);
    const auto dim = xenos::DataDimension(k.dimension);
    const bool is3d = dim == xenos::DataDimension::k3D;
    const auto format = xenos::TextureFormat(k.format);
    const texture_util::GuestTextureLayout layout = texture_util::GetGuestTextureLayout(dim, k.pitch, k.width, k.height, k.depth_or_array, k.tiled != 0, format, k.packed != 0, k.base_page != 0, k.mip_max);

    const D3D12_RESOURCE_DESC &desc = t.resource->desc;
    const uint32_t subresources = t.levels * t.array_size;
    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> fp(subresources);
    std::vector<uint32_t> rows(subresources);
    std::vector<uint64_t> row_bytes(subresources);
    uint64_t total = 0;
    device_->Footprints(desc, 0, subresources, fp.data(), rows.data(), row_bytes.data(), &total);
    const UploadSpace up = allocate(size_t(total));

    if (!up.cpu)
      return false;

    const auto start = std::chrono::steady_clock::now();
    std::vector<uint32_t> loaded;
    uint8_t block[16];

    // Button-icon atlas pages: the icons follow the input device in use (prompts.h)
    int prompt_page = -1;

    if (format == xenos::TextureFormat::k_DXT2_3 && k.tiled && k.mip_max == 0 && k.base_page && dim == xenos::DataDimension::k2DOrStacked && t.base_size >= 4096 && (uint64_t(k.base_page) << 12) + 4096 <= kGuestPhysicalSize)
      prompt_page = prompts::MatchPage(membase_ + (size_t(k.base_page) << 12), k.width, k.height);

    t.prompt_page = prompt_page;
    t.prompt_generation = prompt_page >= 0 ? prompts::Generation() : 0;

    if (prompt_page >= 0)
      prompts::BeginPage(prompt_page);

    // Whole rows at a time for plain copies (texture_rows.h); the button atlas needs every block (prompts::Block)
    const bool copy_rows = prompt_page < 0 && texture_rows::CanCopyRows(hf.load, hf.host_bpb, bpb, k.endian, k.tiled != 0, is3d);
    thread_local std::vector<uint8_t> row_scratch;

    for (uint32_t level = k.mip_min; level <= k.mip_max; ++level)
    {
      const bool is_base = level == 0;

      if (is_base ? !k.base_page : !k.mip_page)
        continue;

      const uint32_t stored = std::min(level, layout.packed_level);
      const texture_util::GuestTextureLayout::Level &lay = is_base ? layout.base : layout.mips[stored];
      const uint32_t level_addr = is_base ? (k.base_page << 12) : (k.mip_page << 12) + layout.mip_offsets_bytes[stored];

      // This frame's copy of the data (volatile textures), else guest memory
      const uint32_t region_begin = is_base ? (k.base_page << 12) : (k.mip_page << 12);
      const uint32_t region_size = is_base ? t.base_size : t.mip_size;
      const uint8_t *src_mem = Source(region_begin, region_size);
      const uint64_t region_end = uint64_t(region_begin) + region_size;

      if (src_mem != membase_)
        ++stats_.from_snapshots;

      uint32_t ox = 0, oy = 0, oz = 0;

      if (level >= layout.packed_level)
        texture_util::GetPackedMipOffset(k.width, k.height, t.depth, format, level, ox, oy, oz);

      const uint32_t gw = std::max(k.width >> level, 1u), gh = std::max(k.height >> level, 1u);
      const uint32_t gd = std::max(t.depth >> level, 1u);
      const uint32_t gbx = (gw + bw - 1) / bw, gby = (gh + bh - 1) / bh;
      const uint32_t pitch_blocks = lay.row_pitch_bytes / bpb;

      for (uint32_t slice = 0; slice < t.array_size; ++slice)
      {
        const uint32_t sub = level + slice * t.levels;
        const D3D12_PLACED_SUBRESOURCE_FOOTPRINT &f = fp[sub];
        const uint32_t host_cols = uint32_t(row_bytes[sub] / hf.host_bpb);
        const uint32_t slice_addr = level_addr + slice * lay.array_layer_stride_bytes;

        // BC blocks the GPU can't sample: each guest block becomes 4x4 texels across 4 host rows
        if (hf.decode)
        {
          const auto kind = bc_decode::Kind(hf.decode - 1);
          const uint32_t ch = bc_decode::Channels(kind);
          // (BC1 kept in 16 bits: 5:6:5 or 5:5:5:1, the texture's own format)
          const int pack16 = t.dxgi_format == DXGI_FORMAT_B5G6R5_UNORM ? 1 : t.dxgi_format == DXGI_FORMAT_B5G5R5A1_UNORM ? 2
                                                                                                                         : 0;
          const uint32_t out_bytes = pack16 ? 2 : ch;
          uint8_t packed[32];
          const uint32_t tex_w = f.Footprint.Width, tex_h = f.Footprint.Height;
          const uint32_t bcols = (tex_w + 3) / 4, brows = (tex_h + 3) / 4;
          uint8_t texels[64];

          for (uint32_t z = 0; z < f.Footprint.Depth; ++z)
          {
            for (uint32_t by = 0; by < brows; ++by)
            {
              for (uint32_t bx = 0; bx < bcols; ++bx)
              {
                bool have = bx < gbx && by < gby && z < gd;
                uint64_t addr = 0;

                if (have)
                {
                  const int32_t gx = int32_t(ox + bx), gy = int32_t(oy + by), gz = int32_t(oz + z);
                  const uint64_t offset = k.tiled ? uint64_t(int64_t(is3d ? texture_util::GetTiledOffset3D(gx, gy, gz, pitch_blocks, lay.z_layer_stride_block_rows, bpb_log2) : texture_util::GetTiledOffset2D(gx, gy, pitch_blocks, bpb_log2))) : (uint64_t(gz) * lay.z_layer_stride_block_rows + uint64_t(gy)) * lay.row_pitch_bytes + uint64_t(gx) * bpb;
                  addr = uint64_t(slice_addr) + offset;
                  have = addr + bpb <= kGuestPhysicalSize;
                }

                if (have)
                {
                  std::memcpy(block, (src_mem != membase_ && addr >= region_begin && addr + bpb <= region_end ? src_mem : membase_) + addr, bpb);
                  SwapEndian(block, bpb, k.endian);

                  if (prompt_page >= 0 && is_base && slice == 0 && z == 0)
                    prompts::Block(prompt_page, bx, by, block);

                  bc_decode::Decode(kind, block, texels);
                }
                else
                {
                  std::memset(texels, 0, sizeof(texels));
                }

                const uint32_t cols = std::min(4u, tex_w - bx * 4);
                const uint8_t *src_texels = texels;

                if (pack16)
                {
                  const auto q = [](uint32_t v, uint32_t max)
                  { return (v * max + 127) / 255; };

                  for (uint32_t i = 0; i < 16; ++i)
                  {
                    const uint8_t *c = texels + 4 * i;
                    const uint16_t v = pack16 == 1 ? uint16_t((q(c[0], 31) << 11) | (q(c[1], 63) << 5) | q(c[2], 31)) : uint16_t((c[3] >= 128 ? 0x8000u : 0u) | (q(c[0], 31) << 10) | (q(c[1], 31) << 5) | q(c[2], 31));
                    packed[2 * i] = uint8_t(v);
                    packed[2 * i + 1] = uint8_t(v >> 8);
                  }

                  src_texels = packed;
                }

                for (uint32_t r = 0; r < 4 && by * 4 + r < tex_h; ++r)
                {
                  uint8_t *dst = up.cpu + f.Offset + (size_t(z) * rows[sub] + by * 4 + r) * f.Footprint.RowPitch + size_t(bx) * 4 * out_bytes;
                  std::memcpy(dst, src_texels + r * 4 * out_bytes, cols * out_bytes);
                }
              }
            }
          }

          loaded.push_back(sub);
          continue;
        }

        for (uint32_t z = 0; z < f.Footprint.Depth; ++z)
        {
          for (uint32_t y = 0; y < rows[sub]; ++y)
          {
            uint8_t *dst = up.cpu + f.Offset + (size_t(z) * rows[sub] + y) * f.Footprint.RowPitch;

            if (copy_rows && (!k.tiled || texture_rows::TiledPitchOk(pitch_blocks)))
            {
              const uint32_t cols = y < gby && z < gd ? std::min(gbx, host_cols) : 0;
              const texture_rows::RowSource rs{membase_, src_mem, region_begin, region_end, kGuestPhysicalSize};
              texture_rows::CopyRow(rs, slice_addr, k.tiled != 0, ox, oy + y, oz + z, cols, host_cols, bpb, bpb_log2, pitch_blocks, lay.row_pitch_bytes, lay.z_layer_stride_block_rows, k.endian, row_scratch, dst);
              continue;
            }

            for (uint32_t x = 0; x < host_cols; ++x, dst += hf.host_bpb)
            {
              if (x >= gbx || y >= gby || z >= gd)
              {
                std::memset(dst, 0, hf.host_bpb);
                continue;
              }

              const int32_t gx = int32_t(ox + x), gy = int32_t(oy + y), gz = int32_t(oz + z);
              uint64_t offset;

              if (k.tiled)
              {
                offset = uint64_t(int64_t(is3d ? texture_util::GetTiledOffset3D(gx, gy, gz, pitch_blocks, lay.z_layer_stride_block_rows, bpb_log2) : texture_util::GetTiledOffset2D(gx, gy, pitch_blocks, bpb_log2)));
              }
              else
              {
                offset = (uint64_t(gz) * lay.z_layer_stride_block_rows + uint64_t(gy)) * lay.row_pitch_bytes + uint64_t(gx) * bpb;
              }

              const uint64_t addr = uint64_t(slice_addr) + offset;

              if (addr + bpb > kGuestPhysicalSize)
              {
                std::memset(dst, 0, hf.host_bpb);
                continue;
              }

              std::memcpy(block, (src_mem != membase_ && addr >= region_begin && addr + bpb <= region_end ? src_mem : membase_) + addr, bpb);
              SwapEndian(block, bpb, k.endian);
              Convert(hf.load, block, bpb, dst);

              if (prompt_page >= 0 && is_base && slice == 0 && z == 0)
                prompts::Block(prompt_page, x, y, dst);
            }
          }
        }

        loaded.push_back(sub);
      }
    }

    if (prompt_page >= 0)
      prompts::EndPage(prompt_page);

    stats_.upload_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();

    if (loaded.empty())
      return false;

    const D3D12_RESOURCE_STATES kShaderRead = D3D12_RESOURCE_STATES(D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

    if (t.resident)
      list.Barrier(*t.resource, kShaderRead, D3D12_RESOURCE_STATE_COPY_DEST);

    for (uint32_t sub : loaded)
    {
      D3D12_PLACED_SUBRESOURCE_FOOTPRINT f = fp[sub];
      f.Offset += up.offset;
      list.CopyBufferToTexture(*t.resource, sub, *up.buffer, f);
    }

    list.Barrier(*t.resource, D3D12_RESOURCE_STATE_COPY_DEST, kShaderRead);
    ++stats_.uploads;

    if (t.resident)
      ++stats_.reuploads;

    stats_.upload_bytes += total;
    frame_upload_bytes_ += total;
    return true;
  }

  uint32_t TextureCache::GetTexture(gfx::CommandList &list, const AllocateFn &allocate, const uint32_t fetch[6], uint32_t fetch_dimension)
  {
    if (!sst::cvars::native_textures.Get())
      return kNone;

    ++stats_.lookups;
    xenos::TextureFetch tf;
    std::memcpy(&tf, fetch, sizeof(tf));

    if ((fetch[0] & 3) != 2)
    {
      ++stats_.bad;
      return kNone;
    }

    const uint32_t format = fetch[1] & 0x3F;
    const HostFormat hf = Host(format);

    if (hf.load == Load::kNone)
    {
      ++stats_.unsupported;

      if (LogOnce(0x200000000ull | format))
        REXLOG_WARN("[sst-native] texture: format {} ({}) not supported yet (placeholder)", format, FormatName(format));

      return kNone;
    }

    uint32_t wm1 = 0, hm1 = 0, dm1 = 0, base_page = 0, mip_page = 0, mip_min = 0, mip_max = 0;
    texture_util::GetSubresourcesFromFetchConstant(tf, &wm1, &hm1, &dm1, &base_page, &mip_page, &mip_min, &mip_max);

    if (!base_page && !mip_page)
    {
      ++stats_.bad;
      return kNone;
    }

    // Drawn by the renderer (render-target resolve destination)?
    if (!externals_.empty())
    {
      auto it = externals_.find((fetch[1] >> 12) & 0x1FFFF);

      if (it != externals_.end())
        return GetExternalView(it->second, format, tf.swizzle, fetch_dimension, wm1 + 1, hm1 + 1);
    }

    const auto dim = tf.dimension;

    // Shader dimension (FetchOpDimension: 0 1D, 1 2D, 2 3D/stacked, 3 cube) vs the texture
    uint32_t view_kind = 0; // 0 2D, 1 3D, 2 cube
    bool compatible = false;

    switch (fetch_dimension)
    {
    case 1:
      compatible = dim == xenos::DataDimension::k2DOrStacked && !tf.stacked;
      view_kind = 0;
      break;

    case 2:
      compatible = dim == xenos::DataDimension::k3D;
      view_kind = 1;
      break;

    case 3:
      compatible = dim == xenos::DataDimension::kCube;
      view_kind = 2;
      break;

    default:
      break;
    }

    if (!compatible)
    {
      ++stats_.dimension_mismatch;

      if (LogOnce(0x300000000ull | (uint64_t(fetch_dimension) << 8) | uint64_t(dim) << 4 | uint64_t(tf.stacked)))
        REXLOG_WARN("[sst-native] texture: shader samples dimension {} but the texture is {}{} (placeholder)", fetch_dimension, uint32_t(dim), tf.stacked ? " stacked" : "");

      return kNone;
    }

    // Signedness of the data components the swizzle reads
    const uint32_t swizzle = tf.swizzle;
    const uint32_t signs[4] = {uint32_t(tf.sign_x), uint32_t(tf.sign_y), uint32_t(tf.sign_z), uint32_t(tf.sign_w)};
    uint32_t used_signs = 0; // bit per TextureSign value

    for (uint32_t i = 0; i < 4; ++i)
    {
      const uint32_t v = (swizzle >> (3 * i)) & 7;

      if (v < 4)
        used_signs |= 1u << signs[v];
    }

    uint32_t signed_mode = 0;

    if (used_signs == (1u << 1) && hf.snorm != DXGI_FORMAT_UNKNOWN)
      signed_mode = 1;

    if ((used_signs & (1u << 3)) && sst::cvars::native_texture_srgb.Get() && SrgbVariant(hf.unorm) != hf.unorm)
      signed_mode = 2;

    if (used_signs & ~1u)
    {
      if (LogOnce(0x400000000ull | (uint64_t(format) << 8) | used_signs))
      {
        REXLOG_INFO("[sst-native] texture: {} with signs {}{}{}{} (swizzle {}{}{}{}): {}", FormatName(format), signs[0], signs[1], signs[2], signs[3], kSwizzleChars[swizzle & 7], kSwizzleChars[(swizzle >> 3) & 7], kSwizzleChars[(swizzle >> 6) & 7], kSwizzleChars[(swizzle >> 9) & 7],
                    signed_mode == 1 ? "signed format" : signed_mode == 2 ? "sRGB format"
                                                                          : "sampled as unsigned (not emulated yet)");
      }
    }

    if (tf.exp_adjust != 0 && LogOnce(0x500000000ull | uint32_t(tf.exp_adjust & 63)))
      REXLOG_INFO("[sst-native] texture: exp_adjust {} not emulated yet", int(tf.exp_adjust));

    Key k;
    std::memset(&k, 0, sizeof(k));
    k.base_page = base_page;
    k.mip_page = mip_page;
    k.width = wm1 + 1;
    k.height = hm1 + 1;
    k.depth_or_array = dm1 + 1;
    k.format = format;
    k.endian = uint32_t(tf.endianness);
    k.dimension = uint32_t(dim);
    k.tiled = tf.tiled;
    k.packed = tf.packed_mips;
    k.pitch = tf.pitch;
    k.mip_min = mip_min;
    k.mip_max = mip_max;
    k.signed_mode = signed_mode;
    const uint64_t hash = XXH3_64bits(&k, sizeof(k));

    Texture *t;

    if (auto it = textures_.find(hash); it != textures_.end())
    {
      t = it->second.get();
    }
    else
    {
      t = Create(k, hash);

      if (!t)
        return kNone;
    }

    // Freed by the game while the draw waited (a model loading): placeholder for this draw
    if ((t->key.base_page && t->base_size && !GuestPhysicalReadable(t->key.base_page << 12, t->base_size)) || (t->key.mip_page && t->mip_size && !GuestPhysicalReadable(t->key.mip_page << 12, t->mip_size)))
    {
      ++stats_.bad;
      return kNone;
    }

    t->used_frame = frame_;

    // Spread big loads (match start) over frames so the upload ring stays small
#if defined(SST_APP_MEMORY_LIMITED)
    if (!t->resident && frame_upload_bytes_ > kLimitedFrameUploads)
#else
    if (!t->resident && frame_upload_bytes_ > kFrameUploadLimit)
#endif
    {
      ++stats_.deferred_loads;
      return kDeferred;
    }

    // Button-icon pages are uploaded again when the icons to show change (another input device)
    const bool prompt_stale = t->resident && t->prompt_page >= 0 && t->prompt_generation != prompts::Generation();

    // Textures unchanged for a while are re-checked every 8th frame (staggered); never one the game thread copied for this draw (a paused movie must show its next frame at once)
    const bool snapshot = t->key.base_page && t->base_size && Source(t->key.base_page << 12, t->base_size) != membase_;
    const bool throttled = !prompt_stale && !snapshot && t->resident && t->stable_checks >= 60 && ((frame_ + (hash >> 61)) & 7) != 0;

    if (t->checked_frame != frame_ && throttled)
    {
      t->checked_frame = frame_;
      ++stats_.checks_skipped;
    }

    // The game thread hashed it at draw time (unchanged since its last copy): no need to read guest memory, which the game may be rewriting already
    if (t->checked_frame != frame_ && t->resident && !prompt_stale && !unchanged_.empty())
    {
      for (const auto &[page, h] : unchanged_)
      {
        if (page != t->key.base_page)
          continue;

        if (h == t->content_hash)
        {
          t->checked_frame = frame_;
          ++t->stable_checks;
          ++stats_.unchanged_hits;
        }
        else
        {
          ++stats_.unchanged_misses;
        }

        break;
      }
    }

    // Write watch: pages unwritten since the last unchanged check (re-hashed every kWatchReverifyFrames). Not for the game thread's copies or button icons waiting for new ones
    const bool watch = t->checked_frame != frame_ && !snapshot && !prompt_stale && WatchUsable(*t);
    const uint32_t stamp = watch ? WatchStamp(*t) : 0;

    if (watch && t->resident && t->watch_armed && t->stable_checks >= 2 && stamp == t->watch_stamp && frame_ - t->watch_verified_frame < kWatchReverifyFrames)
    {
      t->checked_frame = frame_;
      ++t->stable_checks;
      ++stats_.watch_trusted;
    }

    if (t->checked_frame != frame_)
    {
      t->checked_frame = frame_;

      // (stamp, arm, then hash: a write after the stamp is either in the bytes hashed or changes the stamp)
      if (watch)
      {
        WatchArm(*t);
        ++stats_.watch_arms;
      }

      const auto start = std::chrono::steady_clock::now();
      const uint64_t h = HashGuest(*t);
      stats_.hashed_bytes += uint64_t(t->base_size) + t->mip_size;
      stats_.hash_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();

      if (t->resident && h == t->content_hash && !prompt_stale)
      {
        ++t->stable_checks;

        if (watch)
        {
          // (written yet unchanged: the texture shares pages with busy data; after a few, it's hashed as before - no more page faults)
          if (t->watch_armed && stamp != t->watch_stamp)
          {
            ++stats_.watch_false;

            if (++t->watch_false_alarms > 8)
              t->no_watch = true;
          }

          t->watch_armed = !t->no_watch;
          t->watch_stamp = stamp;
          t->watch_verified_frame = frame_;
        }
        else
        {
          t->watch_armed = false;
        }
      }
      else
      {
        if (watch && t->resident && t->watch_armed && stamp == t->watch_stamp && !watch_off_)
        {
          watch_off_ = true;
          REXLOG_WARN("[sst-native] texture at {:05X}000 changed without the write watch seeing it; textures are hashed as before for this session", t->key.base_page);
        }

        t->watch_armed = false;
        t->stable_checks = 0;

        // Resident and changed: the game rewrites this texture's memory, so from now on the game thread copies it with every draw
        if (t->resident && !prompt_stale)
          guest_watch::TextureChanged(t->key.base_page, frame_);

        if (Upload(list, allocate, *t))
        {
          t->resident = true;
          t->content_hash = h;
        }
        else
        {
          ++stats_.failed;
        }
      }
    }

    if (!t->resident)
      return kNone;

    const uint32_t view_key = swizzle | (view_kind << 12);

    if (auto it = t->views.find(view_key); it != t->views.end())
      return it->second;

    const uint32_t slot = AllocateSrvSlot();

    if (slot == kNone)
      return kNone;

    D3D12_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.Format = DXGI_FORMAT(t->dxgi_format);
    uint32_t mapping = 0;

    for (uint32_t i = 0; i < 4; ++i)
    {
      const uint32_t v = (swizzle >> (3 * i)) & 7;
      const uint32_t c = v < 4 ? (hf.swizzle >> (3 * v)) & 7 : v == 5 ? D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1
                                                                      : D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0;
      mapping |= c << (3 * i);
    }

    sd.Shader4ComponentMapping = mapping | (1u << 12);
    const UINT most_detailed = k.mip_min, mip_count = k.mip_max - k.mip_min + 1;

    switch (view_kind)
    {
    case 0:
      sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
      sd.Texture2D.MostDetailedMip = most_detailed;
      sd.Texture2D.MipLevels = mip_count;
      break;

    case 1:
      sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
      sd.Texture3D.MostDetailedMip = most_detailed;
      sd.Texture3D.MipLevels = mip_count;
      break;

    default:
      sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
      sd.TextureCube.MostDetailedMip = most_detailed;
      sd.TextureCube.MipLevels = mip_count;
      break;
    }

    device_->WriteSrv(slot, *t->resource, sd);
    t->views.emplace(view_key, slot);
    return slot;
  }

  void TextureCache::SetExternal(uint32_t base_page, const External &e)
  {
    // (changed in place - the 3D scene's page, every frame: its views released once the GPU is past this frame, the game thread's watch left on)
    if (auto it = externals_.find(base_page); it != externals_.end())
    {
      Deferred d;
      d.fence = frame_fence_;

      for (const auto &[view, slot] : it->second.views)
        d.slots.push_back(slot);

      deferred_.push_back(std::move(d));
      it->second.views.clear();
      it->second.info = e;
      return;
    }

    RemoveExternal(base_page);
    externals_[base_page].info = e;
    guest_watch::ExternalTexture(base_page, true); // the game thread stops copying its guest memory for UI draws (3.6 MB a frame for the 1280x720 one)
  }

  void TextureCache::RemoveExternal(uint32_t base_page)
  {
    auto it = externals_.find(base_page);

    if (it == externals_.end())
      return;

    guest_watch::ExternalTexture(base_page, false);

    Deferred d;
    d.fence = frame_fence_;

    for (const auto &[view, slot] : it->second.views)
      d.slots.push_back(slot);

    deferred_.push_back(std::move(d));
    externals_.erase(it);
  }

  uint32_t TextureCache::GetExternalView(ExternalEntry &e, uint32_t guest_format, uint32_t swizzle, uint32_t fetch_dimension, uint32_t width, uint32_t height)
  {
    // 2D fetches read 2D textures; 3D fetches read volumes (stacked textures the renderer keeps as Texture3D)
    const bool want_volume = fetch_dimension == 2;

    if (fetch_dimension != 1 && fetch_dimension != 2)
      return kNone;

    if (want_volume != e.info.volume || width > e.info.width || height > e.info.height)
    {
      ++stats_.external_mismatch;

      if (LogOnce(0x600000000ull ^ (uint64_t(width) << 16) ^ height ^ (uint64_t(fetch_dimension) << 30)))
        REXLOG_WARN("[sst-native] texture: resolved texture sampled as {} {}x{} but it is {} {}x{}", want_volume ? "3D" : "2D", width, height, e.info.volume ? "3D" : "2D", e.info.width, e.info.height);

      return kNone;
    }

    ++stats_.external_hits;
    const uint32_t view_key = swizzle | (uint32_t(want_volume) << 12) | (uint32_t(e.info.swap_rb) << 13);

    if (auto it = e.views.find(view_key); it != e.views.end())
      return it->second;

    const uint32_t slot = AllocateSrvSlot();

    if (slot == kNone)
      return kNone;

    const HostFormat hf = Host(guest_format);
    const uint16_t data_swizzle = hf.load != Load::kNone ? hf.swizzle : kRGBA;
    D3D12_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.Format = DXGI_FORMAT(e.info.dxgi_format);
    uint32_t mapping = 0;

    for (uint32_t i = 0; i < 4; ++i)
    {
      const uint32_t v = (swizzle >> (3 * i)) & 7;
      uint32_t c = v < 4 ? (data_swizzle >> (3 * v)) & 7 : v == 5 ? D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1
                                                                  : D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0;

      // (red where the fetch expects blue, as the resolve would have stored them)
      if (e.info.swap_rb && (c == 0 || c == 2))
        c ^= 2;
      mapping |= c << (3 * i);
    }

    sd.Shader4ComponentMapping = mapping | (1u << 12);

    if (want_volume)
    {
      sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
      sd.Texture3D.MipLevels = 1;
    }
    else
    {
      sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
      sd.Texture2D.MipLevels = 1;
    }

    device_->WriteSrv(slot, *e.info.resource, sd);
    e.views.emplace(view_key, slot);
    return slot;
  }

  uint32_t TextureCache::GetSampler(const uint32_t fetch[6], const TextureFetchUse &use)
  {
    xenos::TextureFetch tf;
    std::memcpy(&tf, fetch, sizeof(tf));
    auto pick = [](uint8_t over, uint32_t base)
    { return over != 3 ? uint32_t(over) : base; };
    const uint32_t mag = pick(use.mag_filter, uint32_t(tf.mag_filter)) & 3;
    const uint32_t min = pick(use.min_filter, uint32_t(tf.min_filter)) & 3;
    const uint32_t mip = pick(use.mip_filter, uint32_t(tf.mip_filter)) & 3;
    uint32_t aniso = use.aniso_filter != 7 ? use.aniso_filter : uint32_t(tf.aniso_filter);

    if (aniso == 7)
      aniso = 0;

    D3D12_SAMPLER_DESC d = {};
    const int32_t force = sst::cvars::native_anisotropy.Get();
    uint32_t max_aniso = aniso >= 2 && aniso <= 5 ? 1u << (aniso - 1) : 1;

    if (force == 0)
      max_aniso = 1;

    if (force > 1 && min == 1 && mip != 2)
      max_aniso = uint32_t(std::min(force, 16));
    else
    {
      const uint32_t cap = uint32_t(std::clamp(sst::cvars::native_anisotropy_max.Get(), 1, 16));

      if (max_aniso > cap)
      {
        static std::atomic<uint32_t> s_logged{0};

        if (s_logged.fetch_add(1) < 4)
          REXLOG_INFO("[sst-native] anisotropic filtering: the game asked for {}x, given {}x (sst_native_anisotropy_max)", max_aniso, cap);

        max_aniso = cap;
      }
    }

    if (max_aniso > 1)
    {
      d.Filter = D3D12_FILTER_ANISOTROPIC;
      d.MaxAnisotropy = max_aniso;
    }
    else
    {
      // D3D12 basic filter: min << 4 | mag << 2 | mip (0 point, 1 linear)
      const uint32_t mip_linear = mip == 1 ? 1 : 0;
      d.Filter = D3D12_FILTER(((min == 1 ? 1 : 0) << 4) | ((mag == 1 ? 1 : 0) << 2) | mip_linear);
      d.MaxAnisotropy = 1;
    }

    d.AddressU = AddressMode(tf.clamp_x);
    d.AddressV = AddressMode(tf.clamp_y);
    d.AddressW = AddressMode(tf.clamp_z);
    const float bias = float(tf.lod_bias) * (1.0f / 32.0f) + use.lod_bias;
    d.MipLODBias = std::clamp(bias, -16.0f, 15.99f);
    d.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;

    if (tf.border_color == xenos::BorderColor::k_ABGR_White)
      d.BorderColor[0] = d.BorderColor[1] = d.BorderColor[2] = d.BorderColor[3] = 1.0f;

    d.MinLOD = 0;
    d.MaxLOD = mip == 2 ? 0.0f : D3D12_FLOAT32_MAX; // kBaseMap: the base level only

    const uint64_t hash = XXH3_64bits(&d, sizeof(d));

    if (auto it = samplers_.find(hash); it != samplers_.end())
      return it->second;

    if (sampler_next_ >= sampler_end_)
    {
      ++stats_.sampler_full;
      return sampler_first_ ? sampler_first_ - 1 : 0;
    }

    const uint32_t slot = sampler_next_++;
    device_->WriteSampler(slot, d);
    samplers_.emplace(hash, slot);
    return slot;
  }

  std::string TextureCache::StatusLine() const
  {
    // (live memory by host format, the biggest five: what to make smaller next)
    std::unordered_map<uint32_t, std::pair<uint64_t, uint32_t>> by_format;

    for (const auto &[hash, t] : textures_)
    {
      auto &f = by_format[uint32_t(t->dxgi_format)];
      f.first += t->bytes;
      ++f.second;
    }

    std::vector<std::pair<uint32_t, std::pair<uint64_t, uint32_t>>> formats(by_format.begin(), by_format.end());
    std::sort(formats.begin(), formats.end(), [](const auto &a, const auto &b)
              { return a.second.first > b.second.first; });
    std::string by;

    for (size_t i = 0; i < formats.size() && i < 5; ++i)
      by += std::format("{}DXGI {} {} MB ({})", i ? ", " : "; by format: ", formats[i].first, formats[i].second.first >> 20, formats[i].second.second);

    return std::format("textures: {} live ({} MB{}), {} lookups, created {}, uploads {} (re-uploads {}) {:.1f} MB in {:.1f} ms, hashed {:.1f} MB in {:.1f} ms, unsupported {}, bad {}, dimension mismatches {}, failed {}, evicted {}, loads deferred {}, checks skipped (stable) {}, loads from draw-time copies {}, unchanged per the game thread {} (not matching {}), vouched for by the write watch {} ({} arms, {} false alarms{}), resolved-texture reads {} (size mismatches {}), samplers {}{}{}",
                       textures_.size(), total_bytes_ >> 20, by, stats_.lookups, stats_.created, stats_.uploads, stats_.reuploads, double(stats_.upload_bytes) / (1 << 20), stats_.upload_ms, double(stats_.hashed_bytes) / (1 << 20), stats_.hash_ms, stats_.unsupported, stats_.bad, stats_.dimension_mismatch, stats_.failed, stats_.evicted, stats_.deferred_loads, stats_.checks_skipped, stats_.from_snapshots, stats_.unchanged_hits, stats_.unchanged_misses, stats_.watch_trusted, stats_.watch_arms, stats_.watch_false, watch_off_ ? ", off" : "", stats_.external_hits, stats_.external_mismatch, samplers_.size(), stats_.srv_full ? std::format(", SRV heap full x{}", stats_.srv_full) : std::string(), stats_.sampler_full ? std::format(", sampler heap full x{}", stats_.sampler_full) : std::string());
  }
}
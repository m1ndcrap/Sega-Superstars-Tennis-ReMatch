// Native renderer: the textures a draw samples

#include "gpu/native/draw_context.h"
#include "gpu/native/renderer_debug.h"

namespace sst::native
{
  using namespace renderer_detail;

  // A vertex shader taking blend weights / indices (D3DDECLUSAGE_BLENDWEIGHT 1, BLENDINDICES 2): skinned models, characters and NPCs. CHAR / COURT SHADOWS split casters by it
  bool Renderer::Skinned(const ShaderEntry *vs) const
  {
    if (!vs)
      return false;

    // (blend weights or indices: right on every court but OutRun's - see CharacterDraw)
    return std::any_of(vs->vertex_inputs.begin(), vs->vertex_inputs.end(), [](const auto &in)
                       { return in.usage == 1 || in.usage == 2; });
  }

  // A pixel shader with a 3D texture fetch: the stacked shadow map (the court's lit draws, for COURT SHADOWS OFF's darkening)
  bool Renderer::SamplesVolume(const ShaderEntry *ps)
  {
    if (!ps)
      return false;

    const TextureUsage &u = GetTextureUsage(ps);

    for (uint32_t i = 0; i < 32; ++i)
    {
      if (((u.mask >> i) & 1) && u.uses[i].dimension == 3)
        return true;
    }

    return false;
  }

  const Renderer::TextureUsage &Renderer::GetTextureUsage(const ShaderEntry *entry)
  {
    if (entry->render_texture_usage)
      return *static_cast<const TextureUsage *>(entry->render_texture_usage);

    TextureUsage &u = texture_usage_.try_emplace(entry).first->second;
    u = {};
    entry->render_texture_usage = &u;
    const std::vector<uint8_t> &ct = entry->container;

    auto ct32 = [&](size_t at) -> uint32_t
    {
      return at + 4 <= ct.size() ? (uint32_t(ct[at]) << 24) | (uint32_t(ct[at + 1]) << 16) | (uint32_t(ct[at + 2]) << 8) | ct[at + 3] : 0;
    };

    const uint32_t vsz = ct32(4), shader_off = ct32(0x18);
    const uint32_t phys_off = ct32(shader_off), bytes = ct32(size_t(shader_off) + 4);

    if (!bytes || size_t(vsz) + phys_off + bytes > ct.size())
      return u;

    std::vector<uint32_t> ucode(bytes / 4);

    for (size_t i = 0; i < ucode.size(); ++i)
      ucode[i] = ct32(size_t(vsz) + phys_off + 4 * i);

    u.mask = TextureFetchUsage(ucode.data(), uint32_t(ucode.size()), u.uses);

    for (uint32_t i = 0; i < 32; ++i)
    {
      if (!((u.mask >> i) & 1))
        continue;

      if (i >= 16 && LogOnce(0xD000000000000000ull ^ entry->hash))
        REXLOG_WARN("[sst-native] shader {:016X} samples fetch constant {} (>= 16, not bound)", entry->hash, i);

      if (u.uses[i].mixed_dimensions && LogOnce(0xD100000000000000ull ^ entry->hash))
        REXLOG_WARN("[sst-native] shader {:016X} samples fetch constant {} with several dimensions", entry->hash, i);
    }

    return u;
  }

  void Renderer::BindTextures(const uint8_t *base, uint32_t dev, const ShaderEntry *vs_entry, const ShaderEntry *ps_entry, uint32_t *sc)
  {
    if (!textures_)
      return;

    const TextureCache::AllocateFn allocate = [this](size_t size)
    {
      const Upload u = Allocate(size, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
      return TextureCache::UploadSpace{u.cpu, u.buffer, u.offset};
    };

    bool textured = false, placeholder = false;

    for (const ShaderEntry *e : {vs_entry, ps_entry})
    {
      if (!e)
        continue;

      const TextureUsage &u = GetTextureUsage(e);

      for (uint32_t i = 0; i < 16; ++i)
      {
        if (!((u.mask >> i) & 1))
          continue;

        const TextureFetchUse &use = u.uses[i];
        uint32_t fetch[6];

        for (uint32_t k = 0; k < 6; ++k)
          fetch[k] = be32(base, dev + kDevFetchConstants + 24 * i + 4 * k);

        const uint32_t dimension = use.dimension ? use.dimension - 1u : 1u;

        if (!composite_pages_.empty() && composite_pages_.count((fetch[1] >> 12) & 0x1FFFF))
          draw_composite_ = true;

        if (scene_depth_frame_ == submitted_ && ((fetch[1] >> 12) & 0x1FFFF) == scene_depth_page_)
          draw_reads_scene_depth_ = true;

        // A front-buffer page whose copy the present skipped, sampled: it holds an older frame. Off for the rest of the session
        if (!front_skipped_.empty() && front_skipped_.count((fetch[1] >> 12) & 0x1FFFF))
        {
          REXLOG_WARN("[sst-native] front-buffer page {:08X} sampled by a draw after its copy was skipped: showing the frame's target directly is off from now on", fetch[1] & ~0xFFFu);
          front_defer_off_ = true;
          front_skipped_.clear();
        }

        if ((fetch[1] & 0x3F) == 2 && (fetch[2] & 0x1FFF) + 1 == 1280 && ((fetch[2] >> 13) & 0x1FFF) + 1 >= 720 && ((fetch[2] >> 13) & 0x1FFF) + 1 <= 736)
          draw_movie_ = true;

        if (capture_active_ || trace_draw_)
          draw_textures_ += std::format(" t{}={:08X}:{}x{} fmt {} dim {} fetchdim {}{}", i, fetch[1] & ~0xFFFu, (fetch[2] & 0x1FFF) + 1, ((fetch[2] >> 13) & 0x1FFF) + 1, fetch[1] & 0x3F, (fetch[5] >> 9) & 3, dimension, composite_pages_.count((fetch[1] >> 12) & 0x1FFFF) ? "c" : "");

        uint32_t slot = textures_->GetTexture(TextureUploadList(), allocate, fetch, dimension);

        // A texture still loading (the frame's upload budget spent): the draw waits for it rather than flashing the white placeholder (draw_texture_deferred_)
        if (slot == TextureCache::kDeferred)
        {
          draw_texture_deferred_ = true;
          slot = TextureCache::kNone;
        }

        if (slot != TextureCache::kNone)
        {
          textured = true;

          if (dimension == 2)
            sc[16 + i] = slot;
          else if (dimension == 3)
            sc[32 + i] = slot;
          else
            sc[i] = slot;
        }
        else
        {
          placeholder = true;

          // Stacked texture sampled as 3D: the shadow map array (not rendered yet)
          const bool stacked = ((fetch[5] >> 9) & 3) == 1 && ((fetch[1] >> 10) & 1);

          if (dimension == 2 && stacked)
          {
            sc[16 + i] = kPlaceholder3DBlack;
            ++stats_.shadow_placeholders;
          }
        }

        sc[48 + i] = textures_->GetSampler(fetch, use);
      }
    }

    if (textured)
      ++stats_.textured_draws;

    if (placeholder)
      ++stats_.texture_placeholders;
  }
}
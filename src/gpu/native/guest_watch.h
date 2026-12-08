// What the renderer has seen the game rewrite (textures, vertex buffers) and which constants each shader reads, for the game thread's capture (capture*.cpp)

#pragma once

#include <cstdint>
#include <unordered_map>

namespace sst::native
{
  // Guest data the game rewrites while the renderer is a frame behind: the game thread copies it at capture. Textures flagged `changing` (for a minute) are copied every draw, all textures for UI-sized draws; vertex buffers by start address with the bytes read
  namespace guest_watch
  {
    struct TextureRange
    {
      uint32_t base_addr = 0, base_size = 0; // physical
      uint32_t mip_addr = 0, mip_size = 0;
      bool changing = false;
      bool external = false; // a render-target resolve destination: the renderer samples its own copy, never guest memory
    };

    struct Set
    {
      std::unordered_map<uint32_t, TextureRange> textures; // by base page (physical address >> 12)
      std::unordered_map<uint32_t, uint32_t> vertices;     // physical start -> bytes read
    };

    void KnownTexture(uint32_t base_page, const TextureRange &range);    // render thread: texture created
    void TextureChanged(uint32_t base_page, uint64_t frame);             // render thread: its data changed
    void ExternalTexture(uint32_t base_page, bool external);             // render thread: became / stopped being a resolve destination
    void VerticesChanged(uint32_t phys, uint32_t bytes, uint64_t frame); // render thread: vertex data changed between frames
    void Prune(uint64_t frame);
    uint64_t Version(); // changes whenever the set does
    void Copy(Set &out);

    // Float constant chunks a shader reads: bit i = c[16i ... 16i+15] (all 16 for memexport / relative addressing), keyed by ShaderKey; the game thread compares only those. Bits are only ORed in
    inline uint64_t ShaderKey(uint32_t object, uint32_t ucode) { return (uint64_t(object) << 32) | ucode; }
    void ConstantUse(uint64_t key, uint32_t chunk_mask); // render thread
    uint64_t ConstantUseVersion();
    void CopyConstantUse(std::unordered_map<uint64_t, uint32_t> &out);
  }
}
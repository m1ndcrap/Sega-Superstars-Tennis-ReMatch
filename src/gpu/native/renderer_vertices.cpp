// Vertex layouts, indices, streams and uploads

#include "gpu/native/memexport_blend.h"
#include "gpu/native/draw_context.h"
#include "game/court_data.h"
#include "gpu/native/parallel_pool.h"
#include "gpu/native/guest_watch.h"
#include "gpu/native/renderer_debug.h"
#include "gpu/native/vertex_simd.h"
#include "gpu/native/write_watch.h"

#include <bit>
#include <unordered_set>
#include <chrono>
#include <cstring>

namespace sst::native
{
  using namespace renderer_detail;

  // Cached layout for a shader and its live fetch words
  struct Renderer::LayoutCacheEntry
  {
    std::vector<uint32_t> words;
    Renderer::DrawContext::FetchStream streams[kMaxStreams] = {};
    uint32_t stream_count = 0;
    std::vector<Renderer::DrawContext::HostElement> host;
    std::vector<gfx::InputElement> layout;
    bool computed = false, remapped = false;
    int position = -1;
    uint64_t hash_input[Renderer::DrawContext::kLayoutHashWords] = {};
    uint32_t hash_words = 0;
  };

  // Decode live D3D-patched fetches into four 32-bit components, remapping swizzles.
  bool Renderer::BuildVertexLayout(DrawContext &d)
  {
    const uint8_t *base = d.base;
    const uint32_t dev = d.dev;
    const uint32_t vs_obj = d.vs_obj;
    const ShaderEntry *vs_entry = d.vs_entry;
    using FetchStream = DrawContext::FetchStream;
    using HostElement = DrawContext::HostElement;
    FetchStream *fetch_streams = d.fetch_streams;
    uint32_t &fetch_stream_count = d.fetch_stream_count;
    std::vector<HostElement> &host_elements = d.host_elements;
    std::vector<gfx::InputElement> &layout = d.layout;
    bool &computed_fetch = d.computed_fetch;
    int &position_element = d.position_element;
    std::string &capture_detail = d.capture_detail;
    uint64_t *layout_hash_input = d.layout_hash_input;
    uint32_t &layout_words = d.layout_words;
    constexpr size_t kLayoutHashWords = DrawContext::kLayoutHashWords;
    d.clk.Switch(kPhInputs);
    const uint32_t live_ucode = ToVirtual(be32(base, vs_obj + 0x20));

    if (!PlausibleAddress(live_ucode) || vs_entry->container.size() < 16)
    {
      ++stats_.skip_decl;
      return false;
    }

    const uint32_t virtual_size = (uint32_t(vs_entry->container[4]) << 24) | (uint32_t(vs_entry->container[5]) << 16) | (uint32_t(vs_entry->container[6]) << 8) | vs_entry->container[7];

    // Cache by shader and live fetch words; unpatched fetches depend on the declaration.
    const bool cacheable = sst::cvars::native_layout_cache.Get() && !capture_active_;
    thread_local std::vector<uint32_t> live_words;
    uint64_t layout_key = 0;

    if (cacheable)
    {
      live_words.clear();
      live_words.push_back(uint32_t(vs_entry->hash));
      live_words.push_back(uint32_t(vs_entry->hash >> 32));
      live_words.push_back(uint32_t(uintptr_t(vs_entry)));
      live_words.push_back(uint32_t(uint64_t(uintptr_t(vs_entry)) >> 32));

      for (const auto &in : vs_entry->vertex_inputs)
      {
        const uint32_t at = live_ucode + vs_entry->ucode_offset + 12u * in.address;
        live_words.push_back(be32(base, at));
        live_words.push_back(be32(base, at + 4));
        live_words.push_back(be32(base, at + 8));
      }

      layout_key = XXH3_64bits(live_words.data(), live_words.size() * sizeof(uint32_t));

      if (const auto it = layout_cache_.find(layout_key); it != layout_cache_.end() && it->second->words == live_words)
      {
        const LayoutCacheEntry &c = *it->second;
        std::copy(c.streams, c.streams + c.stream_count, fetch_streams);
        fetch_stream_count = c.stream_count;
        host_elements = c.host;
        layout = c.layout;
        computed_fetch = c.computed;
        position_element = c.position;
        std::copy(c.hash_input, c.hash_input + c.hash_words, layout_hash_input);
        layout_words = c.hash_words;
        stats_.fetch_remapped += c.remapped;
        ++stats_.layout_cache_hits;
        d.clk.Switch(kPhOther);
        return true;
      }
    }

    bool any_unpatched = false;

    auto stream_index = [&](uint32_t slot, uint32_t stride) -> int
    {
      for (uint32_t i = 0; i < fetch_stream_count; ++i)
      {
        if (fetch_streams[i].slot == slot && fetch_streams[i].stride == stride)
          return int(i);
      }

      if (fetch_stream_count == kMaxStreams)
        return -1;

      fetch_streams[fetch_stream_count] = {slot, stride};
      return int(fetch_stream_count++);
    };

    std::vector<sst::xenos::VertexInput> inputs = vs_entry->vertex_inputs;

    std::sort(inputs.begin(), inputs.end(), [](const auto &x, const auto &y)
              { return x.address < y.address; });

    // Compute non-r0.x fetch indices on the CPU (e.g. one record per particle quad).
    uint32_t full_fetch_addr = 0;
    layout.reserve(inputs.size());
    host_elements.reserve(inputs.size());
    int full_stream = -1; // Last full fetch; mini fetches share its constant

    // Match patched fetches by destination register, since D3D may reorder them.
    struct LiveFetch
    {
      uint32_t addr, l0, l1, l2; // Patched words
      uint32_t o0, o1;           // Original container words
    };

    std::vector<LiveFetch> live_fetches;
    live_fetches.reserve(inputs.size());

    auto container_dword = [&](size_t at) -> uint32_t
    {
      if (at + 4 > vs_entry->container.size())
        return 0;

      const uint8_t *p = vs_entry->container.data() + at;
      return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
    };

    for (const auto &in : inputs)
    {
      const uint32_t at = live_ucode + vs_entry->ucode_offset + 12u * in.address;
      const size_t orig = size_t(virtual_size) + vs_entry->ucode_offset + 12u * in.address;
      live_fetches.push_back({in.address, be32(base, at), be32(base, at + 4), be32(base, at + 8), container_dword(orig), container_dword(orig + 4)});
    }

    auto written_mask = [](uint32_t swizzle_word)
    {
      uint32_t m = 0;

      for (int i = 0; i < 4; ++i)
      {
        if (((swizzle_word >> (3 * i)) & 7) != 7)
          m |= 1u << i;
      }

      return m;
    };

    bool remapped = false;

    for (const auto &in : inputs)
    {
      D3D12_INPUT_ELEMENT_DESC element = {};
      element.SemanticName = UsageSemantic(in.usage);
      element.SemanticIndex = in.usage_index;
      element.InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;

      if (!element.SemanticName)
        continue;

      const LiveFetch *self = nullptr;

      for (const LiveFetch &lf : live_fetches)
      {
        if (lf.addr == in.address)
          self = &lf;
      }

      if (!self)
        continue;

      const uint32_t o1 = self->o1 ? self->o1 : self->l1; // Original swizzle

      // Match the original destination register
      const LiveFetch *match = self;

      if (self->o0 && (self->o0 & 0x1F) == 0)
      {
        const uint32_t dst = (self->o0 >> 12) & 0x3F, want = written_mask(o1);
        const bool self_ok = (self->l0 & 0x1F) == 0 && ((self->l0 >> 12) & 0x3F) == dst && (written_mask(self->l1) & want);

        if (!self_ok)
        {
          const LiveFetch *best = nullptr;
          int best_score = -1;

          for (const LiveFetch &lf : live_fetches)
          {
            if ((lf.l0 & 0x1F) != 0 || ((lf.l0 >> 12) & 0x3F) != dst)
              continue;

            const int score = __builtin_popcount(written_mask(lf.l1) & want);

            if (score > best_score)
              best = &lf, best_score = score;
          }

          if (best && best != self)
          {
            match = best;
            remapped = true;
          }
        }
      }

      const uint32_t l0 = match->l0, l1 = match->l1, l2 = match->l2;

      // Unpatched fetch (format and stride 0): use the declaration
      const bool unpatched = (l0 & 0x1F) == 0 && ((l1 >> 16) & 0x3F) == 0 && (l2 & 0xFF) == 0;
      any_unpatched |= unpatched;

      // Mini fetches use the preceding full fetch
      const LiveFetch *full = nullptr;

      if ((l0 & 0x1F) == 0 && !((l1 >> 30) & 1))
      {
        full = match;
      }
      else
      {
        for (const LiveFetch &lf : live_fetches)
        {
          if (lf.addr < match->addr && (lf.l0 & 0x1F) == 0 && !((lf.l1 >> 30) & 1) && (!full || lf.addr > full->addr))
            full = &lf;
        }
      }

      if (full && !unpatched)
      {
        const uint32_t slot = ((full->l0 >> 20) & 0x1F) * 3 + ((full->l0 >> 25) & 3);
        full_stream = stream_index(slot, (full->l2 & 0xFF) * 4);
        full_fetch_addr = full->addr;

        // Source register: bits 5-10; relative: 11; swizzle: 30-31
        if (((full->l0 >> 5) & 0x7F) != 0 || ((full->l0 >> 30) & 3) != 0)
          computed_fetch = true;
      }
      else
      {
        full_stream = -1;
      }

      HostElement h;
      h.stream = -1;
      h.fetch_addr = 0;
      h.usage = in.usage;

      // Use the bound declaration for unpatched fetches (e.g. CriMovieControl).
      bool from_decl = false;

      if (unpatched)
      {
        DeclInput di;

        if (FindDeclInput(base, dev, in.usage, in.usage_index, di))
        {
          FetchElement &f = h.fetch;
          f.format = di.format;
          f.offset = di.offset;
          f.out = !UsageIsUint(in.usage) ? FetchElement::Out::kFloat : in.usage == 2 ? FetchElement::Out::kUint
                                                                                     : FetchElement::Out::kFloatBits;

          // Missing components default to 0, except w = 1.
          for (int c = 0; c < 4; ++c)
          {
            f.sel[c] = uint8_t(c < int(di.components) ? c : c == 3 ? 5
                                                                   : 4);
          }

          h.stream = stream_index(95 - di.stream, di.stride);
          h.fetch_addr = in.address;
          from_decl = h.stream >= 0;

          if (from_decl && LogOnce(0xCD00000000000000ull ^ vs_entry->hash ^ in.address))
            REXLOG_INFO("[sst-native] VS {:016X} {}{}: unpatched vertex fetch, layout from the vertex declaration (format {}, offset {}, stride {}, stream {})", vs_entry->hash, element.SemanticName, element.SemanticIndex, di.format, di.offset, di.stride, di.stream);
        }
      }

      if (!from_decl && (l0 & 0x1F) == 0) // vertex fetch opcode
      {
        const int32_t offset = int32_t(l2 << 1) >> 9; // bits 8-30, signed, in dwords
        FetchElement &f = h.fetch;
        f.format = (l1 >> 16) & 0x3F;
        f.is_signed = (l1 >> 12) & 1;
        f.normalized = !((l1 >> 13) & 1);
        f.no_zero = (l1 >> 14) & 1;
        f.exp_adjust = int32_t(l1 << 2) >> 26;

        // Map original input component o_i to patched hardware component l_i.
        bool conflict = false;
        uint8_t set = 0;

        for (int i = 0; i < 4; ++i)
        {
          const uint32_t o = (o1 >> (3 * i)) & 7, l = (l1 >> (3 * i)) & 7;

          if (o >= 4)
            continue; // Unused input component

          // Treat patched selectors 6 (invalid) and 7 (keep) as zero.
          const uint8_t hw = uint8_t(l >= 6 ? 4 : l);

          if ((set >> o) & 1)
            conflict |= f.sel[o] != hw;

          f.sel[o] = hw;
          set |= uint8_t(1u << o);
        }

        if (conflict && LogOnce(0xE100000000000000ull | (uint64_t(o1) << 24) | (l1 & 0xFFF)))
          REXLOG_WARN("[sst-native] {}{}: conflicting swizzles (original {:03X} patched {:03X})", element.SemanticName, element.SemanticIndex, o1 & 0xFFF, l1 & 0xFFF);

        f.out = !UsageIsUint(in.usage) ? FetchElement::Out::kFloat : in.usage == 2 ? FetchElement::Out::kUint
                                                                                   : FetchElement::Out::kFloatBits;

        if (DeclFormatSize(f.format) && offset >= 0 && full_stream >= 0)
        {
          f.offset = uint32_t(offset) * 4;
          h.stream = full_stream;
          h.fetch_addr = full_fetch_addr;
        }

        if (capture_active_)
          capture_detail += std::format(" {}{}[live {:08X} {:08X} {:08X} orig {:08X} fmt {} sel {}{}{}{} off {}]", element.SemanticName, element.SemanticIndex, l0, l1, l2, o1, f.format, f.sel[0], f.sel[1], f.sel[2], f.sel[3], offset * 4);

        if (LogOnce(0xE200000000000000ull | (uint64_t(in.usage) << 40) | (uint64_t(l1 & 0x3FFFFFFF))))
          REXLOG_INFO("[sst-native] vertex input {}{}: format {} {} {} exp {} swizzle {:03X}->{:03X} (sel {}{}{}{}) offset {} stride {}", element.SemanticName, element.SemanticIndex, f.format, f.is_signed ? "signed" : "unsigned", f.normalized ? "norm" : "int", f.exp_adjust, o1 & 0xFFF, l1 & 0xFFF, f.sel[0], f.sel[1], f.sel[2], f.sel[3], offset * 4, (l2 & 0xFF) * 4);
      }

      if (h.stream < 0 && LogOnce(0xE000000000000000ull | (uint64_t(vs_entry->hash & 0xFFFFFFFF) << 16) | in.address))
        REXLOG_WARN("[sst-native] VS {:016X} input {}{} at {}: unusable fetch {:08X} {:08X} {:08X}", vs_entry->hash, element.SemanticName, element.SemanticIndex, in.address, l0, l1, l2);

      element.Format = UsageIsUint(in.usage) ? DXGI_FORMAT_R32G32B32A32_UINT : DXGI_FORMAT_R32G32B32A32_FLOAT;

      if (h.stream >= 0)
      {
        element.InputSlot = 0;
        element.AlignedByteOffset = UINT(16 * host_elements.size());

        if (in.usage == 0 && position_element < 0)
          position_element = int(host_elements.size());

        host_elements.push_back(h);
      }
      else
      {
        element.InputSlot = kZeroInputSlot;
        element.AlignedByteOffset = 0;
      }

      // Vulkan input location follows the original shader input order.
      uint32_t location = 0;

      for (size_t i = 0; i < vs_entry->vertex_inputs.size(); ++i)
      {
        const auto &v = vs_entry->vertex_inputs[i];

        if (v.address == in.address && v.usage == in.usage && v.usage_index == in.usage_index)
        {
          location = uint32_t(i);
          break;
        }
      }

      layout.push_back({element, location});

      if (layout_words + 1 < kLayoutHashWords)
        layout_hash_input[layout_words++] = (uint64_t(in.usage) << 56) | (uint64_t(in.usage_index) << 48) | (uint64_t(element.Format) << 40) | (uint64_t(element.InputSlot) << 32) | element.AlignedByteOffset;
    }

    if (remapped)
    {
      ++stats_.fetch_remapped;

      if (LogOnce(0xCC00000000000000ull ^ vs_entry->hash))
        REXLOG_INFO("[sst-native] VS {:016X}: the bound declaration moved inputs to other fetch slots; inputs matched to the live fetches by destination register", vs_entry->hash);
    }

    if (cacheable && !any_unpatched)
    {
      if (layout_cache_.size() >= 16384)
        layout_cache_.clear();

      std::shared_ptr<LayoutCacheEntry> &slot = layout_cache_[layout_key];
      slot = std::make_shared<LayoutCacheEntry>();
      LayoutCacheEntry &c = *slot;
      c.words = live_words;
      std::copy(fetch_streams, fetch_streams + fetch_stream_count, c.streams);
      c.stream_count = fetch_stream_count;
      c.host = host_elements;
      c.layout = layout;
      c.computed = computed_fetch;
      c.position = position_element;
      std::copy(layout_hash_input, layout_hash_input + layout_words, c.hash_input);
      c.hash_words = layout_words;
      c.remapped = remapped;
      ++stats_.layout_cache_misses;
    }

    d.clk.Switch(kPhOther);
    return true;
  }

  // Decode indices and vertex range using Common bits 29-30: 0 none, 1 8in16, 2 8in32, 3 16in32.
  bool Renderer::ReadIndices(DrawContext &d)
  {
    const uint8_t *base = d.base;
    const DrawCall &call = d.call;
    const uint32_t dev = d.dev;
    const bool convert = d.convert;
    PipelineKey &key = d.key;
    std::vector<uint32_t> &indices = d.indices;
    const uint8_t *&ib_src = d.ib_src;
    size_t &ib_src_bytes = d.ib_src_bytes;
    bool &index32 = d.index32;
    uint32_t &vmin = d.vmin, &vmax = d.vmax;
    GeoEntry *&ientry = d.ientry;
    uint64_t &ihash = d.ihash;
    bool &index_hit = d.index_hit;
    d.clk.Switch(kPhIndices);

    // Geometry cache needs an open command list for copies.
    if (!recording_)
      BeginFrame();

    if (call.indexed)
    {
      const uint32_t ib = be32(base, dev + kDevIndices);

      if (!ib || call.count > kMaxDrawIndices || !GuestReadable(ib, 0x1C))
      {
        ++stats_.skip_data;
        return false;
      }

      const uint32_t common = be32(base, ib);
      index32 = (common >> 31) & 1;
      const uint32_t index_endian = (common >> 29) & 3;
      const uint32_t ib_addr = ToVirtual(be32(base, ib + 0x18) & ~3u);

      if (!PlausibleAddress(ib_addr))
      {
        ++stats_.skip_data;
        return false;
      }

      if (LogOnce(0xC100000000000000ull | (index32 ? 4 : 0) | index_endian))
        REXLOG_INFO("[sst-native] index buffer: {}-bit, swap mode {} (Common {:08X})", index32 ? 32 : 16, index_endian, common);

      // Swap aligned dwords, then read little-endian indices.
      const uint32_t isz = index32 ? 4 : 2;
      const uint32_t first_byte = call.start * isz;
      const uint32_t aligned_begin = first_byte & ~3u;
      const uint32_t aligned_end = (first_byte + call.count * isz + 3) & ~3u;

      // Skip index data freed while the draw was queued.
      if (!GuestReadable(ib_addr + aligned_begin, aligned_end - aligned_begin))
      {
        ++stats_.skip_data;

        if (LogOnce(0xC200000000000000ull))
          REXLOG_WARN("[sst-native] index data at {:08X} is no longer mapped (freed while the draw was queued): draws like this are skipped", ib_addr + aligned_begin);

        return false;
      }

      ib_src = GuestPtr(base, ib_addr + aligned_begin);
      ib_src_bytes = aligned_end - aligned_begin;
      d.index_endian = index_endian;
      d.ib_first = first_byte - aligned_begin;
      const uint32_t restart = index32 ? 0xFFFFFFFFu : 0xFFFFu;
      const bool strip = call.prim == 6 || call.prim == 3;

      // Cache converted indices and vertex ranges while guest data is unchanged.
      if (!convert && GeoCacheUsable())
      {
        const uint64_t words[5] = {ib_addr, call.start, call.count, (uint64_t(index32) << 8) | (uint64_t(index_endian) << 4) | uint64_t(strip), 0x1D1D1D1Dull};
        ientry = &GeoFind(XXH3_64bits(words, sizeof(words)));

        if (ientry->dynamic)
        {
          ientry = nullptr;
        }
        else if (GeoTrusted(*ientry))
        {
          ihash = ientry->hash;
          index_hit = true;
          vmin = ientry->vmin;
          vmax = ientry->vmax;
          ++stats_.geo_trusted;
        }
        else
        {
          // Physical write watch: stamp, arm, then hash to detect intervening writes.
          const uint32_t ib_phys = ib_addr & 0x1FFFFFFFu;
          const bool watch = ib_addr >= 0xA0000000u && ib_addr < 0xE0000000u && !ientry->no_watch && GeoWatchUsable();
          const uint32_t stamp = watch ? write_watch::Stamp(ib_phys + aligned_begin, aligned_end - aligned_begin) : 0;

          if (watch && GeoWatchTrusted(*ientry, stamp))
          {
            ihash = ientry->hash;
            index_hit = true;
            vmin = ientry->vmin;
            vmax = ientry->vmax;
            ientry->checked_frame = submitted_;
            ++stats_.geo_trusted;
            ++stats_.geo_watch_trusted;
          }
          else
          {
            if (watch)
            {
              write_watch::Arm(ib_phys + aligned_begin, aligned_end - aligned_begin);
              ++stats_.geo_watch_arms;
            }

            ihash = XXH3_64bits(ib_src, ib_src_bytes);

            if (ientry->hash == ihash && ientry->generation == geo_generation_ && ientry->size)
            {
              index_hit = true;
              vmin = ientry->vmin;
              vmax = ientry->vmax;
              GeoChecked(*ientry, true);
              GeoWatchVerified(*ientry, stamp, watch);
            }
            else
            {
              const bool changed = ientry->hash && ientry->hash != ihash;

              if (changed)
                GeoWatchChanged(*ientry, stamp, watch);
              else
                ientry->armed = false;

              if (changed && ++ientry->changes >= 2)
              {
                ientry->dynamic = true;
                ientry = nullptr;
              }
              else
              {
                GeoChecked(*ientry, false);
              }
            }
          }
        }
      }

      if (!index_hit)
      {
        // Reuse thread-local storage to avoid per-draw zeroing.
        thread_local std::vector<uint8_t> raw;
        if (raw.size() < aligned_end - aligned_begin)
          raw.resize(aligned_end - aligned_begin);
        SwapVertexData(index_endian, GuestPtr(base, ib_addr + aligned_begin), raw.data(), aligned_end - aligned_begin);
        const uint8_t *src = raw.data() + (first_byte - aligned_begin);
        indices.resize(call.count);

        for (uint32_t i = 0; i < call.count; ++i)
        {
          if (index32)
          {
            std::memcpy(&indices[i], src + 4 * i, 4);
          }
          else
          {
            uint16_t v;
            std::memcpy(&v, src + 2 * i, 2);
            indices[i] = v;
          }
        }

        vmin = UINT32_MAX;
        vmax = 0;

        for (uint32_t v : indices)
        {
          if (strip && v == restart)
            continue;

          vmin = std::min(vmin, v);
          vmax = std::max(vmax, v);
        }
      }

      if (vmin > vmax || vmax - vmin >= kMaxDrawVertices)
      {
        ++stats_.skip_data;
        return false;
      }

      if (strip)
        key.strip_cut = index32 ? 2 : 1;
    }
    else
    {
      vmin = 0; // relative to call.start
      vmax = call.count - 1;

      if (call.count > kMaxDrawVertices)
      {
        ++stats_.skip_data;
        return false;
      }
    }

    return true;
  }

  // Resolve fetch constants to guest memory or draw-time copies.
  bool Renderer::ResolveVertexStreams(DrawContext &d)
  {
    const uint8_t *base = d.base;
    const DrawCall &call = d.call;
    const uint32_t dev = d.dev;
    using FetchStream = DrawContext::FetchStream;
    const FetchStream *fetch_streams = d.fetch_streams;
    const uint32_t fetch_stream_count = d.fetch_stream_count;
    bool &computed_fetch = d.computed_fetch;
    const auto &host_elements = d.host_elements;
    DrawContext::ResolvedStream *resolved = d.resolved;
    bool &reads_morph = d.reads_morph;
    d.clk.Switch(kPhVertices);

    // Immediate particles use one record per four vertices; always compute fetch indices on the CPU.
    if (call.immediate && !host_elements.empty())
      computed_fetch = true;

    d.first_vertex = call.indexed ? call.base_vertex + d.vmin : call.start;
    d.vertex_count = d.vmax - d.vmin + 1;
    const uint32_t first_vertex = d.first_vertex, vertex_count = d.vertex_count;

    for (uint32_t i = 0; i < fetch_stream_count; ++i)
    {
      const FetchStream &fs = fetch_streams[i];
      uint32_t size;

      if (call.up_data && fs.slot == 95)
      {
        // DrawVerticesUP: stream 0 uses the caller buffer
        if (!PlausibleAddress(call.up_data) || !GuestReadable(call.up_data, call.up_stride * (call.start + call.count)))
        {
          ++stats_.skip_data;
          return false;
        }

        resolved[i] = {GuestPtr(base, call.up_data), 2, 0};
        size = call.up_stride * (call.start + call.count);
      }
      else
      {
        const uint32_t dw0 = be32(base, dev + kDevFetchConstants + 8 * fs.slot);
        const uint32_t dw1 = be32(base, dev + kDevFetchConstants + 8 * fs.slot + 4);
        const uint32_t phys = dw0 & 0x1FFFFFFCu;
        size = dw1 & 0x03FFFFFCu;

        if ((dw0 & 3) != 3 || !phys)
        {
          ++stats_.skip_data;

          if (LogOnce(0xF000000000000000ull | fs.slot))
            REXLOG_WARN("[sst-native] fetch constant {} is not a vertex buffer: {:08X} {:08X}", fs.slot, dw0, dw1);

          return false;
        }

        if (!GuestPhysicalReadable(phys, size))
        {
          ++stats_.skip_data;

          if (LogOnce(0xC300000000000000ull))
            REXLOG_WARN("[sst-native] vertex data at {:08X} is no longer mapped (freed while the draw was queued): draws like this are skipped", phys);

          return false;
        }

        WaitMemexports(phys, phys + size); // Wait for background morph output

        for (const auto &[mb, me] : memexport_ranges_)
        {
          if (phys < me && phys + size > mb)
          {
            ++stats_.skip_memexport;
            return false;
          }
        }

        // Check whether draws read current morph output within its written range.
        {
          const uint64_t read_begin = uint64_t(phys) + uint64_t(first_vertex) * fs.stride;
          const uint64_t read_end = uint64_t(phys) + (uint64_t(first_vertex) + vertex_count) * fs.stride;
          bool overlaps_now = false, inside = false;

          for (const auto &[mb, me] : memexport_written_)
          {
            if (read_begin < me && read_end > mb)
            {
              overlaps_now = true;
              inside |= read_begin >= mb && read_end <= me;
            }
          }

          if (overlaps_now)
          {
            reads_morph = true;
            ++stats_.morph_consumers;

            if (!inside)
            {
              ++stats_.morph_consumer_overrun;
              NoteMorphPartialRead(read_begin, read_end);

              if (LogOnce(0xC700000000000000ull ^ (uint64_t(phys) << 16) ^ read_end))
                REXLOG_WARN("[sst-native] draw reads past morph output: fetch {:08X} stride {} vertices {}+{} (bytes {:08X}-{:08X})", phys, fs.stride, first_vertex, vertex_count, uint32_t(read_begin), uint32_t(read_end));
            }
          }
          else
          {
            for (const auto &[mb, me] : memexport_written_prev_)
            {
              if (read_begin < me && read_end > mb)
              {
                // Reuse last frame's CPU output or decode GPU-only output directly.
                if (sst::cvars::gpu_morph_prev.Get())
                {
                  const GpuMorphOutput *o = PrevGpuOutput(read_begin, read_end);

                  if (o && !o->gpu_only)
                  {
                    ++stats_.morph_prev_cpu;
                    break;
                  }

                  if (o && o->gpu && read_begin >= o->begin && read_end <= uint64_t(o->begin) + o->size && !computed_fetch)
                  {
                    reads_morph = true;
                    d.morph_prev_gpu = true;
                    d.morph_prev_begin = read_begin;
                    d.morph_prev_end = read_end;
                    ++stats_.morph_prev_gpu;
                    break;
                  }
                }

                ++stats_.morph_consumer_stale;
                NoteMorphPartialRead(read_begin, read_end, true);

                if (LogOnce(0xC800000000000000ull ^ (uint64_t(phys) << 16)))
                  REXLOG_WARN("[sst-native] draw reads morph output written last frame, not this one (yet): fetch {:08X} stride {} vertices {}+{}", phys, fs.stride, first_vertex, vertex_count);

                break;
              }
            }
          }
        }

        resolved[i] = {physical_membase_ + phys, dw1 & 3, 0, phys};

        if (LogOnce(0xC200000000000000ull | (dw1 & 3)))
          REXLOG_INFO("[sst-native] vertex buffer swap mode {} (fetch {:08X} {:08X})", dw1 & 3, dw0, dw1);
      }

      resolved[i].size = size;
      const uint64_t end = (uint64_t(first_vertex) + vertex_count) * fs.stride;

      if (!fs.stride || (end > size && !computed_fetch))
      {
        ++stats_.skip_data;

        if (LogOnce(0xB000000000000000ull | fs.slot))
          REXLOG_WARN("[sst-native] draw reads past vertex buffer (fetch {} size {}, vertices {}+{} stride {})", fs.slot, size, first_vertex, vertex_count, fs.stride);

        return false;
      }

      // Use draw-time vertex copies if they cover the read range and are not morph output.
      if (resolved[i].phys && !computed_fetch && !reads_morph)
      {
        for (uint32_t c = 0; c < draw_vertex_copy_count_; ++c)
        {
          const GuestCopy &g = draw_vertex_copies_[c];

          if (g.begin == resolved[i].phys && uint64_t(g.end) - g.begin >= end)
          {
            resolved[i].src = g.data;
            resolved[i].size = std::min(size, g.end - g.begin);
            ++stats_.vertex_copies_used;
            break;
          }
        }
      }
    }

    return true;
  }

  // Decode and bind one host stream (16 bytes per input).
  bool Renderer::UploadVertices(DrawContext &d)
  {
    const uint8_t *base = d.base;
    const DrawCall &call = d.call;
    using FetchStream = DrawContext::FetchStream;
    using HostElement = DrawContext::HostElement;
    using ResolvedStream = DrawContext::ResolvedStream;
    const FetchStream *fetch_streams = d.fetch_streams;
    const uint32_t fetch_stream_count = d.fetch_stream_count;
    const std::vector<HostElement> &host_elements = d.host_elements;
    const ResolvedStream *resolved = d.resolved;
    const uint32_t first_vertex = d.first_vertex, vertex_count = d.vertex_count;
    const bool computed_fetch = d.computed_fetch, reads_morph = d.reads_morph, rect_list = d.rect_list;
    const int position_element = d.position_element;
    const uint32_t vs_obj = d.vs_obj;
    const ShaderEntry *vs_entry = d.vs_entry;
    std::vector<uint32_t> &rect_indices = d.rect_indices;

    auto mark_vertices_changed = [&]
    {
      for (uint32_t i = 0; i < fetch_stream_count; ++i)
      {
        if (resolved[i].phys)
          guest_watch::VerticesChanged(resolved[i].phys, uint32_t(std::min<uint64_t>((uint64_t(first_vertex) + vertex_count) * fetch_streams[i].stride, 1u << 20)), submitted_ + 1);
      }
    };

    if (!host_elements.empty())
    {
      const uint32_t host_stride = uint32_t(16 * host_elements.size());

      // Cache decoded vertices by data hash; decode dynamic data each draw.
      GeoEntry *ventry = nullptr;
      uint64_t vhash = 0;
      bool vhit = false;

      if (GeoCacheUsable() && !computed_fetch && !call.up_data && !reads_morph && !rect_list)
      {
        uint64_t words[4 * kMaxStreams + 8 * 16 + 4];
        uint32_t n = 0;
        words[n++] = first_vertex;
        words[n++] = vertex_count;
        words[n++] = host_stride;

        for (const HostElement &h : host_elements)
        {
          if (n + 3 > std::size(words))
            break;

          const FetchElement &f = h.fetch;
          words[n++] = (uint64_t(f.format) << 32) | (uint64_t(f.is_signed) << 24) | (uint64_t(f.normalized) << 16) | (uint64_t(f.no_zero) << 8) | uint64_t(uint8_t(f.out));
          words[n++] = (uint64_t(uint32_t(f.exp_adjust)) << 32) | f.offset;
          words[n++] = (uint64_t(f.sel[0]) << 56) | (uint64_t(f.sel[1]) << 48) | (uint64_t(f.sel[2]) << 40) | (uint64_t(f.sel[3]) << 32) | uint32_t(h.stream);
        }

        for (uint32_t i = 0; i < fetch_stream_count; ++i)
        {
          const uint64_t phys = resolved[i].phys;

          if (n + 2 <= std::size(words))
          {
            words[n++] = (phys << 8) | resolved[i].endian;
            words[n++] = fetch_streams[i].stride;
          }
        }

        const uint64_t key = XXH3_64bits(words, n * sizeof(uint64_t));
        ventry = &GeoFind(key);

        if (ventry->dynamic)
        {
          ventry = nullptr;
          ++stats_.geo_dynamic;
          mark_vertices_changed();
        }
        else if (GeoTrusted(*ventry))
        {
          vhash = ventry->hash;
          vhit = true;
          ++stats_.geo_trusted;
        }
        else
        {
          // Stamp, arm, then hash referenced physical ranges to detect intervening writes.
          bool watch = !ventry->no_watch && GeoWatchUsable();
          uint32_t stamp = 0;

          for (uint32_t i = 0; watch && i < fetch_stream_count; ++i)
          {
            if (!resolved[i].phys || resolved[i].src != physical_membase_ + resolved[i].phys) // Exclude potentially stale draw-time copies
              watch = false;
            else
              stamp += write_watch::Stamp(uint32_t(resolved[i].phys + uint64_t(first_vertex) * fetch_streams[i].stride), vertex_count * fetch_streams[i].stride) * (2 * i + 1);
          }

          if (watch && GeoWatchTrusted(*ventry, stamp))
          {
            vhash = ventry->hash;
            vhit = true;
            ventry->checked_frame = submitted_;
            ++stats_.geo_trusted;
            ++stats_.geo_watch_trusted;
          }
          else
          {
            if (watch)
            {
              for (uint32_t i = 0; i < fetch_stream_count; ++i)
                write_watch::Arm(uint32_t(resolved[i].phys + uint64_t(first_vertex) * fetch_streams[i].stride), vertex_count * fetch_streams[i].stride);

              ++stats_.geo_watch_arms;
            }

            // Reuse the hash state to avoid allocations.
            static thread_local XXH3_state_t *st = XXH3_createState();
            const auto hash_start = std::chrono::steady_clock::now();
            XXH3_64bits_reset(st);

            for (uint32_t i = 0; i < fetch_stream_count; ++i)
            {
              XXH3_64bits_update(st, resolved[i].src + size_t(first_vertex) * fetch_streams[i].stride, size_t(vertex_count) * fetch_streams[i].stride);
              stats_.vtx_hash_bytes += size_t(vertex_count) * fetch_streams[i].stride;
            }

            vhash = XXH3_64bits_digest(st);
            stats_.vtx_hash_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - hash_start).count();

            if (ventry->hash == vhash && ventry->generation == geo_generation_ && ventry->size)
            {
              vhit = true;
              GeoChecked(*ventry, true);
              GeoWatchVerified(*ventry, stamp, watch);
            }
            else
            {
              const bool changed = ventry->hash && ventry->hash != vhash;

              if (changed)
              {
                GeoWatchChanged(*ventry, stamp, watch);
                mark_vertices_changed();
              }
              else
              {
                ventry->armed = false;
              }

              if (changed && ++ventry->changes >= 2)
              {
                ventry->dynamic = true; // Stop caching dynamic data
                ventry = nullptr;
              }
              else
              {
                GeoChecked(*ventry, false);
              }
            }
          }
        }
      }

      // A morphing mesh drawn with a lighter index buffer: decode only the vertices that one names
      const std::vector<uint32_t> *used = nullptr;

      if (reads_morph && call.indexed && !computed_fetch && !rect_list && !call.up_data && !capture_active_ && !DebugReadsVertices() && sst::cvars::native_decode_used_only.Get())
      {
        LodEntry *const lod = FindLod(d);
        d.lod = lod;
        d.lod_looked = true;

        if (lod)
        {
          if (lod->used.empty())
          {
            lod->used = lod->indices;

            for (uint32_t &i : lod->used)
              i -= d.vmin;

            std::sort(lod->used.begin(), lod->used.end());
            lod->used.erase(std::unique(lod->used.begin(), lod->used.end()), lod->used.end());
          }

          if (lod->used.back() < vertex_count && lod->used.size() * 10 < size_t(vertex_count) * 9)
            used = &lod->used;
        }

        stats_.vtx_morph_whole += !used;
      }

      // Reuse decoded morph vertices within a frame until an overlapping memexport write.
      uint64_t morph_key = 0;
      uint32_t morph_begin = UINT32_MAX, morph_end = 0;

      if (reads_morph && !computed_fetch && !rect_list && !call.up_data && !capture_active_ && sst::cvars::native_morph_reuse.Get())
      {
        if (morph_frame_id_ != submitted_)
        {
          morph_frame_id_ = submitted_;
          morph_decoded_.clear();
          memexport_writes_.clear();
        }

        uint64_t words[4 * kMaxStreams + 8 * 16 + 4];
        uint32_t n = 0;
        bool ok = true;
        words[n++] = first_vertex;
        words[n++] = vertex_count;
        words[n++] = host_stride;

        for (const HostElement &h : host_elements)
        {
          if (n + 3 > std::size(words))
          {
            ok = false;
            break;
          }

          const FetchElement &f = h.fetch;
          words[n++] = (uint64_t(f.format) << 32) | (uint64_t(f.is_signed) << 24) | (uint64_t(f.normalized) << 16) | (uint64_t(f.no_zero) << 8) | uint64_t(uint8_t(f.out));
          words[n++] = (uint64_t(uint32_t(f.exp_adjust)) << 32) | f.offset;
          words[n++] = (uint64_t(f.sel[0]) << 56) | (uint64_t(f.sel[1]) << 48) | (uint64_t(f.sel[2]) << 40) | (uint64_t(f.sel[3]) << 32) | uint32_t(h.stream);
        }

        for (uint32_t i = 0; ok && i < fetch_stream_count; ++i)
        {
          const uint64_t phys = resolved[i].phys;

          if (!phys || resolved[i].src != physical_membase_ + phys || n + 2 > std::size(words))
          {
            ok = false;
            break;
          }

          words[n++] = (phys << 8) | resolved[i].endian;
          words[n++] = fetch_streams[i].stride;
          const uint64_t b = phys + uint64_t(first_vertex) * fetch_streams[i].stride;
          const uint64_t e = b + uint64_t(vertex_count) * fetch_streams[i].stride;
          morph_begin = uint32_t(std::min<uint64_t>(morph_begin, b));
          morph_end = uint32_t(std::min<uint64_t>(std::max<uint64_t>(morph_end, e), UINT32_MAX));
        }

        if (ok && morph_begin < morph_end)
        {
          morph_key = XXH3_64bits(words, n * sizeof(uint64_t)) | 1;
          auto it = morph_decoded_.find(morph_key);

          if (used && it == morph_decoded_.end())
          {
            const uint64_t part[2] = {morph_key, static_cast<LodEntry *>(d.lod)->key};
            morph_key = XXH3_64bits(part, sizeof(part)) | 1;
            it = morph_decoded_.find(morph_key);
          }

          if (it != morph_decoded_.end())
          {
            bool written = false;

            for (const MemexportWrite &w : memexport_writes_)
              if (w.seq > it->second.seq && w.begin < it->second.end && it->second.begin < w.end)
              {
                written = true;
                break;
              }

            if (!written)
            {
              ++stats_.vtx_morph_reused;
              stats_.vtx_morph_reused_vertices += vertex_count;
              capture_host_ = nullptr;
              list_->SetVertexBuffer(0, it->second.gpu, it->second.size, host_stride);
              list_->SetVertexBuffer(kZeroInputSlot, zero_buffer_->gpu, 256, 0);
              return true;
            }

            morph_decoded_.erase(it);
          }
        }
        else
        {
          morph_key = 0;
        }
      }

      if (vhit)
      {
        ++stats_.geo_vertex_hits;
        capture_host_ = nullptr;
        list_->SetVertexBuffer(0, GeoAddress(*ventry), vertex_count * host_stride, host_stride);
      }
      else
      {
        // Decode morph output on the GPU; sample CPU decodes for comparison.
        bool gpu_check = false;
        const gfx::GpuAddress gpu_vb = reads_morph && !computed_fetch && !rect_list && !call.up_data ? GpuDecodeVertices(d, host_stride, &gpu_check) : 0;

        // If previous GPU output cannot be decoded, run that memexport on the CPU next frame.
        if (d.morph_prev_gpu && !gpu_vb)
        {
          ++stats_.morph_prev_gpu_failed;
          NoteMorphPartialRead(d.morph_prev_begin, d.morph_prev_end, true);
        }

        if (gpu_vb && !gpu_check)
        {
          capture_host_ = nullptr;
          list_->SetVertexBuffer(0, gpu_vb, vertex_count * host_stride, host_stride);

          if (morph_key && !used && morph_decoded_.size() < 4096)
            morph_decoded_[morph_key] = {gpu_vb, vertex_count * host_stride, memexport_write_seq_, morph_begin, morph_end};

          list_->SetVertexBuffer(kZeroInputSlot, zero_buffer_->gpu, 256, 0);
          return true;
        }

        const Upload up = Allocate(size_t(vertex_count) * host_stride, 16);

        if (!up.cpu)
        {
          ++stats_.skip_data;
          return false;
        }

        uint32_t *out = reinterpret_cast<uint32_t *>(up.cpu);
        const auto decode_start = std::chrono::steady_clock::now();

        // Count decoded vertices by reason
        if (computed_fetch)
          stats_.vtx_decoded_computed += vertex_count;
        else if (reads_morph)
          stats_.vtx_decoded_morph += used ? used->size() : vertex_count;
        else if (ventry)
          stats_.vtx_decoded_miss += vertex_count;
        else if (GeoCacheUsable() && !call.up_data && !rect_list)
          stats_.vtx_decoded_dynamic += vertex_count;
        else
          stats_.vtx_decoded_uncacheable += vertex_count;

        if (computed_fetch && ComputeFetchRecords(base, call, vs_obj, vs_entry, first_vertex, vertex_count))
        {
          ++stats_.computed_fetch_draws;

          struct ComputedElem
          {
            const std::vector<int32_t> *records;
            uint32_t end; // Bytes needed from the start of a record
#if defined(SST_VERTEX_SIMD)
            vertex_simd::Element simd;
            bool use_simd;
#endif
          };

          thread_local std::vector<ComputedElem> elems;
          elems.resize(host_elements.size());

          for (size_t k = 0; k < host_elements.size(); ++k)
          {
            const HostElement &h = host_elements[k];
            const auto it = fetch_records_.find(h.fetch_addr);
            elems[k].records = it != fetch_records_.end() ? &it->second : nullptr;
            elems[k].end = h.fetch.offset + DeclFormatSize(h.fetch.format);
#if defined(SST_VERTEX_SIMD)
            elems[k].use_simd = sst::cvars::native_vertex_fast_path.Get() && vertex_simd::Make(h.fetch, resolved[h.stream].endian, elems[k].simd);
#endif
          }

          for (uint32_t v = 0; v < vertex_count; ++v)
          {
            for (size_t k = 0; k < host_elements.size(); ++k)
            {
              const HostElement &h = host_elements[k];
              const ComputedElem &e = elems[k];
              const FetchStream &fs = fetch_streams[h.stream];
              const ResolvedStream &rs = resolved[h.stream];
              const int32_t record = e.records && v < e.records->size() ? (*e.records)[v] : -1;
              const uint64_t at = uint64_t(record) * fs.stride;

              if (record >= 0 && at + e.end <= rs.size)
              {
#if defined(SST_VERTEX_SIMD)
                if (e.use_simd)
                  vertex_simd::Decode(e.simd, rs.src + at, out);
                else
#endif
                  DecodeElement(h.fetch, rs.endian, rs.src + at, out);
              }
              else
              {
                out[0] = out[1] = out[2] = out[3] = 0;
              }

              out += 4;
            }
          }

          if (LogOnce(0xCB00000000000000ull ^ vs_entry->hash))
            REXLOG_INFO("[sst-native] VS {:016X} fetches with a computed index (e.g. one record per particle quad); element indices taken from running it on the CPU", vs_entry->hash);
        }
        else
        {
          if (computed_fetch && LogOnce(0xCC00000000000000ull ^ vs_entry->hash))
            REXLOG_WARN("[sst-native] VS {:016X}: running it on the CPU for its fetch indices failed; vertices fetched in order instead", vs_entry->hash);

          // Fast path: mask/OR 32-bit float words (no exponent adjustment, endian 0 or 2); otherwise use DecodeElement.
          struct PlanElem
          {
            const uint8_t *base; // First vertex element
            size_t stride;
            uint32_t off[4], keep[4], konst[4]; // word i = (load(base + off[i]) & keep[i]) | konst[i]
            uint32_t swap;                      // Byte-swap loads (8-in-32)
            const FetchElement *decode;         // Non-null: use DecodeElement with endian
            uint32_t endian;
#if defined(SST_VERTEX_SIMD)
            vertex_simd::Element simd;
            bool use_simd;
#endif
          };

          PlanElem plan[16];
          size_t plan_n = 0;
          bool fast = sst::cvars::native_vertex_fast_path.Get() && host_elements.size() <= 16;
          uint32_t fast_elements = 0;

          for (const HostElement &h : host_elements)
          {
            if (!fast)
              break;

            const FetchElement &f = h.fetch;
            const ResolvedStream &rs = resolved[h.stream];
            const size_t stride = fetch_streams[h.stream].stride;
            const uint8_t *vertex0 = rs.src + size_t(first_vertex) * stride;
            // Xenos float formats: 36 scalar, 37 float2, 57 float3, 38 float4
            const int n = f.format == 36 ? 1 : f.format == 37 ? 2
                                           : f.format == 57   ? 3
                                           : f.format == 38   ? 4
                                                              : 0;
            PlanElem &e = plan[plan_n++];
            e = {};
            e.stride = stride;

#if defined(SST_VERTEX_SIMD)
            if (vertex_simd::Make(f, rs.endian, e.simd))
            {
              ++fast_elements;
              e.base = vertex0;
              e.use_simd = true;
              continue;
            }
#endif

            if (!n || f.exp_adjust || f.out == FetchElement::Out::kUint || (rs.endian != 0 && rs.endian != 2))
            {
              e.base = vertex0;
              e.decode = &f;
              e.endian = rs.endian;
              continue;
            }

            ++fast_elements;
            e.base = vertex0 + f.offset;
            e.swap = rs.endian == 2;

            for (int i = 0; i < 4; ++i)
            {
              const uint8_t sel = f.sel[i] < 6 ? f.sel[i] : 4;

              if (sel < n)
              {
                e.off[i] = 4u * sel;
                e.keep[i] = ~0u;
              }
              else
              {
                e.konst[i] = sel == 5 ? 0x3F800000u : 0u; // Mask out the first loaded word
              }
            }
          }

          // Log morph draws without fast-path elements once per vertex shader.
          if (!fast_elements && reads_morph && vs_entry && LogOnce(0xCD00000000000000ull ^ vs_entry->hash))
          {
            std::string elems;

            for (const HostElement &h : host_elements)
              elems += std::format(" fmt {} endian {} exp {} out {};", h.fetch.format, resolved[h.stream].endian, h.fetch.exp_adjust, int(h.fetch.out));

            REXLOG_INFO("[sst-native] vertex fast path: morph-output draw (VS {:016X}) has no float elements it can take:{}", vs_entry->hash, elems);
          }

          fast = fast && fast_elements;

          if (fast)
          {
            const auto decode = [&plan, plan_n](uint32_t v0, uint32_t v1, uint32_t *o)
            {
              for (uint32_t v = v0; v < v1; ++v)
              {
                for (size_t k = 0; k < plan_n; ++k)
                {
                  const PlanElem &e = plan[k];
                  const uint8_t *p = e.base + size_t(v) * e.stride;

#if defined(SST_VERTEX_SIMD)
                  if (e.use_simd)
                  {
                    vertex_simd::Decode(e.simd, p, o);
                    o += 4;
                    continue;
                  }
#endif

                  if (e.decode)
                  {
                    DecodeElement(*e.decode, e.endian, p, o);
                  }
                  else
                  {
                    for (int i = 0; i < 4; ++i)
                    {
                      uint32_t x;
                      std::memcpy(&x, p + e.off[i], 4);
                      x = e.swap ? __builtin_bswap32(x) : x;
                      o[i] = (x & e.keep[i]) | e.konst[i];
                    }
                  }

                  o += 4;
                }
              }
            };

            // Split large decodes across workers and caller; wait before returning.
            const uint32_t words = uint32_t(plan_n) * 4;
            const uint32_t decode_count = used ? uint32_t(used->size()) : vertex_count;

            // Vertices, or entries of the list, [v0, v1)
            const auto decode_part = [&](uint32_t v0, uint32_t v1)
            {
              if (!used)
              {
                decode(v0, v1, out + size_t(v0) * words);
                return;
              }

              const uint32_t *const list = used->data();

              for (uint32_t i = v0; i < v1;)
              {
                uint32_t end = i + 1;

                while (end < v1 && list[end] == list[end - 1] + 1)
                  ++end;

                decode(list[i], list[end - 1] + 1, out + size_t(list[i]) * words);
                i = end;
              }
            };

            if (decode_count >= kParallelDecodeMin && sst::cvars::native_parallel_decode.Get() && !capture_active_)
            {
              if (!decode_pool_)
                decode_pool_ = std::make_unique<ParallelPool>(2);

#if defined(__ANDROID__)
              // Small pieces, each thread taking the next: with one third each, the big core waited for the small ones to end theirs
              const uint32_t parts = (decode_count + 511) / 512;
#else
              const uint32_t parts = std::min(decode_pool_->threads() + 1, (decode_count + kParallelDecodeMin / 2 - 1) / (kParallelDecodeMin / 2));
#endif
              const uint32_t chunk = (decode_count + parts - 1) / parts;
              decode_pool_->Run(parts, [&](uint32_t part)
                                {
                const uint32_t v0 = part * chunk, v1 = std::min(decode_count, v0 + chunk);

                if (v0 < v1)
                  decode_part(v0, v1); });
              ++stats_.vtx_parallel_draws;
            }
            else
            {
              decode_part(0, decode_count);
            }

            out += size_t(vertex_count) * words;
            stats_.vtx_decoded_fast += decode_count;
            stats_.vtx_decoded_left_out += vertex_count - decode_count;
          }
          else
          {
            for (uint32_t v = 0; v < vertex_count; ++v)
            {
              for (const HostElement &h : host_elements)
              {
                const FetchStream &fs = fetch_streams[h.stream];
                const ResolvedStream &rs = resolved[h.stream];
                DecodeElement(h.fetch, rs.endian, rs.src + size_t(first_vertex + v) * fs.stride, out);
                out += 4;
              }
            }
          }
        }

        stats_.vtx_decode_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - decode_start).count();
        DebugAfterVertexDecode(d, up.cpu);
        capture_host_ = capture_active_ ? reinterpret_cast<const float *>(up.cpu) : nullptr;
        gfx::GpuAddress vb_address = up.gpu;
        uint32_t vb_size = vertex_count * host_stride;

        if (rect_list)
        {
          // RECTLIST: find the right-angle corner c; reconstruct the fourth vertex as a + b - c.
          const uint32_t rects = vertex_count / 3;
          const uint32_t floats = host_stride / 4;
          const Upload ex = Allocate(size_t(std::max(rects, 1u)) * 4 * host_stride, 16);

          if (!ex.cpu || !rects)
          {
            ++stats_.skip_data;
            return false;
          }

          const float *src = reinterpret_cast<const float *>(up.cpu);
          float *dst = reinterpret_cast<float *>(ex.cpu);
          rect_indices.clear();

          for (uint32_t r = 0; r < rects; ++r)
          {
            const float *v[3] = {src + size_t(3 * r) * floats, src + size_t(3 * r + 1) * floats, src + size_t(3 * r + 2) * floats};
            uint32_t corner = 0;

            if (position_element >= 0)
            {
              float best = FLT_MAX;

              for (uint32_t i = 0; i < 3; ++i)
              {
                const float *p = v[i] + 4 * position_element;
                const float *q1 = v[(i + 1) % 3] + 4 * position_element;
                const float *q2 = v[(i + 2) % 3] + 4 * position_element;
                const float dot = std::fabs((q1[0] - p[0]) * (q2[0] - p[0]) + (q1[1] - p[1]) * (q2[1] - p[1]));

                if (dot < best)
                  best = dot, corner = i;
              }
            }

            const uint32_t a = (corner + 1) % 3, b = (corner + 2) % 3;
            float *quad = dst + size_t(4 * r) * floats;
            std::memcpy(quad, v[0], 3 * size_t(floats) * 4);
            float *v3 = quad + 3 * size_t(floats);

            for (size_t e = 0; e < host_elements.size(); ++e)
            {
              for (uint32_t j = 0; j < 4; ++j)
              {
                const size_t k = 4 * e + j;
                v3[k] = host_elements[e].fetch.out == FetchElement::Out::kUint ? v[corner][k] : v[a][k] + v[b][k] - v[corner][k];
              }
            }

            rect_indices.insert(rect_indices.end(), {4 * r, 4 * r + 1, 4 * r + 2, 4 * r + a, 4 * r + b, 4 * r + 3});
          }

          ++stats_.rects_converted;
          vb_address = ex.gpu;
          vb_size = rects * 4 * host_stride;
        }

        if (gpu_vb && !rect_list)
        {
          GpuDecodeCheck(up.cpu, vb_size);
          vb_address = gpu_vb;
        }

        list_->SetVertexBuffer(0, vb_address, vb_size, host_stride);

        if (morph_key && !rect_list && morph_decoded_.size() < 4096)
          morph_decoded_[morph_key] = {vb_address, vb_size, memexport_write_seq_, morph_begin, morph_end};

        if (ventry)
        {
          ventry->hash = vhash;
          GeoStore(*ventry, up, vertex_count * host_stride);
        }
      }
    }

    list_->SetVertexBuffer(kZeroInputSlot, zero_buffer_->gpu, 256, 0);
    return true;
  }

  // Convert RECTLIST / TRIFAN / QUADLIST, then cache or upload indices.
  bool Renderer::UploadIndices(DrawContext &d)
  {
    const DrawCall &call = d.call;
    const std::vector<uint32_t> &rect_indices = d.rect_indices;
    const std::vector<uint32_t> &indices = d.indices;
    const bool rect_list = d.rect_list, convert = d.convert, index_hit = d.index_hit, index32 = d.index32;
    const uint32_t vmin = d.vmin, vmax = d.vmax;
    GeoEntry *ientry = d.ientry;
    const uint64_t ihash = d.ihash;
    uint32_t &draw_count = d.draw_count;
    bool &draw_indexed = d.draw_indexed;
    std::vector<uint32_t> converted; // TRIFAN / QUADLIST
    draw_count = call.count;
    draw_indexed = call.indexed;

    if (rect_list)
    {
      if (rect_indices.empty() || call.indexed)
      {
        ++stats_.skip_prim;
        return false;
      }

      const Upload up = Allocate(rect_indices.size() * 4, 16);

      if (!up.cpu)
        return false;

      std::memcpy(up.cpu, rect_indices.data(), rect_indices.size() * 4);
      list_->SetIndexBuffer(up.gpu, uint32_t(rect_indices.size() * 4), DXGI_FORMAT_R32_UINT);
      draw_count = uint32_t(rect_indices.size());
      draw_indexed = true;
    }
    else if (convert)
    {
      // Indices relative to first_vertex
      auto source = [&](uint32_t i) -> uint32_t
      {
        return call.indexed ? indices[i] - vmin : i;
      };

      if (call.prim == 5)
      {
        for (uint32_t i = 2; i < call.count; ++i)
          converted.insert(converted.end(), {source(0), source(i - 1), source(i)});
      }
      else
      {
        for (uint32_t q = 0; q + 3 < call.count; q += 4)
          converted.insert(converted.end(), {source(q), source(q + 1), source(q + 2), source(q), source(q + 2), source(q + 3)});
      }

      if (converted.empty())
        return false;

      const Upload up = Allocate(converted.size() * 4, 16);

      if (!up.cpu)
        return false;

      std::memcpy(up.cpu, converted.data(), converted.size() * 4);
      list_->SetIndexBuffer(up.gpu, uint32_t(converted.size() * 4), DXGI_FORMAT_R32_UINT);
      draw_count = uint32_t(converted.size());
      draw_indexed = true;
    }
    else if (call.indexed && BindLod(d))
    {
      // Welded / simplified model indices (model_lod.h)
    }
    else if (d.lod)
    {
      return false; // No room for them, and the vertices the original indices need may not have been decoded
    }
    else if (call.indexed && index_hit)
    {
      ++stats_.geo_index_hits;
      list_->SetIndexBuffer(GeoAddress(*ientry), uint32_t(size_t(call.count) * (index32 ? 4 : 2)), index32 ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT);
    }
    else if (call.indexed)
    {
      const size_t bytes = size_t(call.count) * (index32 ? 4 : 2);
      const Upload up = Allocate(bytes, 16);

      if (!up.cpu)
        return false;

      if (index32)
      {
        std::memcpy(up.cpu, indices.data(), bytes);
      }
      else
      {
        for (uint32_t i = 0; i < call.count; ++i)
        {
          const uint16_t v = uint16_t(indices[i]);
          std::memcpy(up.cpu + 2 * i, &v, 2);
        }
      }

      list_->SetIndexBuffer(up.gpu, uint32_t(bytes), index32 ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT);

      if (ientry)
      {
        ientry->hash = ihash;
        ientry->vmin = vmin;
        ientry->vmax = vmax;
        GeoStore(*ientry, up, uint32_t(bytes));
      }
    }

    return true;
  }

  // Build model LOD off-thread (sst_native_lod_budget): weld eligible triangle lists; simplify courts/NPCs at MEDIUM or LOW, characters at LOW. True: indices bound and draw_count set.
  void Renderer::NoteMorphSource(const uint32_t *ucode, uint32_t dwords, const float *constants, const uint32_t *fetch)
  {
    const memexport_blend::Shader &shader = memexport_blend::Recognise(ucode, dwords);

    if (!shader.targets)
      return;

    uint32_t stream[4];
    std::memcpy(stream, constants, 16);
    const uint32_t fc0 = fetch[2 * shader.slot], fc1 = fetch[2 * shader.slot + 1];

    if ((stream[0] >> 30) != 1 || stream[1] != 0x4B000000u || ((stream[2] >> 8) & 0x3F) != 36 || (fc0 & 3) != 3)
      return;

    if (morph_sources_.size() > 4096)
      morph_sources_.clear();

    const uint32_t begin = (stream[0] << 2) & 0x1FFFFFFFu;
    MorphSource &s = morph_sources_[begin];
    s.end = begin + 4 * (stream[3] & 0x7FFFFFu);
    s.src = fc0 & 0x1FFFFFFCu;
    s.src_bytes = fc1 & 0x03FFFFFCu;
    s.stride = 4 * shader.stride;
    s.shapes = shader.targets + 1;
    s.frame = submitted_;

    for (uint32_t i = 0; i < s.shapes; ++i)
      s.offsets[i] = 4 * uint32_t(shader.offsets[i]);
  }

  uint64_t Renderer::MorphSourceContent(uint32_t phys, uint32_t bytes)
  {
    constexpr uint32_t kMaxChanges = 24;

    if (source_contents_.size() > 4096)
      source_contents_.clear();

    SourceContent &c = source_contents_[uint64_t(phys) << 32 | bytes];

    if (c.frame == submitted_ || c.changes >= kMaxChanges)
      return c.changes >= kMaxChanges ? 0 : c.hash;

    if (!GeoWatchUsable())
      return 0;

    c.frame = submitted_;

    // No watch for it: looked at every 8th frame. None has ever changed under its address so far
    if (c.hash && c.false_alarms > 8 && ((submitted_ + (phys >> 7)) & 7) != 0)
      return c.hash;

    const uint32_t stamp = write_watch::Stamp(phys, bytes); // Before the hash: a write during it moves the next one

    if (c.armed && c.stamp == stamp)
      return c.hash;

    // Pages shared with something rewritten all the time: no more faults for them
    const bool watch = c.false_alarms <= 8;

    if (watch)
      write_watch::Arm(phys, bytes);

    const uint64_t hash = XXH3_64bits(physical_membase_ + phys, bytes) | 1;
    ++stats_.morph_source_hashes;

    if (c.hash && c.hash != hash)
    {
      ++stats_.morph_source_changes;

      if (++c.changes == kMaxChanges)
        REXLOG_INFO("[sst-native] blend shape input at {:08X} ({} bytes) keeps changing: its draws are decoded whole", phys, bytes);
    }
    else if (c.hash)
    {
      ++c.false_alarms;
    }

    c.hash = hash;
    c.stamp = stamp;
    c.armed = watch;
    return c.changes >= kMaxChanges ? 0 : hash;
  }

  // The blend shape run a morph draw reads (null: none, more than one, or other vertex data that isn't from loaded model files), which stream has it and the draw's first vertex in it
  const Renderer::MorphSource *Renderer::FindMorphSource(const DrawContext &d, uint32_t &stream, uint32_t &first, uint32_t &file_base)
  {
    const MorphSource *found = nullptr;
    const uint32_t count = d.vmax - d.vmin + 1;

    auto from_file = [&](uint32_t phys)
    {
      const uint32_t file = ModelFileId(phys);
      return file && file < model_names_.size() && !model_names_[file].empty() && model_names_[file][0] != '(';
    };

    // Why a morph draw is decoded whole: the first few, for the log
    auto miss = [&](const char *why, uint32_t i) -> const MorphSource *
    {
      if (morph_miss_logged_ < 12 && LogOnce(0xD600000000000000ull ^ (uint64_t(d.vs_entry ? d.vs_entry->hash : 0) >> 8) ^ uint64_t(i) << 50))
      {
        ++morph_miss_logged_;
        std::string text;

        for (uint32_t k = 0; k < d.fetch_stream_count; ++k)
        {
          const uint32_t phys = d.resolved[k].phys, file = phys ? ModelFileId(phys + d.first_vertex * d.fetch_streams[k].stride) : 0;
          text += std::format(" [{:08X} stride {} {}]", phys, d.fetch_streams[k].stride, file < model_names_.size() ? model_names_[file] : std::string());
        }

        REXLOG_INFO("[sst-native] morph draw decoded whole: {} (stream {}), vertices {}+{}, streams{}", why, i, d.first_vertex, count, text);
      }

      return nullptr;
    };

    for (uint32_t i = 0; i < d.fetch_stream_count; ++i)
    {
      if (!d.resolved[i].phys)
        return miss("user memory", i);

      const uint64_t begin = d.resolved[i].phys + uint64_t(d.first_vertex) * d.fetch_streams[i].stride;
      const uint64_t end = begin + uint64_t(count) * d.fetch_streams[i].stride;
      auto it = morph_sources_.upper_bound(uint32_t(begin));

      if (it != morph_sources_.begin() && (--it)->second.frame == submitted_ && end <= it->second.end)
      {
        const MorphSource &s = it->second;

        if (found || d.fetch_streams[i].stride != 12 || (begin - it->first) % 12)
          return miss(found ? "two morph outputs" : "another layout", i);

        first = uint32_t((begin - it->first) / 12);

        if ((uint64_t(first) + count) * s.stride > s.src_bytes || !GuestPhysicalReadable(s.src, s.src_bytes))
          return miss("its shapes can't be read", i);

        found = &s;
        stream = i;
      }
      else if (!from_file(uint32_t(begin)) || !from_file(uint32_t(end - 1)))
      {
        return miss("a stream that isn't in a loaded model file", i);
      }
      else if (!file_base)
      {
        file_base = uint32_t(begin);
      }
    }

    if (!found)
      return miss("no blend shape run wrote it", 0);

    return file_base ? found : miss("nothing but the blend's output", 0);
  }

  Renderer::LodEntry *Renderer::FindLod(DrawContext &d)
  {
    const DrawCall &call = d.call;
    const int detail = std::clamp(sst::cvars::model_detail.Get(), 0, 2);
    // Simplify morph snapshots at LOW; never weld changing morph vertices.
    const bool morph = d.reads_morph;
    uint32_t morph_stream = 0, morph_first = 0, morph_file = 0;
    const bool possible = call.indexed && !d.convert && !d.rect_list && call.prim == 4 && !d.computed_fetch && d.vmax >= d.vmin;
    const MorphSource *source = morph && possible && sst::cvars::native_weld.Get() ? FindMorphSource(d, morph_stream, morph_first, morph_file) : nullptr;
    const uint64_t shapes_hash = source ? MorphSourceContent(source->src, source->src_bytes) : 0;

    if (!shapes_hash)
      source = nullptr;

    const bool weld = sst::cvars::native_weld.Get() && (!morph || source);

    if ((!weld && detail >= 2) || (morph && !source && detail != 0) || !call.indexed || d.convert || d.rect_list || call.prim != 4 || d.computed_fetch || !d.ientry || !d.ihash || !d.ib_src || !(in_scene_pass_ || in_shadow_pass_) || !d.fetch_stream_count || d.vmax < d.vmin || call.count < 3)
      return nullptr;

    const uint32_t stream_base = source ? morph_file : FirstStreamPhys(d);
    const uint32_t file = ModelFileId(stream_base);

    if (!file || file >= model_names_.size() || model_names_[file].empty())
      return nullptr;

    const std::string &name = model_names_[file];
    const bool skinned = Skinned(d.vs_entry);
    // Unknown model files: allow only non-morph skinned NPC draws.
    const bool unknown_file = name.rfind("(not a known", 0) == 0;

    if (name[0] == '(' && !(unknown_file && skinned && !morph))
      return nullptr;

    const bool character = name.rfind("characters\\", 0) == 0;
    const bool npc = skinned && !morph && (unknown_file || name.rfind("stadium\\", 0) == 0);
    // Court vertices must start and end within the same model file.
    const bool court = !npc && name.rfind("stadium\\", 0) == 0 && d.fetch_stream_count &&
                       ModelFileId(stream_base + d.first_vertex * d.fetch_streams[0].stride) == file &&
                       ModelFileId(stream_base + (d.first_vertex + (d.vmax - d.vmin) + 1) * d.fetch_streams[0].stride - 1) == file;
    // Use tighter error for selected characters to prevent intersecting parts (sst_model_lod_tight_chars / sst_model_lod_error_tight).
    bool tight = false;

    if (character)
    {
      const std::string list = sst::cvars::model_lod_tight_chars.Get();
      size_t at = 0;

      while (at < list.size() && !tight)
      {
        size_t end = list.find(',', at);

        if (end == std::string::npos)
          end = list.size();

        const std::string who = list.substr(at, end - at);
        tight = !who.empty() && name.find("characters\\" + who + "\\") == 0;
        at = end + 1;
      }
    }

    bool simplify = ((court || npc) && detail <= 1) || (character && detail == 0);

    if (source)
      simplify = false; // (the welded shape is the same picture; one frame's shape says little about the others)
    else if (morph && !character)
      return nullptr;

    // Restrict simplification to opaque draws to avoid warped skies and alpha-tested details.
    if (simplify && sst::cvars::model_lod_opaque_only.Get())
    {
      const PipelineKey &key = d.key;
      int kept = -1;

      // Allow blended, depth-writing court draws only with sst_model_lod_blended_court.
      const bool blended = key.color_mask && (key.blend & 0xFFFF) != 0x0001;

      // Log excluded blended draws
      if (blended && key.depth_write && !(court && sst::cvars::model_lod_blended_court.Get()))
      {
        static std::unordered_set<uint64_t> s_seen;
        static uint32_t s_logged = 0;

        if (s_logged < 24 && s_seen.insert(d.ihash ^ uint64_t(call.count) << 40).second)
        {
          ++s_logged;
          REXLOG_INFO("[sst-native] model detail: a blended draw with depth writes from {} ({}{}, {} triangles, VS {:016X}, vertices at {:08X}) - {}", name,
                      court ? "court" : npc     ? "animated"
                                    : character ? "character"
                                                : "other",
                      skinned ? ", skinned" : "", call.count / 3,
                      d.vs_entry ? d.vs_entry->hash : 0, FirstStreamPhys(d),
                      court && sst::cvars::model_lod_blended_court.Get() ? "simplified" : "kept whole");
        }
      }

      if ((d.colorcontrol >> 3) & 1)
        kept = 0;
      else if (blended && (!key.depth_write || !court || !sst::cvars::model_lod_blended_court.Get()))
        kept = 1;
      else if (!key.depth_enable || !key.depth_write)
        kept = 2;
      else if (in_scene_pass_ && (key.depth_bias || key.slope_bias != 0.0f))
        kept = 3;

      if (kept >= 0)
      {
        ++stats_.lod_kept[kept];
        simplify = false;
      }
    }

    if (simplify)
    {
      ++stats_.lod_simplified[court ? 0 : npc ? 1
                                              : 2];
      stats_.lod_unknown_files += npc && unknown_file;
    }

    // Include vertex bytes in unknown-file keys to detect reused memory.
    if (unknown_file && !simplify)
      return nullptr;

    if (!weld && !simplify)
      return nullptr;

    if (!lod_builder_)
      lod_builder_ = std::make_unique<model_lod::Builder>();

    // Invalidate LOD results when loaded model files change.
    if (const uint32_t loads = sst::court::GpuFileLoads(); loads != lod_file_loads_)
    {
      lod_file_loads_ = loads;
      lod_entries_.clear();
      lod_front_.Clear();
    }

    // Collect completed builds
    {
      thread_local std::vector<model_lod::Result> results;
      results.clear();
      lod_builder_->Take(results);

      for (model_lod::Result &r : results)
      {
        auto it = lod_entries_.find(r.key);

        if (it == lod_entries_.end())
          continue;

        LodEntry &e = it->second;

        // Retry unwritten morph snapshots up to eight times.
        if (r.retry)
        {
          e.state = 4;
          ++e.retries;
          continue;
        }

        e.state = r.useful ? 2 : 3;
        e.indices = std::move(r.indices);
        e.used.clear();
        e.tris_before = r.triangles_before;
        e.tris_after = r.triangles_after;
        ++stats_.lod_built;
        stats_.lod_build_ms += r.ms;
        stats_.lod_useless += !r.useful;

        if (r.useful && lod_logged_ < 24)
        {
          ++lod_logged_;
          REXLOG_INFO("[sst-native] model detail: a draw of {}: {} -> {} triangles, {} -> {} vertices shaded (error {:.4f}, {:.2f} ms)", name, r.triangles_before, r.triangles_after,
                      r.vertices_before, r.vertices_after, r.error, r.ms);
        }
      }
    }

    // LOD ratios and error limits by model type
    const float ratio = float(court ? sst::cvars::model_lod_ratio.Get() : npc ? sst::cvars::model_lod_ratio_npc.Get()
                                                                              : sst::cvars::model_lod_ratio_char.Get());
    const float error = float(court ? sst::cvars::model_lod_error_court.Get() : npc ? sst::cvars::model_lod_error_npc.Get()
                                                                            : tight ? sst::cvars::model_lod_error_tight.Get()
                                                                                    : sst::cvars::model_lod_error.Get());
    uint64_t content = 0;

    if (unknown_file && d.fetch_stream_count && d.resolved[0].src)
    {
      const uint64_t begin = uint64_t(d.first_vertex) * d.fetch_streams[0].stride, bytes = uint64_t(d.vmax - d.vmin + 1) * d.fetch_streams[0].stride;

      if (begin + bytes <= d.resolved[0].size)
        content = XXH3_64bits(d.resolved[0].src + begin, size_t(bytes));
    }

    uint64_t words[16 + 3 * kMaxStreams] = {d.ihash, call.start, call.count, call.base_vertex, d.vmin, d.vmax, d.index32, d.key.layout_hash, uint64_t(weld) | uint64_t(simplify) << 1 | uint64_t(source && detail == 0) << 2,
                                            std::bit_cast<uint32_t>(ratio), std::bit_cast<uint32_t>(error), lod_file_loads_, d.fetch_stream_count, content,
                                            std::bit_cast<uint64_t>(sst::cvars::model_lod_uv_weight.Get()), 0};
    size_t nw = 16;

    for (uint32_t i = 0; i < d.fetch_stream_count && i < kMaxStreams; ++i)
    {
      words[nw++] = source && i == morph_stream ? shapes_hash + morph_first : d.resolved[i].phys; // (the shapes themselves, not where they are)
      words[nw++] = d.fetch_streams[i].stride;
      words[nw++] = d.resolved[i].endian;
    }

    const uint64_t key = XXH3_64bits(words, nw * sizeof(uint64_t));
    LodEntry *found = lod_front_.Find(key);
    bool added = false;

    if (!found)
    {
      const auto put = lod_entries_.try_emplace(key);
      found = &put.first->second;
      added = put.second;
      found->key = key;
      lod_front_.Put(key, found);
    }

    LodEntry &e = *found;

    if (added || (e.state == 4 && e.retries < 8))
    {
      const uint32_t count = d.vmax - d.vmin + 1;

      if (lod_frame_ != submitted_)
      {
        lod_frame_ = submitted_;
        lod_budget_used_ = 0;
      }

      if (lod_budget_used_ + count > uint32_t(std::max(sst::cvars::native_lod_budget.Get(), 1000)) || lod_entries_.size() > 50000)
      {
        if (added)
        {
          lod_front_.Forget(key);
          lod_entries_.erase(key); // Retry next frame
        }

        return nullptr;
      }

      lod_budget_used_ += count;
      auto job = std::make_unique<model_lod::Job>();
      job->key = key;
      job->weld = weld;
      job->simplify = simplify;
      job->loose = source ? detail == 0 : simplify && (character || npc);
      job->snapshot = morph && !source;
      job->ratio = ratio;
      job->error = error;
      job->uv_weight = float(std::max(sst::cvars::model_lod_uv_weight.Get(), 0.0));
      job->vertex_count = count;
      job->vmin = d.vmin;

      // Indices relative to vmin, copied or decoded using the guest swap mode.
      job->indices.resize(call.count);

      if (d.indices.size() == call.count)
      {
        for (uint32_t i = 0; i < call.count; ++i)
          job->indices[i] = d.indices[i] - d.vmin;
      }
      else
      {
        thread_local std::vector<uint8_t> raw;
        raw.resize(d.ib_src_bytes);
        SwapVertexData(d.index_endian, d.ib_src, raw.data(), d.ib_src_bytes);
        const uint8_t *src = raw.data() + d.ib_first;

        for (uint32_t i = 0; i < call.count; ++i)
        {
          uint32_t v;

          if (d.index32)
          {
            std::memcpy(&v, src + 4 * i, 4);
          }
          else
          {
            uint16_t h;
            std::memcpy(&h, src + 2 * i, 2);
            v = h;
          }

          job->indices[i] = v >= d.vmin && v <= d.vmax ? v - d.vmin : 0;
        }
      }

      for (uint32_t i = 0; i < d.fetch_stream_count && i < kMaxStreams; ++i)
      {
        model_lod::Stream s;
        s.stride = d.fetch_streams[i].stride;
        s.endian = d.resolved[i].endian;
        const uint64_t begin = uint64_t(d.first_vertex) * s.stride, bytes = uint64_t(count) * s.stride;

        if (d.resolved[i].src && begin + bytes <= d.resolved[i].size)
        {
          s.bytes.resize(size_t(bytes) + 16, 0);
          std::memcpy(s.bytes.data(), d.resolved[i].src + begin, size_t(bytes));
        }

        job->streams.push_back(std::move(s));
      }

      if (source)
      {
        job->morph_stream = int(morph_stream);
        job->shape_bytes = 6 * source->shapes;
        job->shapes.resize(size_t(count) * job->shape_bytes);
        const uint8_t *in = physical_membase_ + source->src + morph_first * source->stride;
        uint8_t *out = job->shapes.data();

        for (uint32_t v = 0; v < count; ++v, in += source->stride)
          for (uint32_t k = 0; k < source->shapes; ++k, out += 6)
            std::memcpy(out, in + source->offsets[k], 6);
      }

      for (size_t h = 0; h < d.host_elements.size(); ++h)
      {
        const DrawContext::HostElement &he = d.host_elements[h];

        if (he.stream < 0)
          continue;

        if (int(h) == d.position_element)
          job->position = int(job->elements.size());

        job->elements.push_back({he.fetch, he.stream, he.usage});
      }

      e.state = 1;
      ++stats_.lod_jobs;
      lod_builder_->Submit(std::move(job));
      return nullptr;
    }

    return e.state == 2 && !e.indices.empty() ? &e : nullptr;
  }

  bool Renderer::BindLod(DrawContext &d)
  {
    LodEntry *const found = d.lod_looked ? static_cast<LodEntry *>(d.lod) : FindLod(d);

    if (!found)
      return false;

    LodEntry &e = *found;
    const uint32_t bytes = uint32_t(e.indices.size() * 4);

    if (e.geo.size == bytes && e.geo.generation == geo_generation_)
    {
      list_->SetIndexBuffer(GeoAddress(e.geo), bytes, DXGI_FORMAT_R32_UINT);
    }
    else
    {
      const Upload up = Allocate(bytes, 16);

      if (!up.cpu)
        return false;

      std::memcpy(up.cpu, e.indices.data(), bytes);
      list_->SetIndexBuffer(up.gpu, bytes, DXGI_FORMAT_R32_UINT);
      GeoStore(e.geo, up, bytes);
    }

    d.draw_count = uint32_t(e.indices.size());
    d.draw_indexed = true;
    ++stats_.lod_draws;
    stats_.lod_triangles_before += e.tris_before;
    stats_.lod_triangles_after += e.tris_after;
    return true;
  }
}
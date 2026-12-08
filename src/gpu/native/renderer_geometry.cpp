// Native renderer: the geometry cache (decoded vertex / index data kept on the GPU between frames)

#include "gpu/native/draw_context.h"
#include "gpu/native/renderer_debug.h"
#include "gpu/native/write_watch.h"
#include "gpu/native/app_memory.h"

namespace sst::native
{
  using namespace renderer_detail;

  bool Renderer::GeoCacheUsable()
  {
    if (sst::cvars::native_geometry_cache_mb.Get() <= 0 || capture_active_ || sst::cvars::native_check_vs.Get() || sst::cvars::native_check_vs_all.Get() || sst::cvars::native_check_late_writes.Get())
      return false;

    if (!geo_pool_ && !geo_failed_)
    {
      geo_pool_size_ = uint64_t(std::min(sst::cvars::native_geometry_cache_mb.Get(), 4000)) << 20;
#if defined(SST_APP_MEMORY_LIMITED)
      geo_pool_size_ = std::min(geo_pool_size_, kLimitedGeometryCache);
#endif
      geo_pool_ = gfx_->CreateBuffer(geo_pool_size_, gfx::HeapType::kDefault, D3D12_RESOURCE_STATE_COMMON);

      if (!geo_pool_)
      {
        geo_failed_ = true;
        REXLOG_WARN("[sst-native] geometry cache: could not allocate {} MB", geo_pool_size_ >> 20);
        return false;
      }

      geo_pool_->SetName("sst geometry cache");

      geo_state_ = D3D12_RESOURCE_STATE_COMMON;
      REXLOG_INFO("[sst-native] geometry cache: {} MB of video memory", geo_pool_size_ >> 20);
    }

    if (!geo_pool_)
      return false;

    // Buffers decay to COMMON after each submission: make it readable as vertex / index data for this frame's draws
    const D3D12_RESOURCE_STATES kRead = D3D12_RESOURCE_STATES(D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER | D3D12_RESOURCE_STATE_INDEX_BUFFER);

    if (geo_state_ != kRead)
    {
      list_->Barrier(*geo_pool_, geo_state_, kRead);
      geo_state_ = kRead;
    }

    return true;
  }

  bool Renderer::GeoWatchUsable() const
  {
    return !geo_watch_off_ && sst::cvars::native_geometry_watch.Get() && write_watch::Enabled();
  }

  void Renderer::GeoWatchVerified(GeoEntry &e, uint32_t stamp, bool watch)
  {
    if (!watch || e.no_watch)
    {
      e.armed = false;
      return;
    }

    // Pages written while the data stayed the same: the entry shares pages with rewritten data; after a few, it's hashed every frame (no more faults for it)
    if (e.armed && e.stamp != stamp)
    {
      ++stats_.geo_watch_false;

      if (++e.false_alarms > 8)
      {
        e.no_watch = true;
        e.armed = false;
        return;
      }
    }

    e.stamp = stamp;
    e.armed = true;
    e.verified_frame = submitted_;
  }

  void Renderer::GeoWatchChanged(GeoEntry &e, uint32_t stamp, bool watch)
  {
    if (watch && e.armed && e.stamp == stamp && !geo_watch_off_)
    {
      geo_watch_off_ = true;
      REXLOG_WARN("[sst-native] geometry cache: guest data changed without the write watch seeing it; cached geometry is hashed every frame again for this session");
    }

    e.armed = false;
  }

  gfx::GpuAddress Renderer::GeoAddress(const GeoEntry &e) const
  {
    return e.pending_frame == submitted_ ? e.pending_gpu : geo_pool_->gpu + e.offset;
  }

  // The frame's stores, copied into the pool together at its end: thousands of mid-frame copies each ended the Metal render pass and grew the command buffer until the driver aborted
  void Renderer::FlushGeoCopies()
  {
    if (geo_copies_.empty())
      return;

    const D3D12_RESOURCE_STATES kRead = D3D12_RESOURCE_STATES(D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER | D3D12_RESOURCE_STATE_INDEX_BUFFER);
    list_->Barrier(*geo_pool_, geo_state_, D3D12_RESOURCE_STATE_COPY_DEST);

    for (const GeoCopy &c : geo_copies_)
      list_->CopyBuffer(*geo_pool_, c.dst_offset, *c.src, c.src_offset, c.size);

    list_->Barrier(*geo_pool_, D3D12_RESOURCE_STATE_COPY_DEST, kRead);
    geo_state_ = kRead;
    geo_copies_.clear();
  }

  void Renderer::GeoStore(GeoEntry &e, const Upload &src, uint32_t size)
  {
    // (not stored: the entry must not keep answering with old data - the caller already set its hash to the new data)
    if (!geo_pool_ || !src.buffer || !size)
    {
      e.size = 0;
      return;
    }

    const uint64_t aligned = (uint64_t(size) + 255) & ~uint64_t(255);

    if (aligned > geo_pool_size_ / 4)
    {
      e.size = 0;
      return; // not worth a quarter of the pool
    }

    // At most kMaxGeoCopies a frame (a court's arrival asks for thousands): the rest are stored on a later use
    if (geo_copies_.size() >= kMaxGeoCopies && sst::cvars::native_geo_copy_at_end.Get())
    {
      e.size = 0;
      ++stats_.geo_store_later;
      return;
    }

    if (geo_offset_ + aligned > geo_pool_size_)
    {
      // Full: start over. Older entries become misses (generation); copies later this frame are ordered after the draws reading the old data
      ++geo_generation_;
      geo_offset_ = 0;
      ++stats_.geo_flushes;
    }

    if (sst::cvars::native_geo_copy_at_end.Get())
    {
      geo_copies_.push_back({geo_offset_, src.buffer, src.offset, size});
      e.pending_frame = submitted_;
      e.pending_gpu = src.gpu;
    }
    else
    {
      const D3D12_RESOURCE_STATES kRead = D3D12_RESOURCE_STATES(D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER | D3D12_RESOURCE_STATE_INDEX_BUFFER);
      list_->Barrier(*geo_pool_, geo_state_, D3D12_RESOURCE_STATE_COPY_DEST);
      list_->CopyBuffer(*geo_pool_, geo_offset_, *src.buffer, src.offset, size);
      list_->Barrier(*geo_pool_, D3D12_RESOURCE_STATE_COPY_DEST, kRead);
      geo_state_ = kRead;
      e.pending_frame = ~0ull;
    }

    e.offset = geo_offset_;
    e.size = size;
    e.generation = geo_generation_;
    geo_offset_ += aligned;
    ++stats_.geo_stores;
    stats_.geo_store_bytes += size;
  }
}
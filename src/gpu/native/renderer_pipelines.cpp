// Native renderer pipelines

#include "gpu/native/renderer_internal.h"
#include "gpu/native/pipeline_workers.h"
#include "gpu/native/app_memory.h"

namespace sst::native
{
  using namespace renderer_detail;

  // Pipeline hashing
  uint64_t Renderer::DxilHash(const ShaderVariant *v)
  {
    if (!v)
      return 0;

    auto [it, fresh] = dxil_hashes_.try_emplace(v, 0);

    if (fresh)
      it->second = v->spec ? XXH3_64bits_withSeed(v->dxil.data(), v->dxil.size(), v->spec) : XXH3_64bits(v->dxil.data(), v->dxil.size()); // SPIR-V variants share a module

    return it->second;
  }

  void Renderer::FinishPipeline(uint64_t hash, PipelineJob &job, const PipelineKey &key)
  {
    if (job.state.load(std::memory_order_acquire) == 1)
    {
      ++stats_.pipelines_created;

      if (job.from_library)
        ++stats_.pipelines_from_cache;

      stats_.pipeline_ms += job.ms;
      pipelines_.insert_or_assign(hash, PipelineEntry(std::move(job.pso))).first->second.used = submitted_;

      if (job.linked)
        OptimisePipeline(hash, job);

      return;
    }

    failed_pipelines_.insert(hash);
    ++stats_.pipelines_failed;

    if (stats_.pipelines_failed <= 10)
    {
      std::string inputs;

      for (const auto &e : job.desc.inputs)
        inputs += std::format(" {}{}:{}@{}+{}", e.d3d.SemanticName, e.d3d.SemanticIndex, int(e.d3d.Format), e.d3d.InputSlot, e.d3d.AlignedByteOffset);

      REXLOG_WARN("[sst-native] pipeline creation failed ({:08X}): blend {:08X} topology {} inputs{}", uint32_t(job.error), key.blend, key.topology_type, inputs);
    }
  }

  // The linked pipeline draws from now on; the whole one is compiled in the background and takes its place (SwapOptimised)
  void Renderer::OptimisePipeline(uint64_t hash, const PipelineJob &job)
  {
    if (!sst::cvars::native_optimise_pipelines.Get())
      return;

    auto whole = std::make_shared<PipelineJob>();
    whole->hash = hash;
    whole->name = job.name;
    whole->desc = job.desc;
    whole->whole = true;
    optimising_.push_back(whole);
    pipeline_workers_->SubmitWhole(std::move(whole));
  }

  // Between frames: no list being recorded holds a pipeline
  void Renderer::SwapOptimised()
  {
    std::erase_if(optimising_, [&](const std::shared_ptr<PipelineJob> &job)
                  {
      const int state = job->state.load(std::memory_order_acquire);

      if (!state)
        return false;

      if (state == 1)
      {
        if (auto it = pipelines_.find(job->hash); it != pipelines_.end())
        {
          it->second.pso = std::move(job->pso);
          ++pipelines_optimised_;
        }
      }

      return true; });
  }

  void Renderer::StartPipelineWorkers()
  {
    if (pipeline_workers_)
      return;

#if defined(SST_APP_MEMORY_LIMITED)
    // iOS: up to 3 workers; extra workers compile only with sufficient memory.
    const uint32_t threads = std::clamp(uint32_t(std::thread::hardware_concurrency()) / 2, 1u, 3u);
#else
    const uint32_t threads = std::clamp(uint32_t(std::thread::hardware_concurrency()) / 4, 1u, 4u);
#endif
    pipeline_workers_ = std::make_unique<PipelineWorkers>(*gfx_, threads, sst::cvars::native_pipeline_library.Get(), shaders_ && shaders_->fast(), shaders_ ? shaders_->PackId() : 0, &pipelines_outstanding_);

    if (shaders_ && pipeline_workers_->halves && sst::cvars::native_prepare_all_shaders.Get())
      pipeline_workers_->PreparePack(shaders_->PackShaders(), shaders_->PackId());
  }

  // Reflections changed: the other versions of the game's shaders are prepared
  void Renderer::CheckReflections()
  {
    const int mode = ReflectionsOn();

    if (mode == reflections_seen_ || !shaders_)
      return;

    const uint32_t able = shaders_->PackFlatShaders();

    if (!mode && !able)
      REXLOG_WARN("[sst-native] reflections OFF: the shader pack is from before this setting (bake it again: tools/gather_shaders.py --pack); shiny materials stay");
    else
      REXLOG_INFO("[sst-native] reflections {} ({} shaders in the pack can go without)", mode ? "ON" : "OFF", able);

    const bool changed = reflections_seen_ >= 0;
    reflections_seen_ = mode;

    // The shaders the game has so far, in the versions this setting needs
    if (changed)
      for (size_t i = 0; i < shiny_.size(); ++i)
        PrepareShader(shiny_[i]);
  }

  // Render thread, when the game creates a shader: compiled now instead of at its first draw
  void Renderer::PrepareShader(ShaderEntry *entry)
  {
    if (!entry || !gfx_ || !sst::cvars::native_shader_halves.Get())
      return;

    StartPipelineWorkers();

    if (!pipeline_workers_->halves)
      return;

    const bool vertex = entry->stage == ShaderStage::kVertex;
    const uint32_t bits = pack::RuntimeSpecBits(!vertex) & entry->spec_mask.load(std::memory_order_relaxed);

    const uint32_t mask = !vertex && shaders_->spirv() ? entry->spec_mask.load(std::memory_order_relaxed) : 0;
    const uint32_t flat = mask & pack::kSpecFlat;
    const bool on = ReflectionsOn();

    // Preserve reflections where Eggman's glasses may need them.
    const bool shiny = on || !flat || (mask & pack::kSpecSoft);

    if (flat && known_shiny_.insert(entry).second)
      shiny_.push_back(entry);

    for (const uint32_t spec : {0u, bits, flat, flat | bits})
    {
      if ((spec & flat) ? on : !shiny)
        continue;

      if (const ShaderVariant *v = shaders_->GetVariant(entry, spec); v && prepared_.insert(v).second)
        pipeline_workers_->Prepare({v->dxil.data(), v->dxil.size(), v->spec}, vertex);
    }
  }

  // Evict idle pipelines on memory-limited platforms; defer destruction until GPU completion
  void Renderer::EvictPipelines()
  {
#if defined(SST_APP_MEMORY_LIMITED)
    // Metal pipelines use ~4 MB each; a court creates 100-200.
    // - Loading under memory pressure: evict after 2 s of inactivity.
    // - Memory shortage: evict after 5 s.
    // - Otherwise: keep 300 pipelines, evicting after 60 s (30 s with low memory, 15 s with high GPU usage).
    constexpr size_t kKeep = 300, kLoadingSet = 24;

    // Handle pipeline shortages at most every 2 s; texture shortages are separate.
    static uint32_t seen_shortages = 0;
    static uint64_t last_response = 0;
    const uint32_t shortages = PipelineShortages();
    const bool shortage = shortages != seen_shortages && (last_response == 0 || submitted_ >= last_response + 120);

    if (shortage)
    {
      seen_shortages = shortages;
      last_response = submitted_;
      REXLOG_WARN("[sst-native] memory ran short (#{}; {} MB left before iOS's memory limit): freeing pipelines and textures not used lately", shortages,
                  AppMemoryHeadroom() >> 20);
    }
    else if (submitted_ % 30 != 0)
    {
      return;
    }
    else
    {
      RestoreMemoryReserve();
    }

    size_t recent = 0;

    for (const auto &[hash, e] : pipelines_)
    {
      if (e.used + 60 >= submitted_)
        ++recent;
    }

    // Keep previous courts' pipelines while memory allows to avoid recompilation.
    constexpr uint64_t kKeepCourtHeadroom = 1500ull << 20;
    constexpr size_t kKeepCourtMax = 450;
    const bool gpu_high = gfx_->GpuMemoryUsed() > GpuMemoryHigh();
    const bool roomy = !gpu_high && AppMemoryHeadroom() >= kKeepCourtHeadroom && pipelines_.size() < kKeepCourtMax;
    const bool loading = !shortage && !roomy && recent < kLoadingSet && pipelines_.size() > recent + 32;
    const bool low = shortage || gpu_high || AppMemoryHeadroom() < kLowHeadroom || PipelineShortRecently();
    // Idle limits: 5 s shortage, 2 s loading, 15 s high GPU usage, 30 s low memory, 60 s normal.
    const uint64_t idle = shortage ? 300 : loading ? 120
                                       : gpu_high  ? 900
                                       : low       ? 1800
                                                   : 3600;
    const bool all = shortage || loading || low; // Otherwise stop at kKeep

    if (!all && pipelines_.size() <= kKeep)
      return;

    std::vector<std::pair<uint64_t, uint64_t>> old; // Last used frame, hash

    for (const auto &[hash, e] : pipelines_)
    {
      if (e.used + idle < submitted_)
        old.emplace_back(e.used, hash);
    }

    std::sort(old.begin(), old.end());
    size_t n = 0;

    for (const auto &[used, hash] : old)
    {
      if (!all && pipelines_.size() <= kKeep)
        break;

      pipelines_.erase(hash);
      remade_.insert(hash);
      ++n;
    }

    if (remade_.size() > 16384)
      remade_.clear();

    if (n)
    {
      pipelines_evicted_ += n;
      REXLOG_INFO("[sst-native] pipelines: freed {} not used lately ({} kept, {} freed so far){}", n, pipelines_.size(), pipelines_evicted_,
                  shortage ? " - memory ran short" : loading ? " - few pipelines in use (loading)"
                                                 : low       ? " - memory is low"
                                                             : "");
    }
#endif
  }

  // Prioritize UI draws to prevent menu and HUD flicker.
  gfx::Pipeline *Renderer::GetPipeline(const PipelineKey &key, const std::vector<gfx::InputElement> &layout, const ShaderVariant *vs, const ShaderVariant *ps, bool urgent)
  {
    const uint64_t hash = XXH3_64bits(&key, sizeof(key));

    if (auto it = pipelines_.find(hash); it != pipelines_.end())
    {
      if (it->second.used != submitted_)
        ++frame_pipelines_used_;

      it->second.used = submitted_;
      return it->second.get();
    }

    if (failed_pipelines_.count(hash))
      return nullptr;

    if (auto it = pending_pipelines_.find(hash); it != pending_pipelines_.end())
    {
      if (urgent && it->second->state.load(std::memory_order_acquire) == 0)
      {
        // Wait up to 2 s for the queued pipeline.
        const auto t0 = std::chrono::steady_clock::now();

        while (it->second->state.load(std::memory_order_acquire) == 0 && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(2))
          std::this_thread::sleep_for(std::chrono::milliseconds(1));

        ++stats_.pipelines_urgent;
        stats_.pipeline_urgent_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
      }

      if (it->second->state.load(std::memory_order_acquire) == 0)
      {
        ++stats_.skip_pipeline_pending;
        ++frame_pipeline_skips_;
        return nullptr;
      }

      FinishPipeline(hash, *it->second, key);
      pending_pipelines_.erase(it);
      auto done = pipelines_.find(hash);
      return done != pipelines_.end() ? done->second.get() : nullptr;
    }

    StartPipelineWorkers();

    gfx::PipelineDesc d;
    d.layout = gfx::Layout::kDraw;
    d.vs = {vs->dxil.data(), vs->dxil.size(), vs->spec};

    if (ps)
      d.ps = {ps->dxil.data(), ps->dxil.size(), ps->spec}; // Null for depth-only

    const uint32_t b = key.blend;
    D3D12_RENDER_TARGET_BLEND_DESC &rt = d.blend.RenderTarget[0];
    rt.SrcBlend = BlendFactor(b & 0x1F, false);
    rt.BlendOp = BlendOp((b >> 5) & 7);
    rt.DestBlend = BlendFactor((b >> 8) & 0x1F, false);
    rt.SrcBlendAlpha = BlendFactor((b >> 16) & 0x1F, true);
    rt.BlendOpAlpha = BlendOp((b >> 21) & 7);
    rt.DestBlendAlpha = BlendFactor((b >> 24) & 0x1F, true);
    rt.BlendEnable = !(rt.SrcBlend == D3D12_BLEND_ONE && rt.DestBlend == D3D12_BLEND_ZERO && rt.BlendOp == D3D12_BLEND_OP_ADD && rt.SrcBlendAlpha == D3D12_BLEND_ONE && rt.DestBlendAlpha == D3D12_BLEND_ZERO && rt.BlendOpAlpha == D3D12_BLEND_OP_ADD);
    rt.LogicOp = D3D12_LOGIC_OP_NOOP;
    rt.RenderTargetWriteMask = key.color_mask;

    d.raster.FillMode = D3D12_FILL_MODE_SOLID;
    d.raster.CullMode = key.cull == 1 ? D3D12_CULL_MODE_FRONT : key.cull == 2 ? D3D12_CULL_MODE_BACK
                                                                              : D3D12_CULL_MODE_NONE;
    d.raster.FrontCounterClockwise = key.front_ccw;
    d.raster.DepthClipEnable = TRUE;
    d.raster.DepthBias = key.depth_bias;
    d.raster.SlopeScaledDepthBias = key.slope_bias;

    d.depth.DepthEnable = key.depth_enable;
    d.depth.DepthWriteMask = key.depth_write ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
    d.depth.DepthFunc = D3D12_COMPARISON_FUNC(key.depth_func + 1); // Xenos 0-7

    d.inputs = layout;
    d.strip_cut = key.strip_cut == 1 ? D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFF : key.strip_cut == 2 ? D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFFFFFF
                                                                                                      : D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;

    d.topology = D3D12_PRIMITIVE_TOPOLOGY_TYPE(key.topology_type);
    d.rtv = key.rtv_format ? DXGI_FORMAT(key.rtv_format) : kOutputFormat;
    const uint32_t dsv_kind = key.dsv & 0xF;
    d.dsv = dsv_kind == 0 ? kDepthFormat : dsv_kind == 2 ? DXGI_FORMAT_D32_FLOAT_S8X24_UINT
                                                         : DXGI_FORMAT_UNKNOWN;

    d.samples = 1u << (key.dsv >> 4);

    auto job = std::make_shared<PipelineJob>();
    job->hash = hash;
    job->desc = std::move(d);

    // Stable library key uses shader content instead of pointers.
    {
      PipelineKey stable = key;
      stable.vs = nullptr;
      stable.ps = nullptr;
      const uint64_t parts[3] = {XXH3_64bits(&stable, sizeof(stable)), DxilHash(vs), DxilHash(ps)};
      const std::string name = std::format("sst{:016X}", XXH3_64bits(parts, sizeof(parts)));
      job->name.assign(name.begin(), name.end());
    }

    // Both shaders compiled already: linked here, and drawn in this very frame
    if (pipeline_workers_->halves)
    {
      const auto t0 = std::chrono::steady_clock::now();

      if ((job->pso = gfx_->LinkPipeline(job->desc, false)))
      {
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        ++links_;
        link_ms_ += ms;
        link_max_ms_ = std::max(link_max_ms_, ms);
        remade_.erase(hash);
        job->ms = ms;
        job->linked = true;
        job->state.store(1, std::memory_order_release);
        FinishPipeline(hash, *job, key);
        return pipelines_.find(hash)->second.get();
      }
    }

    if (sst::cvars::native_pipeline_async.Get() && !urgent)
    {
      if (pipeline_workers_->TryLoad(*job))
      {
        FinishPipeline(hash, *job, key);
        auto done = pipelines_.find(hash);
        return done != pipelines_.end() ? done->second.get() : nullptr;
      }

      // Prioritize evicted pipelines and wait briefly for Metal's cached rebuild (50 ms per frame).
      const bool again = remade_.erase(hash) != 0;
      pending_pipelines_.emplace(hash, job);
      pipeline_workers_->Submit(job, again);

      if (again && frame_remade_wait_ms_ < kRemadeWaitMs)
      {
        const auto t0 = std::chrono::steady_clock::now();

        while (job->state.load(std::memory_order_acquire) == 0 && frame_remade_wait_ms_ + std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() < kRemadeWaitMs)
          std::this_thread::sleep_for(std::chrono::microseconds(500));

        frame_remade_wait_ms_ += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        ++stats_.pipelines_remade;

        if (job->state.load(std::memory_order_acquire) != 0)
        {
          ++stats_.pipelines_remade_in_time;
          FinishPipeline(hash, *job, key);
          pending_pipelines_.erase(hash);
          auto done = pipelines_.find(hash);
          return done != pipelines_.end() ? done->second.get() : nullptr;
        }
      }

      ++stats_.skip_pipeline_pending;
      ++frame_pipeline_skips_;
      return nullptr;
    }

    pipeline_workers_->Build(*job);

    if (urgent)
    {
      ++stats_.pipelines_urgent;
      stats_.pipeline_urgent_ms += job->ms;
    }

    FinishPipeline(hash, *job, key);
    auto done = pipelines_.find(hash);
    return done != pipelines_.end() ? done->second.get() : nullptr;
  }
}
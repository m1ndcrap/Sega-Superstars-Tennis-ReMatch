// GPU memory-export shaders (morph / skinning): --sst_gpu_memexport=frame
//
// Dispatch in the frame pre-pass, decode morph output on the GPU, and cache static inputs. CPU provides reference and fallback.

#include <algorithm>
#include "game/heap_frees.h"
#include "gpu/native/renderer_internal.h"
#include "gpu/native/draw_context.h"
#include "gpu/native/memexport_gpu.h"
#include "gpu/native/write_watch.h"

#include <atomic>

namespace sst::native
{
  using namespace renderer_detail;

  struct Renderer::GpuMemexportCheck
  {
    std::mutex mutex;
    uint64_t sampled = 0, not_started = 0, failed = 0, runs = 0, vertices = 0;
    uint64_t words = 0, exact = 0, close = 0, mismatched = 0, counters_differ = 0, outside_window = 0, unsupported = 0;
    double max_abs = 0, max_rel = 0, gpu_ms = 0, cpu_ms = 0;
    std::string first_mismatch, last_error;
    struct Shader
    {
      uint64_t runs = 0, vertices = 0;
      double gpu_ms = 0, cpu_ms = 0;
      bool specialised = false;
    };
    std::unordered_map<uint64_t, Shader> by_shader; // Compared runs per shader

    // Frame-mode stats (render thread only)
    uint64_t frame_dispatches = 0, frame_vertices = 0, frame_staged = 0, frame_not_ready = 0, frame_refused = 0, frame_cpu_skipped = 0, frame_unfinished = 0;
    double frame_stage_ms = 0;

    // Input stats: cached, staged, aliased, partial overlaps, and previous-frame morph output
    uint64_t static_hits = 0, static_copies = 0, static_dynamic = 0, static_full = 0, inputs_aliased = 0, inputs_partial = 0, inputs_prev_frame = 0;
    uint64_t static_copy_bytes = 0;
    uint64_t writeback_bytes = 0, writebacks = 0, writebacks_gone = 0;

    // GPU decoding of morph-output vertices
    uint64_t decode_draws = 0, decode_vertices = 0, decode_staged = 0, decode_not_ready = 0, decode_refused = 0, decode_not_gpu = 0;
    uint64_t decode_unchecked = 0; // GPU-only output cannot be compared
    uint64_t decode_checked = 0, decode_words = 0, decode_exact = 0, decode_close = 0, decode_different = 0;
    double decode_ms = 0;
    std::string decode_first_difference;

    // Fall back to CPU for the session if a run or decode differs by over 1% of words (e.g. Intel UHD 630 Vulkan).
    std::atomic<bool> wrong{false};

    void MarkWrong(const memexport_gpu::Comparison &c, const std::string &what)
    {
      if (c.mismatched * 100 <= c.words || wrong.exchange(true))
        return;

      REXLOG_WARN("[sst-native] memexport GPU: this GPU's results differ from the CPU's ({} of {} words of {}): memory-export shaders and their vertices go back to the CPU "
                  "for this session",
                  c.mismatched, c.words, what);
    }
  };

  // Sampled run: GPU output and counters valid until slot reuse; CPU output in the job.
  struct GpuFrameRun
  {
    std::shared_ptr<MemexportJob> job;
    uint64_t ticket = 0; // CPU job ticket (0: synchronous)
    const uint8_t *output = nullptr;
    const uint32_t *counters = nullptr;
    uint32_t size = 0, endian = 0, count = 0;
    uint64_t vs_hash = 0;
    bool specialised = false;
  };

  // Decoded shader program and optional specialised kernel
  namespace
  {
    // Backend kernel language (kNone: no compute)
    memexport_gpu::Language KernelLanguage(gfx::KernelLanguage l)
    {
      return l == gfx::KernelLanguage::kHlslSpirv ? memexport_gpu::Language::kSpirv : l == gfx::KernelLanguage::kHlslDxil ? memexport_gpu::Language::kDxil
                                                                                                                          : memexport_gpu::Language::kMsl;
    }
  }

  bool Renderer::GpuComputeAvailable() const
  {
    if (!gfx_ || gfx_->kernel_language() == gfx::KernelLanguage::kNone || (gpu_check_ && gpu_check_->wrong.load(std::memory_order_relaxed)))
      return false;

    return gfx_->kernel_language() == gfx::KernelLanguage::kMsl || gpu_probe_ == GpuProbe::kPassed;
  }

  // Run the probe once at frame start, after background compilation.
  void Renderer::RunGpuProbe()
  {
    const gfx::KernelLanguage language = gfx_ ? gfx_->kernel_language() : gfx::KernelLanguage::kNone;

    if (gpu_probe_ != GpuProbe::kNotRun || !upload_open_ || !upload_list_ || sst::cvars::gpu_memexport.Get() != "frame" || language == gfx::KernelLanguage::kNone || language == gfx::KernelLanguage::kMsl)
      return;

    void *pso = gfx_->ComputeKernel(&memexport_gpu::ProbeSource(KernelLanguage(language)), "sst_probe");

    if (!pso)
      return;

    const Upload params = Allocate(4 * 72, 16), out = AllocateGpuOutput(4 * memexport_gpu::kProbeOutputWords), stats = AllocateGpuOutput(64);
    const gfx::GpuAddress data = params.cpu ? gfx_->ShaderAddress(params.gpu + 64) : 0;

    if (!params.cpu || !out.cpu || !stats.cpu || !data)
    {
      gpu_probe_ = GpuProbe::kFailed;
      REXLOG_WARN("[sst-native] memexport GPU probe: no memory for it - memory-export shaders stay on the CPU");
      return;
    }

    gpu_probe_params_ = memexport_gpu::ProbeParams(data);
    std::memcpy(params.cpu, gpu_probe_params_.data(), gpu_probe_params_.size() * 4);
    std::fill_n(reinterpret_cast<uint32_t *>(out.cpu), memexport_gpu::kProbeOutputWords, 0xCDCDCDCDu);
    std::memset(stats.cpu, 0, 64);
    const gfx::GpuAddress buffers[4] = {params.gpu, params.gpu, out.gpu, stats.gpu};
    upload_list_->Dispatch(pso, buffers, 4, 1, false);
    ++gpu_frame_dispatches_; // Ensure the upload list is submitted
    gpu_probe_ = GpuProbe::kRunning;
    gpu_probe_slot_ = frame_res_;
    gpu_probe_out_ = reinterpret_cast<const uint32_t *>(out.cpu);
  }

  // Check the completed probe before its frame slot is reused.
  void Renderer::CheckGpuProbe(uint32_t slot)
  {
    if (gpu_probe_ != GpuProbe::kRunning || slot != gpu_probe_slot_)
      return;

    // Retry the GPU probe if its output was never written
    if (std::all_of(gpu_probe_out_, gpu_probe_out_ + memexport_gpu::kProbeOutputWords, [](uint32_t w)
                    { return w == 0xCDCDCDCDu; }) &&
        ++gpu_probe_retries_ <= 5)
    {
      REXLOG_INFO("[sst-native] memexport GPU probe: its output wasn't written (its frame never ran on the GPU) - running it again ({} of 5)", gpu_probe_retries_);
      gpu_probe_ = GpuProbe::kNotRun;
      gpu_probe_out_ = nullptr;
      return;
    }

    const std::string wrong = memexport_gpu::CheckProbe(gpu_probe_params_.data(), gpu_probe_out_);
    gpu_probe_ = wrong.empty() ? GpuProbe::kPassed : GpuProbe::kFailed;
    gpu_probe_out_ = nullptr;
    const char *backend = gfx_->backend() == gfx::Backend::kD3D12 ? "D3D12" : "Vulkan";

    if (wrong.empty())
      REXLOG_INFO("[sst-native] memexport GPU probe ({}): every check right - memory-export shaders run on the GPU", backend);
    else
      REXLOG_WARN("[sst-native] memexport GPU probe ({}): this GPU computes something else - {}. Memory-export shaders stay on the CPU", backend, wrong);
  }

  struct GpuShaderKernel
  {
    memexport_gpu::Program program;
    std::string specialised; // Empty: generic kernel
  };

  // Decode once and retain specialised kernel source for its lifetime.
  std::shared_ptr<void> Renderer::GpuKernelFor(uint64_t vs_hash, const std::vector<uint32_t> &ucode)
  {
    std::shared_ptr<void> &slot = gpu_programs_[vs_hash ^ (uint64_t(ucode.size()) << 48)];

    if (slot)
      return slot;

    auto kernel = std::make_shared<GpuShaderKernel>();

    if (!memexport_gpu::BuildProgram(ucode.data(), uint32_t(ucode.size()), &kernel->program))
    {
      REXLOG_WARN("[sst-native] memexport GPU: VS {:016X} not decoded: {}", vs_hash, kernel->program.why);
    }
    else
    {
      const memexport_gpu::Specialised sp = memexport_gpu::Specialise(kernel->program);
      kernel->specialised = memexport_gpu::SpecialisedSource(sp, KernelLanguage(gfx_->kernel_language()));

      if (sp.ok)
        REXLOG_INFO("[sst-native] memexport GPU: VS {:016X} gets a kernel of its own ({} control flow entries, {} instructions, {} temp registers)", vs_hash, kernel->program.cf.size() / 4, kernel->program.instr.size() / 8, sp.temps);
      else
        REXLOG_INFO("[sst-native] memexport GPU: VS {:016X} runs on the generic kernel ({})", vs_hash, sp.why);
    }

    slot = kernel;
    return slot;
  }

  void Renderer::HarvestGpuKernels(uint64_t vs_hash, const std::vector<uint32_t> &ucode)
  {
    if (sst::cvars::gpu_memexport.Get() != "frame" || gpu_probe_ == GpuProbe::kPassed || !gfx_ || gfx_->kernel_language() != gfx::KernelLanguage::kHlslSpirv || !kernel_harvested_.insert(vs_hash).second)
      return;

    const auto *kernel = static_cast<const GpuShaderKernel *>(GpuKernelFor(vs_hash, ucode).get());
    const std::string &generic = memexport_gpu::KernelSource(KernelLanguage(gfx_->kernel_language()));

    if (kernel && kernel->program.ok && !kernel->specialised.empty())
      gfx_->ComputeKernel(&kernel->specialised, "sst_memexport");

    if (kernel_harvested_.size() == 1)
    {
      gfx_->ComputeKernel(&generic, "sst_memexport");
      gfx_->ComputeKernel(&memexport_gpu::VertexDecodeSource(KernelLanguage(gfx_->kernel_language())), "sst_vdecode");
    }
  }

  // Sample the first run, then once per second per shader
  bool Renderer::WantGpuMemexportCheck(uint64_t vs_hash)
  {
    if (!GpuComputeAvailable())
      return false;

    if (sst::cvars::gpu_memexport.Get() != "frame")
      return false;

    const auto now = std::chrono::steady_clock::now();

    if (auto it = gpu_check_last_.find(vs_hash); it != gpu_check_last_.end() && now - it->second < std::chrono::seconds(1))
      return false;

    // Limit to 8 samples per second overall
    if (now - gpu_check_any_ < std::chrono::milliseconds(125))
      return false;

    gpu_check_last_[vs_hash] = gpu_check_any_ = now;
    return true;
  }

  // Compare GPU and CPU output and counters (check.mutex held)
  void Renderer::CompareGpuRun(GpuMemexportCheck &into, const MemexportJob &run, const uint8_t *output, const uint32_t *counters, uint64_t vs_hash, uint32_t endian, uint32_t count, bool specialised, double gpu_ms)
  {
    GpuMemexportCheck *check = &into;
    const MemexportJob *job = &run;

    memexport_gpu::Comparison c;
    memexport_gpu::Compare(job->verify_after.data(), output, job->verify_size, endian, &c);
    ++check->runs;
    GpuMemexportCheck::Shader &sh = check->by_shader[vs_hash];
    ++sh.runs;
    sh.vertices += count;
    sh.gpu_ms += gpu_ms;
    sh.cpu_ms += job->ms;
    sh.specialised = specialised;
    check->vertices += count;
    check->words += c.words;
    check->exact += c.exact;
    check->close += c.close;
    check->mismatched += c.mismatched;
    check->MarkWrong(c, std::format("VS {:016X}", vs_hash));
    check->max_abs = std::max(check->max_abs, c.max_abs);
    check->max_rel = std::max(check->max_rel, c.max_rel);
    check->gpu_ms += gpu_ms;
    check->cpu_ms += job->ms;
    check->outside_window += counters[memexport_gpu::kStatOutsideWindow];
    check->unsupported += counters[memexport_gpu::kStatUnsupportedFormat];

    const MemexportStats &st = job->stats;
    const bool counters_agree = counters[memexport_gpu::kStatElements] == st.elements && counters[memexport_gpu::kStatFetchOob] == st.fetch_oob && counters[memexport_gpu::kStatMalformed] == st.malformed && counters[memexport_gpu::kStatBadAddress] == st.bad_address && counters[memexport_gpu::kStatVertices] == count;

    if (!counters_agree)
      ++check->counters_differ;

    if (check->first_mismatch.empty() && (c.mismatched || !counters_agree))
    {
      check->first_mismatch = std::format("VS {:016X}, {} vertices: ", vs_hash, count);

      if (c.mismatched)
        check->first_mismatch += std::format("{} words differ, first word {} (element {}): CPU {} GPU {}; ", c.mismatched, c.first_word, c.first_word / 4, c.first_cpu, c.first_gpu);

      check->first_mismatch += std::format("elements CPU {} GPU {}, fetch out of bounds {} / {}, malformed {} / {}, bad address {} / {}, vertices run {}", st.elements, counters[memexport_gpu::kStatElements], st.fetch_oob, counters[memexport_gpu::kStatFetchOob], st.malformed, counters[memexport_gpu::kStatMalformed], st.bad_address, counters[memexport_gpu::kStatBadAddress], counters[memexport_gpu::kStatVertices]);
    }
  }

  // Cache static guest inputs while write stamps match (up to 120 frames); 0 means stage.
  gfx::GpuAddress Renderer::GpuStaticInput(uint32_t phys, uint32_t size, const uint8_t *src, const char *who)
  {
    GpuMemexportCheck &c = *gpu_check_;

    if (!size || !write_watch::Enabled())
      return 0;

    const uint64_t key = (uint64_t(phys) << 32) | size;
    GpuStatic &e = gpu_static_[key];

    if (e.dynamic)
    {
      ++c.static_dynamic;
      return 0;
    }

    const uint32_t stamp = write_watch::Stamp(phys, size);

    if (e.buffer && e.stamp == stamp && submitted_ - e.copied_frame < 120)
    {
      ++c.static_hits;
      e.used_frame = submitted_;
      return e.buffer->gpu;
    }

    // Replace changed buffers; keep old ones alive for in-flight frames.
    if (e.buffer)
    {
      gpu_static_bytes_ -= e.buffer->size;
      gpu_static_retired_.push_back({submitted_, std::move(e.buffer)});

      if (e.stamp != stamp && ++e.changes >= 4) // Stage every frame after 4 changes
      {
        e.dynamic = true;
        ++c.static_dynamic;

        if (gpu_static_dynamic_logged_++ < 12)
          REXLOG_INFO("[sst-native] memexport GPU: input {:08X} ({} KB, {}) keeps changing: staged every frame from now on", phys, size >> 10, who);

        return 0;
      }
    }

    if (gpu_static_bytes_ + size > (64u << 20))
    {
      ++c.static_full;
      return 0;
    }

    gfx::BufferRef b = gfx_->CreateBuffer(size, gfx::HeapType::kUpload, D3D12_RESOURCE_STATE_GENERIC_READ);

    if (!b || !b->cpu)
      return 0;

    b->SetName("sst memexport input");
    write_watch::Arm(phys, size); // Stamp before arming so later writes change the stamp or enter the copy
    std::memcpy(b->cpu, src, size);
    e.buffer = std::move(b);
    e.stamp = stamp;
    e.copied_frame = e.used_frame = submitted_;
    gpu_static_bytes_ += size;
    ++c.static_copies;
    c.static_copy_bytes += size;
    return e.buffer->gpu;
  }

  // Retire replaced or 600-frame-idle buffers after in-flight use.
  void Renderer::RetireGpuStatic()
  {
    for (auto it = gpu_static_.begin(); it != gpu_static_.end();)
    {
      if (it->second.buffer && submitted_ - it->second.used_frame > 600)
      {
        gpu_static_bytes_ -= it->second.buffer->size;
        gpu_static_retired_.push_back({submitted_, std::move(it->second.buffer)});
        it = gpu_static_.erase(it);
      }
      else
      {
        ++it;
      }
    }

    size_t n = 0;

    while (n < gpu_static_retired_.size() && submitted_ - gpu_static_retired_[n].first > kSlots + 1)
      ++n;

    gpu_static_retired_.erase(gpu_static_retired_.begin(), gpu_static_retired_.begin() + n);
  }

  // Resolve input from GPU output, static cache, or guest staging; set *barrier for dispatch dependencies.
  gfx::GpuAddress Renderer::GpuInputAddress(uint32_t begin, uint32_t size, bool *barrier, const char *who)
  {
    GpuMemexportCheck &c = *gpu_check_;
    const uint64_t end = uint64_t(begin) + size;

    for (auto o = gpu_outputs_.rbegin(); o != gpu_outputs_.rend(); ++o)
    {
      if (begin < uint64_t(o->begin) + o->size && end > o->begin)
      {
        if (o->gpu && begin >= o->begin && end <= uint64_t(o->begin) + o->size)
        {
          ++c.inputs_aliased;
          *barrier = true;
          return o->gpu + (begin - o->begin);
        }

        ++c.inputs_partial;
        return StageGpuInput(begin, size);
      }
    }

    // Stage current CPU or previous-frame morph output
    for (const auto &[mb, me] : memexport_written_)
      if (begin < me && end > mb)
        return StageGpuInput(begin, size);

    for (const auto &[mb, me] : memexport_written_prev_)
    {
      if (begin < me && end > mb)
      {
        ++c.inputs_prev_frame;

        // Reuse GPU-only output before guest writeback
        if (const GpuMorphOutput *o = PrevGpuOutput(begin, end); o && o->gpu_only && o->gpu && begin >= o->begin && end <= uint64_t(o->begin) + o->size && sst::cvars::gpu_morph_prev.Get())
          return o->gpu + (begin - o->begin);

        return StageGpuInput(begin, size);
      }
    }

    if (const gfx::GpuAddress kept = GpuStaticInput(begin, size, physical_membase_ + begin, who))
      return kept;

    return StageGpuInput(begin, size);
  }

  const Renderer::GpuMorphOutput *Renderer::PrevGpuOutput(uint64_t begin, uint64_t end) const
  {
    for (auto o = gpu_outputs_prev_.rbegin(); o != gpu_outputs_prev_.rend(); ++o)
      if (begin < uint64_t(o->begin) + o->size && end > o->begin)
        return &*o;

    return nullptr;
  }

  gfx::GpuAddress Renderer::StageGpuInput(uint32_t begin, uint32_t size)
  {
    const Upload u = Allocate(std::max<size_t>(size, 16), 16);

    if (!u.cpu)
      return 0;

    std::memcpy(u.cpu, physical_membase_ + begin, size);
    gpu_check_->frame_staged += size;
    return u.gpu;
  }

  // Shared, cached GPU output for readback and comparison; reset on slot reuse.
  Renderer::Upload Renderer::AllocateGpuOutput(size_t size)
  {
    std::vector<GpuOutPage> &pages = gpu_out_pages_[frame_res_];
    size_t &page = gpu_out_page_[frame_res_], &offset = gpu_out_offset_[frame_res_];

    for (;;)
    {
      if (page < pages.size())
      {
        GpuOutPage &p = pages[page];
        const size_t start = (offset + 15) & ~size_t(15);

        if (start + size <= p.size)
        {
          offset = start + size;
          return {p.cpu + start, p.gpu + start, p.buffer.get(), start};
        }

        ++page;
        offset = 0;
        continue;
      }

      GpuOutPage p;
      p.size = std::max<size_t>(8u << 20, (size + 0xFFFF) & ~size_t(0xFFFF));
      p.buffer = gfx_->CreateBuffer(p.size, gfx::HeapType::kGpuOutput, D3D12_RESOURCE_STATE_COMMON);

      if (!p.buffer || !p.buffer->gpu)
        return {};

      p.buffer->SetName("sst memexport output");
      p.cpu = const_cast<uint8_t *>(p.buffer->Map(0, p.size)); // Metal: permanently mapped buffer
      p.gpu = p.buffer->gpu;

      if (!p.cpu)
        return {};

      pages.push_back(std::move(p));
    }
  }

  // Dispatch in the pre-pass with staged parameters and output, after queuing the CPU job.
  gfx::GpuAddress Renderer::StartGpuFrameRun(const MemexportJob &job, const std::shared_ptr<MemexportJob> &shared, uint64_t ticket, uint64_t vs_hash, uint32_t out_begin, uint32_t out_size, uint32_t endian, bool writeback)
  {
    if (!upload_open_ || !upload_list_ || job.indices.empty())
      return 0;

    if (!gpu_check_)
      gpu_check_ = std::make_shared<GpuMemexportCheck>();

    GpuMemexportCheck &c = *gpu_check_;
    const auto t0 = std::chrono::steady_clock::now();
    const GpuShaderKernel &kernel = *static_cast<const GpuShaderKernel *>(GpuKernelFor(vs_hash, job.ucode).get());

    if (!kernel.program.ok)
    {
      ++c.frame_refused;
      return 0;
    }

    const bool specialised = !kernel.specialised.empty();
    void *pso = gfx_->ComputeKernel(specialised ? &kernel.specialised : &memexport_gpu::KernelSource(KernelLanguage(gfx_->kernel_language())), "sst_memexport");

    if (!pso)
    {
      ++c.frame_not_ready; // Compiling
      return 0;
    }

    // Inputs
    memexport_gpu::SlotTable table;
    uint32_t slots[16];
    const uint32_t nslots = VertexFetchSlots(job.ucode.data(), uint32_t(job.ucode.size()), slots, 16);
    bool barrier = false;

    for (uint32_t i = 0; i < nslots; ++i)
    {
      const uint32_t slot = slots[i];

      if (slot >= memexport_gpu::kSlots || table.address[slot])
        continue;

      const uint32_t phys = job.fetch[2 * slot] & 0x1FFFFFFCu;
      const uint64_t end = std::min<uint64_t>(uint64_t(phys) + (job.fetch[2 * slot + 1] & 0x03FFFFFCu), 0x20000000u);
      const uint32_t size = uint32_t(end > phys ? end - phys : 0);

      if (!size)
        continue;

      if (size > (8u << 20) || !GuestPhysicalReadable(phys, size))
      {
        ++c.frame_refused;
        return 0;
      }

      table.address[slot] = gfx_->ShaderAddress(GpuInputAddress(phys, size, &barrier, "a memexport's input buffer"));
      table.begin[slot] = phys;
      table.size[slot] = size;

      if (!table.address[slot])
      {
        ++c.frame_refused;
        return 0;
      }
    }

    const std::vector<uint32_t> params = memexport_gpu::BuildParams(kernel.program, job.constants.data(), job.bools, job.loops, job.fetch, table, job.indices.data(), uint32_t(job.indices.size()), out_begin, out_size);
    const Upload pu = Allocate(params.size() * 4, 16);
    const Upload out = AllocateGpuOutput(out_size); // Shared cached memory for CPU readback
    const Upload st = AllocateGpuOutput(64);

    if (!pu.cpu || !out.cpu || !st.cpu)
    {
      ++c.frame_refused;
      return 0;
    }

    std::memcpy(pu.cpu, params.data(), params.size() * 4);
    std::memcpy(out.cpu, physical_membase_ + out_begin, out_size);
    std::memset(st.cpu, 0, 64);

    // Buffer 1 is unused; slots carry their own addresses.
    const gfx::GpuAddress buffers[4] = {pu.gpu, pu.gpu, out.gpu, st.gpu};
    upload_list_->Dispatch(pso, buffers, 4, uint32_t(job.indices.size()), barrier);
    ++gpu_frame_dispatches_;
    ++c.frame_dispatches;
    c.frame_vertices += job.indices.size();
    c.frame_staged += params.size() * 4 + out_size;

    if (writeback)
    {
      // Track draw-time free serial to avoid overwriting freed heap links.
      gpu_writebacks_[frame_res_].push_back({out_begin, out_size, out.cpu, draw_free_serial_});
      c.writeback_bytes += out_size;
    }

    if (shared && shared->verify)
    {
      auto r = std::make_shared<GpuFrameRun>();
      r->job = shared;
      r->ticket = ticket;
      r->output = out.cpu;
      r->counters = reinterpret_cast<const uint32_t *>(st.cpu);
      r->size = out_size;
      r->endian = endian;
      r->count = uint32_t(job.indices.size());
      r->vs_hash = vs_hash;
      r->specialised = specialised;
      gpu_frame_runs_[frame_res_].push_back(r);
    }

    c.frame_stage_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    return out.gpu;
  }

  // Check sampled runs after the slot fence completes, before memory reuse.
  void Renderer::CheckGpuFrameRuns(uint32_t slot)
  {
    CheckGpuProbe(slot);

    // Write GPU-only results back to guest memory in dispatch order.
    if (!gpu_writebacks_[slot].empty())
    {
      for (const GpuWriteback &w : gpu_writebacks_[slot])
      {
        if (!GuestPhysicalReadable(w.begin, w.size))
        {
          if (gpu_check_)
            ++gpu_check_->writebacks_gone;

          continue;
        }

        // Skip freed memory that may have been reused.
        if (sst::heap::FreedSince(w.free_serial, w.begin, w.size))
        {
          static int s_logged = 0;

          if (s_logged++ < 16)
            REXLOG_WARN("[sst-native] memexport GPU writeback into {:08X}-{:08X} skipped: the game freed that memory since the run", w.begin, w.begin + w.size);

          if (gpu_check_)
            ++gpu_check_->writebacks_gone;

          continue;
        }

        std::memcpy(const_cast<uint8_t *>(physical_membase_) + w.begin, w.data, w.size); // Match CPU memexport writes
        write_watch::Touch(w.begin, w.size);

        if (gpu_check_)
          ++gpu_check_->writebacks;
      }

      gpu_writebacks_[slot].clear();
    }

    gpu_out_page_[slot] = gpu_out_offset_[slot] = 0;

    if (auto dc = gpu_decode_checks_.find(slot); dc != gpu_decode_checks_.end() && gpu_check_)
    {
      GpuMemexportCheck &c = *gpu_check_;

      for (const GpuDecodeSample &x : dc->second)
      {
        memexport_gpu::Comparison cmp;
        memexport_gpu::Compare(x.cpu, x.gpu, x.size, 0, &cmp);
        ++c.decode_checked;
        c.decode_words += cmp.words;
        c.decode_exact += cmp.exact;
        c.decode_close += cmp.close;
        c.decode_different += cmp.mismatched;
        c.MarkWrong(cmp, std::format("a vertex decode for VS {:016X}", x.vs));

        if (cmp.mismatched && c.decode_first_difference.empty())
          c.decode_first_difference = std::format("VS {:016X}: {} words differ, first word {} (vertex input {} of a vertex, component {}): CPU {} GPU {}", x.vs, cmp.mismatched, cmp.first_word, cmp.first_word / 4, cmp.first_word % 4, cmp.first_cpu, cmp.first_gpu);
      }

      dc->second.clear();
    }

    auto it = gpu_frame_runs_.find(slot);

    if (it == gpu_frame_runs_.end() || it->second.empty() || !gpu_check_)
      return;

    GpuMemexportCheck &c = *gpu_check_;

    for (const std::shared_ptr<void> &p : it->second)
    {
      const GpuFrameRun &r = *static_cast<const GpuFrameRun *>(p.get());

      if (r.ticket && (!memexport_ || memexport_->finished() < r.ticket))
      {
        ++c.frame_unfinished;
        continue;
      }

      const MemexportJob &job = *r.job;

      if (job.skipped || !job.ok)
      {
        ++c.frame_cpu_skipped;
        continue;
      }

      if (!job.verify_ready || job.verify_after.size() != r.size)
      {
        ++c.frame_unfinished;
        continue;
      }

      std::lock_guard lock(c.mutex);
      ++c.sampled;
      CompareGpuRun(c, job, r.output, r.counters, r.vs_hash, r.endian, r.count, r.specialised, 0.0);
    }

    it->second.clear();
  }

  gfx::GpuAddress Renderer::GpuDecodeVertices(DrawContext &d, uint32_t host_stride, bool *check)
  {
    *check = false;
    gpu_decode_pending_ = nullptr;

    if (sst::cvars::gpu_memexport.Get() != "frame" || !upload_open_ || !upload_list_ || !GpuComputeAvailable())
      return 0;

    if (!gpu_check_)
      gpu_check_ = std::make_shared<GpuMemexportCheck>();

    GpuMemexportCheck &c = *gpu_check_;
    const auto t0 = std::chrono::steady_clock::now();
    void *pso = gfx_->ComputeKernel(&memexport_gpu::VertexDecodeSource(KernelLanguage(gfx_->kernel_language())), "sst_vdecode");

    if (!pso)
    {
      ++c.decode_not_ready;
      return 0;
    }

    const uint32_t first = d.first_vertex, count = d.vertex_count;

    if (!count || d.host_elements.empty() || d.host_elements.size() > 16 || !d.fetch_stream_count || d.fetch_stream_count > kMaxStreams || host_stride != 16 * d.host_elements.size())
    {
      ++c.decode_refused;
      return 0;
    }

    memexport_gpu::VdElement elements[16];
    uint32_t ne = 0;

    for (const DrawContext::HostElement &h : d.host_elements)
    {
      if (h.stream < 0 || uint32_t(h.stream) >= d.fetch_stream_count)
      {
        ++c.decode_refused;
        return 0;
      }

      memexport_gpu::VdElement &x = elements[ne++];
      x.stream = uint32_t(h.stream);
      x.format = h.fetch.format;
      x.offset = h.fetch.offset;
      x.exp_adjust = h.fetch.exp_adjust;
      x.is_signed = h.fetch.is_signed;
      x.normalized = h.fetch.normalized;
      x.no_zero = h.fetch.no_zero;
      x.as_uint = h.fetch.out == FetchElement::Out::kUint;

      for (int k = 0; k < 4; ++k)
        x.sel[k] = h.fetch.sel[k];
    }

    // Use latest GPU morph output or cached/staged inputs; CPU-written morphs require CPU decoding.
    memexport_gpu::VdStream streams[kMaxStreams];
    bool reference_stale = false; // Skip comparison when CPU guest data is stale

    for (uint32_t i = 0; i < d.fetch_stream_count; ++i)
    {
      const DrawContext::ResolvedStream &rs = d.resolved[i];
      const uint32_t stride = d.fetch_streams[i].stride;
      const uint64_t read_begin = uint64_t(rs.phys) + uint64_t(first) * stride, read_end = read_begin + uint64_t(count) * stride;

      if (!rs.phys || !stride || rs.src != physical_membase_ + rs.phys || read_end > uint64_t(rs.phys) + rs.size || read_end > 0x20000000u)
      {
        ++c.decode_refused;
        return 0;
      }

      bool morph = false;

      for (const auto &[mb, me] : memexport_written_)
        morph |= read_begin < me && read_end > mb;

      if (morph)
      {
        const GpuMorphOutput *latest = nullptr;

        for (auto o = gpu_outputs_.rbegin(); o != gpu_outputs_.rend() && !latest; ++o)
          if (read_begin < uint64_t(o->begin) + o->size && read_end > o->begin)
            latest = &*o;

        if (!latest || !latest->gpu || read_begin < latest->begin || read_end > uint64_t(latest->begin) + latest->size)
        {
          if (latest && latest->gpu_only)
            NoteMorphPartialRead(read_begin, read_end);

          ++c.decode_not_gpu;
          return 0;
        }

        streams[i] = {gfx_->ShaderAddress(latest->gpu + (read_begin - latest->begin)), stride, rs.endian};

        if (!streams[i].address)
        {
          ++c.decode_refused;
          return 0;
        }

        reference_stale |= latest->gpu_only;
      }
      else
      {
        bool unused = false;
        streams[i] = {gfx_->ShaderAddress(GpuInputAddress(uint32_t(read_begin), uint32_t(read_end - read_begin), &unused, "a morph draw's other stream")), stride, rs.endian};
        reference_stale |= d.morph_prev_gpu; // Previous GPU output may not be written back yet

        if (!streams[i].address)
        {
          ++c.decode_refused;
          return 0;
        }
      }
    }

    const std::vector<uint32_t> params = memexport_gpu::BuildVertexDecodeParams(count, streams, d.fetch_stream_count, elements, ne);
    const Upload pu = Allocate(params.size() * 4, 16);
    // D3D12 compute requires GPU output memory, not upload memory.
    const Upload out = gfx_->backend() == gfx::Backend::kD3D12 ? AllocateGpuOutput(size_t(count) * host_stride) : Allocate(size_t(count) * host_stride, 16);

    if (!pu.cpu || !out.cpu)
    {
      ++c.decode_refused;
      return 0;
    }

    std::memcpy(pu.cpu, params.data(), params.size() * 4);

    // Queue for GpuFlushDecodes after all memexports.
    gpu_decodes_.push_back({pso, pu.gpu, out.gpu, count});
    ++gpu_frame_dispatches_;
    ++c.decode_draws;
    c.decode_vertices += count;
    c.decode_staged += params.size() * 4;

    // Sample first draw per shader, then once per second (8/s overall).
    const uint64_t vs = d.vs_entry ? d.vs_entry->hash : 0;
    const auto now = std::chrono::steady_clock::now();
    auto last = gpu_decode_check_last_.find(vs);

    // Compare only with current CPU memexport output.
    if (reference_stale)
      ++c.decode_unchecked;
    else if ((last == gpu_decode_check_last_.end() || now - last->second >= std::chrono::seconds(1)) && now - gpu_decode_check_any_ >= std::chrono::milliseconds(125))
    {
      gpu_decode_check_last_[vs] = gpu_decode_check_any_ = now;
      gpu_decode_pending_ = out.cpu;
      gpu_decode_pending_vs_ = vs;
      *check = true;
    }

    c.decode_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    return out.gpu;
  }

  // Decode after all memexports; one barrier covers their output dependencies.
  void Renderer::GpuFlushDecodes()
  {
    for (size_t i = 0; i < gpu_decodes_.size(); ++i)
    {
      const GpuDecode &g = gpu_decodes_[i];
      const gfx::GpuAddress buffers[2] = {g.params, g.output};
      upload_list_->Dispatch(g.kernel, buffers, 2, g.count, i == 0);
    }

    gpu_decodes_.clear();
  }

  void Renderer::GpuDecodeCheck(const uint8_t *cpu, uint32_t size)
  {
    if (gpu_decode_pending_ && cpu)
      gpu_decode_checks_[frame_res_].push_back({cpu, gpu_decode_pending_, size, gpu_decode_pending_vs_});

    gpu_decode_pending_ = nullptr;
  }

  std::string Renderer::GpuMemexportCheckText()
  {
    if (!gpu_check_)
      return {};

    GpuMemexportCheck &c = *gpu_check_;
    std::lock_guard lock(c.mutex);

    if (!c.sampled && !c.runs && !c.failed && !c.frame_dispatches && !c.frame_not_ready && !c.frame_refused && !c.decode_draws && !c.decode_not_gpu)
      return {};

    std::string shaders;

    for (const auto &[hash, sh] : c.by_shader)
      shaders += std::format("; {:016X} ({} kernel) x{}, {:.1f} vertices a run, GPU {:.3f} ms vs CPU {:.3f} ms a run", hash, sh.specialised ? "own" : "generic", sh.runs, double(sh.vertices) / double(std::max<uint64_t>(1, sh.runs)), sh.gpu_ms / double(std::max<uint64_t>(1, sh.runs)), sh.cpu_ms / double(std::max<uint64_t>(1, sh.runs)));

    std::string out = std::format("{} runs sampled, {} compared ({} vertices), {} not started (kernel compiling / failed / app in background), {} failed on the GPU{}; "
                                  "{} words: {} identical, {} within 1e-4, {} DIFFERENT (largest difference {:.3g}, relative {:.3g}); counters differ in {} runs; "
                                  "{} exports outside the compared range, {} in formats the kernel doesn't write; GPU {:.3f} ms vs CPU {:.3f} ms per run",
                                  c.sampled, c.runs, c.vertices, c.not_started, c.failed, c.last_error.empty() ? "" : " (" + c.last_error + ")", c.words, c.exact, c.close, c.mismatched, c.max_abs, c.max_rel, c.counters_differ, c.outside_window, c.unsupported, c.runs ? c.gpu_ms / double(c.runs) : 0.0, c.runs ? c.cpu_ms / double(c.runs) : 0.0);

    if (!c.first_mismatch.empty())
      out += "; first difference: " + c.first_mismatch;

    out += shaders; // Per-shader statistics

    if (c.frame_dispatches || c.frame_not_ready || c.frame_refused)
      out += std::format("; in the frame: {} runs dispatched ({} vertices, {:.1f} MB staged in {:.1f} ms of the render thread), {} not yet (kernel compiling), {} refused; compared after "
                         "the frame: CPU run skipped / failed {}, not finished {}",
                         c.frame_dispatches, c.frame_vertices, double(c.frame_staged) / (1 << 20), c.frame_stage_ms, c.frame_not_ready, c.frame_refused, c.frame_cpu_skipped, c.frame_unfinished);

    c.frame_dispatches = c.frame_vertices = c.frame_staged = c.frame_not_ready = c.frame_refused = c.frame_cpu_skipped = c.frame_unfinished = 0;
    c.frame_stage_ms = 0;

    if (c.static_hits || c.static_copies || c.static_dynamic || c.inputs_aliased || c.inputs_partial || c.inputs_prev_frame)
      out += std::format("; inputs kept on the GPU: {} reused, {} copied ({:.1f} MB), {} staged as they keep changing, {} staged with the cache full; another run's output this frame: {} read "
                         "on the GPU, {} only partly (staged); last frame's morph output read: {}",
                         c.static_hits, c.static_copies, double(c.static_copy_bytes) / (1 << 20), c.static_dynamic, c.static_full, c.inputs_aliased, c.inputs_partial, c.inputs_prev_frame);

    c.static_hits = c.static_copies = c.static_dynamic = c.static_full = c.inputs_aliased = c.inputs_partial = c.inputs_prev_frame = c.static_copy_bytes = 0;

    if (c.writebacks || c.writebacks_gone)
      out += std::format("; GPU-only output written back into guest memory: {} runs ({:.1f} MB), {} no longer mapped", c.writebacks, double(c.writeback_bytes) / (1 << 20), c.writebacks_gone);

    c.writebacks = c.writebacks_gone = c.writeback_bytes = 0;

    if (c.decode_draws || c.decode_not_gpu || c.decode_refused || c.decode_not_ready)
    {
      out += std::format("; morph-output draws decoded on the GPU: {} ({} vertices, {:.1f} MB staged, {:.1f} ms of the render thread), on the CPU: {} (latest write not the GPU's), {} "
                         "(refused), {} (kernel compiling); {} draws compared ({} not comparable: GPU-only morph output): {} words, {} identical, {} within 1e-4, {} DIFFERENT",
                         c.decode_draws, c.decode_vertices, double(c.decode_staged) / (1 << 20), c.decode_ms, c.decode_not_gpu, c.decode_refused, c.decode_not_ready, c.decode_checked, c.decode_unchecked, c.decode_words, c.decode_exact, c.decode_close, c.decode_different);

      if (!c.decode_first_difference.empty())
        out += "; first decode difference: " + c.decode_first_difference;
    }

    c.decode_draws = c.decode_vertices = c.decode_staged = c.decode_not_ready = c.decode_refused = c.decode_not_gpu = 0;
    c.decode_unchecked = 0;
    c.decode_checked = c.decode_words = c.decode_exact = c.decode_close = c.decode_different = 0;
    c.decode_ms = 0;
    c.decode_first_difference.clear();

    c.sampled = c.not_started = c.failed = c.runs = c.vertices = c.words = c.exact = c.close = c.mismatched = c.counters_differ = c.outside_window = c.unsupported = 0;
    c.max_abs = c.max_rel = c.gpu_ms = c.cpu_ms = 0;
    c.first_mismatch.clear();
    c.last_error.clear();
    c.by_shader.clear();
    return out;
  }
}
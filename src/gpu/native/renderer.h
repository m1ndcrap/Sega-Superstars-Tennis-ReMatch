// Native renderer: frame recording and draw submission (through the gfx backend)

#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <condition_variable>
#include <mutex>
#include <string>
#include <map>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "gpu/native/front_cache.h"
#include "gpu/native/gfx/gfx.h"
#include "gpu/native/memexport.h"
#include "gpu/native/model_lod.h"
#include "gpu/native/texture_cache.h"

#include "platform/cycle_counter.h"

namespace sst::native
{
  class ShaderCache;
  struct PipelineJob;
  class ParallelPool;
  struct ShaderVariant;
  struct ShaderEntry;

  constexpr uint32_t kMaxStreams = 16;

  // Host pixels per guest pixel, per axis. The picture's targets get the display's shape (ultrawide stays sharp instead of stretching 16:9); the shadow map stays square
  struct Scale2
  {
    float x = 1, y = 1;
    bool operator==(const Scale2 &) const = default;
  };

  struct DrawCall
  {
    uint32_t device = 0;
    uint32_t prim = 0; // xenos::PrimitiveType
    bool indexed = false;
    uint32_t base_vertex = 0; // indexed: added to each index (VGT_INDX_OFFSET)
    uint32_t start = 0;       // first index (indexed) or first vertex
    uint32_t count = 0;       // index or vertex count
    uint32_t up_data = 0;     // DrawVerticesUP: guest address of stream 0 data
    uint32_t up_stride = 0;
    bool immediate = false; // BeginVertices/EndVertices (game's immediate-mode helpers)
    // sst::heap::FreeSerial() when the game issued it: later guest-memory writes for this draw (memexport output) are skipped where the game freed that memory since
    uint32_t free_serial = 0;
  };

  struct ResolveCall
  {
    uint32_t device = 0, flags = 0;
    uint32_t src_rect = 0;    // guest D3DRECT* (x1, y1, x2, y2) or 0
    uint32_t dst_texture = 0; // guest texture object (fetch constant at +0x1C)
    uint32_t dst_point = 0;   // guest D3DPOINT* or 0
    uint32_t level = 0, slice = 0;
    uint32_t clear_color = 0; // guest D3DVECTOR4* or 0
    float clear_z = 0;
  };

  // A snapshot of guest memory [begin, end) that GuestPtr / be32 read instead of live memory on the calling thread (render thread: what the hook saw)
  struct GuestOverlay
  {
    uint32_t begin = 0, end = 0;
    const uint8_t *data = nullptr;
  };

  void SetGuestOverlays(const GuestOverlay *overlays, uint32_t count);

  class Renderer
  {
  public:
    static constexpr uint32_t kSlots = 3;
    // Output textures: the last one shown, frames waiting to be shown, the one being rendered
    static constexpr uint32_t kOutputs = 5;
    Renderer();
    ~Renderer();

    // physical_membase: host address of guest physical memory (fetch constants hold physical addresses)
    bool Initialize(std::unique_ptr<gfx::Device> device, ShaderCache *shaders, const uint8_t *physical_membase, uint32_t width, uint32_t height);
    void Shutdown();

    // render thread
    void Clear(const uint8_t *base, uint32_t device, uint32_t flags, uint32_t color, float z, uint32_t stencil);
    void Draw(const uint8_t *base, const DrawCall &call);
    void EndFrame(); // Swap

    // The render thread: EndFrame leaves the wait for the GPU's previous frame to it, for after the game has been let go
    void DeferWait() { wait_deferred_ = true; }
    bool WaitsAfter() const;
    void WaitPreviousFrame();

    // For late_frames.h: the last frame's
    double last_gpu_wait_ms() const { return last_gpu_wait_ms_; }
    double last_gpu_frame_ms() const { return last_gpu_frame_ms_; }
    double morph_wait_ms() const { return stats_.memexport_wait_ms; }
    uint64_t draws() const { return stats_.draws; }

    // Game-thread copies of volatile texture data for this frame (native.cpp): physical [begin, end). Dropped at EndFrame
    void AddTextureSnapshot(uint32_t begin, uint32_t end, const uint8_t *data);

    // This draw's texture at physical page `base_page` wasn't copied: the game thread found it unchanged since its last copy (hash)
    void AddTextureUnchanged(uint32_t base_page, uint64_t hash);

    // Game-thread copies of the next draw's small vertex buffers (whole, physical [begin, end)): the game rewrites UI quads between draws. Set before Draw, cleared by it
    struct GuestCopy
    {
      uint32_t begin, end;
      const uint8_t *data;
    };

    void SetDrawVertexCopies(const GuestCopy *copies, uint32_t count)
    {
      draw_vertex_copies_ = copies;
      draw_vertex_copy_count_ = count;
    }
    void Resolve(const uint8_t *base, const ResolveCall &call);

    // Render-target trace (--sst_native_rt_trace / F10): one frame's passes, clears, resolves and other events, logged at the frame's end
    void TraceEvent(const uint8_t *base, uint32_t device, const std::string &what);
    void LogStats(uint64_t frame);

    // Render thread: the game created this shader
    void PrepareShader(ShaderEntry *entry);
    uint64_t frames() const { return submitted_; }

    // Commands run on a separate render thread (perf log wording only)
    void SetThreaded(bool threaded) { threaded_ = threaded; }

    // sst graphics driver (command-processor thread)
    gfx::Texture *Acquire(uint32_t *slot, uint32_t *width, uint32_t *height);
    void Release(uint32_t slot);

    // The DXGI format of the texture Acquire gave for this slot (it stays while the slot is held)
    uint32_t OutputFormat(uint32_t slot) const { return slot < kOutputs ? output_format_[slot] : 0; }

    // Loading hold (game thread, after each Swap): a loading / arrival frame missing compiling pipelines isn't shown and the game waits here (up to sst_native_loading_hold_s): a longer load instead of missing materials
    void HoldForPipelines();

    gfx::Device *device() const { return gfx_.get(); }

  private:
    struct UploadPage
    {
      gfx::BufferRef buffer;
      uint8_t *cpu = nullptr;
      gfx::GpuAddress gpu = 0;
      size_t size = 0;
    };

    struct FrameResources
    {
      uint64_t fence_value = 0;
      std::vector<UploadPage> pages;
      size_t page = 0, offset = 0;
      bool alloc_failed = false; // a new upload page couldn't be made this frame (not retried until the next frame)
      uint32_t idle_frames = 0;  // frames in a row that left pages unused (freed after a while, so a match start's burst doesn't keep them)
    };

    struct Upload
    {
      uint8_t *cpu = nullptr;
      gfx::GpuAddress gpu = 0;
      gfx::Buffer *buffer = nullptr;
      uint64_t offset = 0;
    };

    // Profiling: time on the render thread by phase (TSC ticks per logging period), frame pacing and GPU time per frame
  public:
    enum Phase : uint32_t
    {
      kPhOther,
      kPhMemexport,
      kPhShaders,
      kPhInputs,
      kPhIndices,
      kPhPipeline,
      kPhVertices,
      kPhConstants,
      kPhTextures,
      kPhUiFit,
      kPhRecord,
      kPhClear,
      kPhSubmit,
      kPhFenceWait,
      kPhCount
    };

    struct Profile
    {
      uint64_t ticks[kPhCount] = {};
      uint64_t period_tsc = 0;
      std::chrono::steady_clock::time_point period_start{}, last_frame{};
      double frame_ms_sum = 0, frame_ms_max = 0, gpu_ms_sum = 0, gpu_ms_max = 0;
      uint32_t frames = 0, over_60 = 0, over_30 = 0, gpu_frames = 0, over_20 = 0;
    };

    static uint64_t Tick() { return sst::CycleCount(); }

    // Attributes elapsed time to one phase at a time; the rest goes to the last
    struct PhaseClock
    {
      PhaseClock(Profile &p, Phase ph) : prof(p), phase(ph), start(Tick()) {}
      ~PhaseClock() { prof.ticks[phase] += Tick() - start; }
      void Switch(Phase next)
      {
        const uint64_t now = Tick();
        prof.ticks[phase] += now - start;
        phase = next;
        start = now;
      }

      Profile &prof;
      Phase phase;
      uint64_t start;
    };

  private:
    Profile prof_;
    bool threaded_ = false;

    struct FrameSnapshot
    {
      uint64_t ticks[kPhCount] = {};
      uint64_t draws = 0, memexport_run = 0, memexport_waits = 0, pipelines_created = 0;
      double memexport_wait_ms = 0, pipeline_ms = 0;
      uint64_t tex_created = 0, tex_uploads = 0, tex_upload_bytes = 0, tex_hashed_bytes = 0;
      double tex_upload_ms = 0, tex_hash_ms = 0;
    };

    FrameSnapshot frame_prev_;
    double ms_per_tick_ = 0; // TSC calibration from the last profile period (0 until the first one)
    uint32_t slow_frames_logged_ = 0;
    FrameSnapshot TakeFrameSnapshot() const;
    void CheckSlowFrame(uint64_t frame);

    // Device-removed diagnostics: each draw op of the last frames (frame number, labels in draw-op order), per frame slot
    struct DrawLabels
    {
      uint64_t frame = 0;
      std::vector<std::pair<uint64_t, uint64_t>> draws; // vs, ps hash (0, n: internal draw n)
    };

    DrawLabels draw_labels_[8]; // by frame number (more than the frames in flight: the dump runs a few frames later)
    void NoteDraw(uint64_t vs, uint64_t ps);

  public:
    std::string DrawLabel(uint64_t frame, uint32_t draw) const;

  private:
    const GuestCopy *draw_vertex_copies_ = nullptr;
    uint32_t draw_vertex_copy_count_ = 0;
    gfx::TimestampPoolRef timestamps_;

    // GPU time per render-target pass (perf line "GPU by pass"): a timestamp at each target switch, labelled with the target
    static constexpr uint32_t kPassMarks = 512;

    struct PassMark
    {
      uint32_t rt;   // guest surface object (0: frame start / present)
      uint16_t w, h; // host size
      uint8_t kind;  // 0 other, 1 3D scene, 2 shadow map, 3 frame start, 4 present
    };

    gfx::TimestampPoolRef pass_ts_;
    gfx::BufferRef pass_readback_;
    std::array<std::vector<PassMark>, kSlots> pass_marks_;
    uint64_t pass_pair_ = 0;

    struct PassCost
    {
      double ms = 0;
      uint64_t passes = 0;
    };

    std::unordered_map<uint64_t, PassCost> pass_costs_;

    // Diagnostics: the 3D scene's draws of a sampled frame timed one by one, and their pixels past the depth test counted; grouped by pixel shader, model file and state for the log
    struct DrawMark
    {
      uint32_t mark;   // its timestamp: pass_marks_ index
      uint32_t sample; // its pixel count (~0: none)
      uint64_t ps = 0;
      uint32_t model = 0; // ModelFileId
      uint8_t state = 0;  // 1 blended, 2 alpha-tested, 4 writes depth, 8 skinned, 16 no depth test
      uint32_t triangles = 0;
    };

    struct DrawCost
    {
      double ms = 0, order = 0;
      uint64_t draws = 0, pixels = 0, triangles = 0;
    };

    static constexpr uint32_t kDrawMarkLimit = kPassMarks - 32;
    gfx::TimestampPoolRef draw_samples_;
    gfx::BufferRef draw_samples_readback_;
    std::array<std::vector<DrawMark>, kSlots> draw_marks_;
    std::array<uint32_t, kSlots> draw_samples_used_{};
    std::array<uint32_t, kSlots> draw_pixels_{}; // the scene target's size in pixels
    std::map<std::tuple<uint64_t, uint32_t, uint8_t>, DrawCost> draw_costs_;
    uint64_t draw_cost_frames_ = 0, draw_screen_pixels_ = 0;
    std::unordered_map<uint64_t, std::array<float, 96>> draw_constants_; // by pixel shader: the constants of a sampled draw (lights, fog: which of them do nothing)
    std::unordered_set<uint64_t> draw_constants_logged_;
    bool draw_sample_frame_ = false;
    void ReadDrawCosts(uint32_t slot, const uint64_t *times);
    void LogDrawCosts();
    uint64_t pass_frames_ = 0;
    void MarkPass(uint32_t rt, uint32_t w, uint32_t h, uint8_t kind);
    gfx::BufferRef timestamp_readback_;
    uint64_t timestamp_frequency_ = 0;
    std::array<bool, kSlots> timestamp_pending_{};
    void CreateTimestampQueries();
    void ReadGpuTime(uint32_t slot);
    void LogProfile();

    // Constant files uploaded this frame, by content (XXH3 of the guest bytes)
    std::unordered_map<uint64_t, gfx::GpuAddress> constant_cache_;

    // Uploads the first `bytes` of a stage's constant file (the registers its shader reads; 4096 = all)
    gfx::GpuAddress UploadConstants(const uint8_t *guest, uint32_t bytes = 4096);

    // Bytes of the constant file a shader reads: up to its highest register, or everything with relative addressing. Cached per entry
    uint32_t ConstantBytes(const ShaderEntry *entry);

    // Float constant chunks the shader reads (bit i = c[16i .. 16i+15]; all 16 if unknown or relatively addressed), for the game thread
    uint32_t ConstantChunkMask(const ShaderEntry *entry);

    // ConstantUse keys already published with this mask (saves a global lock per draw)
    std::unordered_map<uint64_t, uint32_t> constant_use_published_;
    void PublishConstantUse(uint64_t key, uint32_t mask);

    // Geometry cache: decoded vertex / converted index data in one video memory pool (bump allocated; when full, everything is re-stored on next use)
    struct GeoEntry
    {
      uint64_t hash = 0; // XXH3 of the guest source data last stored
      uint64_t offset = 0, generation = 0;
      uint32_t size = 0;               // bytes stored (0 = nothing yet)
      uint32_t changes = 0;            // times the source data changed
      uint32_t vmin = 0, vmax = 0;     // index entries: referenced vertex range
      bool dynamic = false;            // changes too often to cache
      uint32_t stable = 0;             // consecutive checks with unchanged data
      uint64_t checked_frame = 0;      // frame of the last hash check
      uint32_t stamp = 0;              // write-watch stamp of the guest source taken before the last unchanged hash check
      bool armed = false;              // its pages are watched and `stamp` is valid
      bool no_watch = false;           // its pages are written often while the data stays the same: hashed every frame instead
      uint8_t false_alarms = 0;        // stamp changed, data didn't
      uint64_t verified_frame = 0;     // frame of the last hash check that found the data unchanged
      uint64_t pending_frame = ~0ull;  // stored this frame: the copy into the pool runs at the frame's end (FlushGeoCopies)...
      gfx::GpuAddress pending_gpu = 0; // ...so until then draws read the frame's upload it came from
    };
    struct GeoCopy
    {
      uint64_t dst_offset = 0;
      gfx::Buffer *src = nullptr;
      uint64_t src_offset = 0;
      uint32_t size = 0;
    };
    std::vector<GeoCopy> geo_copies_;
    static constexpr size_t kMaxGeoCopies = 512;
    void FlushGeoCopies();

    // Within a frame, an entry unchanged over several checks and already checked is trusted (static meshes draw several times a frame); otherwise checked once per frame unless the write watch vouches for it
    bool GeoTrusted(const GeoEntry &e) const { return e.changes == 0 && e.stable >= 4 && e.size && e.generation == geo_generation_ && e.checked_frame == submitted_; }

    void GeoChecked(GeoEntry &e, bool unchanged)
    {
      e.stable = unchanged ? e.stable + 1 : 0;
      e.checked_frame = submitted_;
    }

    // Across frames: an entry whose pages weren't written since its last check (write watch) is trusted for up to kGeoReverifyFrames, then hashed again (a missed write turns cross-frame trust off)
    static constexpr uint64_t kGeoReverifyFrames = 60;
    bool GeoWatchUsable() const;
    bool GeoWatchTrusted(const GeoEntry &e, uint32_t stamp) const { return e.armed && !e.no_watch && e.changes == 0 && e.stable >= 4 && e.size && e.generation == geo_generation_ && e.stamp == stamp && submitted_ - e.verified_frame < kGeoReverifyFrames; }
    void GeoWatchVerified(GeoEntry &e, uint32_t stamp, bool watch);
    void GeoWatchChanged(GeoEntry &e, uint32_t stamp, bool watch);
    bool geo_watch_off_ = false; // a write the watch missed was found: hash every frame again (this session)

    bool GeoCacheUsable();
    void GeoStore(GeoEntry &e, const Upload &src, uint32_t size);
    gfx::GpuAddress GeoAddress(const GeoEntry &e) const;
    gfx::BufferRef geo_pool_;
    uint64_t geo_pool_size_ = 0, geo_offset_ = 0, geo_generation_ = 1;
    D3D12_RESOURCE_STATES geo_state_ = D3D12_RESOURCE_STATE_COMMON;
    bool geo_failed_ = false;
    std::unordered_map<uint64_t, GeoEntry> geo_entries_;
    FrontCache<GeoEntry, 16384> geo_front_;

    GeoEntry &GeoFind(uint64_t key)
    {
      if (GeoEntry *e = geo_front_.Find(key))
        return *e;

      GeoEntry &e = geo_entries_[key];
      geo_front_.Put(key, &e);
      return e;
    }

    bool CreateDescriptorsAndPlaceholders();

    // The renderer's own shaders (renderer_shaders: blit_vs, blit_ps, ..., debug_ps; entry main, vs_6_0 / ps_6_0): compiled with DXC, or on iOS prebuilt (SST_PREBUILT_RENDERER_SPIRV)
    bool CompileRendererShader(const char *name, std::vector<uint8_t> &out);
    void CreateDebugPixelShader();
    Upload Allocate(size_t size, size_t alignment = 256);
    void BeginFrame();
    ShaderEntry *ResolveShader(const uint8_t *base, uint32_t object, bool vertex);
    ShaderEntry *ResolveShaderSlow(const uint8_t *base, uint32_t object, bool vertex, uint32_t vcopy, uint32_t vsize, uint32_t ucode_ptr);

    // Memory-export (morph) draws: run on the CPU, writing guest memory
    void RunMemexport(const uint8_t *base, const DrawCall &call, uint32_t vs_obj, const ShaderEntry *vs_entry);
    void RecordMemexportRanges(const uint8_t *base, uint32_t dev);

    // Background memexport jobs not yet collected (oldest first)
    struct PendingMemexport
    {
      uint64_t ticket = 0;
      std::shared_ptr<MemexportJob> job;
      uint64_t cache_key = 0, input_hash = 0, vs_hash = 0;
      uint32_t count = 0, literals = 0, stream_count = 0;
      bool indexed = false;
      uint32_t begin[4] = {}, size[4] = {}, format[4] = {}, endian[4] = {};
      uint64_t write_seq[4] = {}; // (its entries in memexport_writes_: undone when the run turns out skipped)
    };

    std::vector<PendingMemexport> pending_memexports_;
    void WaitMemexports(uint32_t begin, uint32_t end);
    void CollectMemexports(bool all);
    void FinishMemexport(const PendingMemexport &p);

    // --sst_gpu_memexport=verify (memexport_gpu.h): samples of the CPU runs repeated on the GPU and compared (renderer_memexport.cpp)
    struct GpuMemexportCheck;
    std::shared_ptr<GpuMemexportCheck> gpu_check_;                                       // Shared with the GPU completion handlers
    std::unordered_map<uint64_t, std::shared_ptr<void>> gpu_programs_;                   // memexport_gpu::Program by shader
    std::unordered_set<uint64_t> kernel_harvested_;                                      // On mobile devices, memexport shaders whose GPU kernels were asked for, so missing ones get saved for the bake
    void HarvestGpuKernels(uint64_t vs_hash, const std::vector<uint32_t> &ucode);        // On mobile devices, ask for its GPU kernels so missing ones are saved
    std::unordered_map<uint64_t, std::chrono::steady_clock::time_point> gpu_check_last_; // per shader: when last sampled
    std::chrono::steady_clock::time_point gpu_check_any_{};
    bool GpuComputeAvailable() const; // (the backend runs compute kernels and passed the probe: GPU memexport)

    // D3D12 / Vulkan: a probe kernel run once before any GPU memexport (memexport_gpu.h ProbeSource), checked when its slot comes round; GPU memexport waits for it to pass
    enum class GpuProbe : uint8_t
    {
      kNotRun,
      kRunning,
      kPassed,
      kFailed,
    };
    GpuProbe gpu_probe_ = GpuProbe::kNotRun;
    uint32_t gpu_probe_retries_ = 0; // Probe runs whose output was never written
    uint32_t gpu_probe_slot_ = 0;
    const uint32_t *gpu_probe_out_ = nullptr;
    std::vector<uint32_t> gpu_probe_params_;
    void RunGpuProbe();
    void CheckGpuProbe(uint32_t slot);
    bool WantGpuMemexportCheck(uint64_t vs_hash);
    std::shared_ptr<void> GpuKernelFor(uint64_t vs_hash, const std::vector<uint32_t> &ucode); // (GpuShaderKernel)
    static void CompareGpuRun(GpuMemexportCheck &into, const MemexportJob &run, const uint8_t *output, const uint32_t *counters, uint64_t vs_hash, uint32_t endian, uint32_t count, bool specialised,
                              double gpu_ms);

    // --sst_gpu_memexport=frame: every run is also dispatched on the GPU in the frame's pre-pass (staged in upload memory); sampled ones are compared with the CPU's when the slot comes round again
    gfx::GpuAddress StartGpuFrameRun(const MemexportJob &job, const std::shared_ptr<MemexportJob> &shared, uint64_t ticket, uint64_t vs_hash, uint32_t out_begin, uint32_t out_size, uint32_t endian, bool writeback);
    void CheckGpuFrameRuns(uint32_t slot);

    // Where the GPU reads guest memory from (renderer_gpu_memexport.cpp)
    gfx::GpuAddress GpuInputAddress(uint32_t begin, uint32_t size, bool *barrier, const char *who);
    gfx::GpuAddress GpuStaticInput(uint32_t phys, uint32_t size, const uint8_t *src, const char *who);
    uint32_t gpu_static_dynamic_logged_ = 0;
    gfx::GpuAddress StageGpuInput(uint32_t begin, uint32_t size);
    void RetireGpuStatic();
    struct GpuStatic
    {
      gfx::BufferRef buffer;
      uint32_t stamp = 0, changes = 0;
      bool dynamic = false;
      uint64_t copied_frame = 0, used_frame = 0;
    };
    std::unordered_map<uint64_t, GpuStatic> gpu_static_; // by physical begin << 32 | size
    std::vector<std::pair<uint64_t, gfx::BufferRef>> gpu_static_retired_;
    uint64_t gpu_static_bytes_ = 0;

    // The frame's vertex decodes, dispatched together at the end of the pre-pass
    struct GpuDecode
    {
      void *kernel = nullptr;
      gfx::GpuAddress params = 0, output = 0;
      uint32_t count = 0;
    };
    std::vector<GpuDecode> gpu_decodes_;
    void GpuFlushDecodes();

    // GPU memexport output: per frame slot, cheaply read-back shared pages and the GPU-only runs, written back into guest memory once their frame is done (guest-memory readers see it a few frames late)
    struct GpuOutPage
    {
      gfx::BufferRef buffer;
      uint8_t *cpu = nullptr;
      gfx::GpuAddress gpu = 0;
      size_t size = 0;
    };
    std::vector<GpuOutPage> gpu_out_pages_[kSlots];
    size_t gpu_out_page_[kSlots] = {}, gpu_out_offset_[kSlots] = {};
    Upload AllocateGpuOutput(size_t size);
    struct GpuWriteback
    {
      uint32_t begin = 0, size = 0;
      const uint8_t *data = nullptr;
      uint32_t free_serial = 0; // the game heap's frees when it was queued: memory freed since isn't written (heap_frees.h)
    };
    std::vector<GpuWriteback> gpu_writebacks_[kSlots];

    // GPU vertex decoding of morph-output draws in the frame's pre-pass; 0 when the draw can't (CPU decode runs). *check: a sampled draw, also decoded on the CPU for GpuDecodeCheck
    void GpuDecodeCheck(const uint8_t *cpu, uint32_t size);
    struct GpuMorphOutput
    {
      uint32_t begin = 0, size = 0;
      gfx::GpuAddress gpu = 0; // 0: this run wasn't on the GPU (the CPU's output, in guest memory, is the latest)
      bool gpu_only = false;   // the CPU didn't run it: guest memory has older output (written back later)
    };
    std::vector<GpuMorphOutput> gpu_outputs_; // this frame's memexport runs, in order
    // Last frame's output pages, kept untouched this frame: a draw reading last frame's morph output (replays) reads it here exactly instead of from stale guest memory
    std::vector<GpuMorphOutput> gpu_outputs_prev_;
    const GpuMorphOutput *PrevGpuOutput(uint64_t begin, uint64_t end) const; // (the latest of last frame's runs writing into [begin, end))
    std::unordered_map<uint64_t, std::chrono::steady_clock::time_point> gpu_decode_check_last_;
    std::chrono::steady_clock::time_point gpu_decode_check_any_{};
    const uint8_t *gpu_decode_pending_ = nullptr; // The sampled draw's GPU output, for GpuDecodeCheck
    uint64_t gpu_decode_pending_vs_ = 0;
    struct GpuDecodeSample
    {
      const uint8_t *cpu = nullptr, *gpu = nullptr; // (both in the frame's upload memory)
      uint32_t size = 0;
      uint64_t vs = 0;
    };
    std::unordered_map<uint32_t, std::vector<GpuDecodeSample>> gpu_decode_checks_;    // by frame slot
    std::unordered_map<uint32_t, std::vector<std::shared_ptr<void>>> gpu_frame_runs_; // by frame slot (GpuFrameRun)
    uint32_t gpu_frame_dispatches_ = 0;                                               // this frame's
    std::string GpuMemexportCheckText();                                              // this period's figures for the log, then reset ("" when off)
    const char *LoadVsState(const uint8_t *base, uint32_t dev, uint32_t vs_obj, const ShaderEntry *vs_entry, std::vector<uint32_t> &ucode, float *constants, uint32_t bools[8], uint32_t fetch[192], uint32_t loops[32], uint32_t *literals);
    bool ComputeFetchRecords(const uint8_t *base, const DrawCall &call, uint32_t vs_obj, const ShaderEntry *vs_entry, uint32_t first_vertex, uint32_t vertex_count);
    std::unordered_map<uint32_t, std::vector<int32_t>> fetch_records_;
    bool EnsureCaptureResources();
    void *GetSoPipeline(const ShaderVariant *vs, uint64_t layout_hash, const std::vector<gfx::InputElement> &layout); // ID3D12PipelineState (D3D12 only)
    void CaptureDraw(const uint8_t *base, const DrawCall &call, uint32_t vs_obj, const ShaderEntry *vs_entry, const ShaderVariant *vs, const std::vector<gfx::InputElement> &layout, uint64_t layout_hash, uint32_t first_vertex, uint32_t vertex_count, uint32_t stream0, bool reads_morph, float half_x, float half_y);
    void FinishCapture();
    void CheckMorphJumps(const ShaderEntry *vs_entry, const DrawCall &call, const std::vector<gfx::InputElement> &layout, const uint8_t *host, uint32_t host_inputs, uint32_t first_vertex, uint32_t vertex_count, uint32_t stream0);

    // Screen extent (NDC) of a small draw from its vertex shader run on the CPU (tells 2D UI from 3D, full-screen layers from elements). flat: every vertex has w = 1 (2D)
    struct DrawExtent
    {
      bool ok = false, flat = false;
      float x0 = 0, x1 = 0, y0 = 0, y1 = 0;
      uint32_t loose = 0; // Quads not touching the top or bottom edge (up to 16 quads)
    };

    DrawExtent MeasureDraw(const uint8_t *base, const DrawCall &call, uint32_t vs_obj, const ShaderEntry *vs_entry, uint32_t first_vertex, uint32_t vertex_count, uint64_t data_hash = 0);
    // UI fit measurements keyed by everything they depend on (shader, constants, fetch constants, vertex range and bytes): the same draw next frame isn't run on the CPU again
    std::unordered_map<uint64_t, DrawExtent> measure_cache_;
    // Per vertex shader and target: how its big draws measured (FitUi). kVerdictDraws projected ones and never a flat one: not measured again
    struct Verdict3d
    {
      uint32_t projected = 0, skipped = 0;
      bool flat_seen = false;
    };
    static constexpr uint32_t kVerdictDraws = 64;
    std::unordered_map<uint64_t, Verdict3d> ui_verdicts_;
    // Vertex decoding of big draws split across threads (renderer_vertices.cpp)
    bool pass_sample_frame_ = true; // (per-pass GPU timestamps this frame)
    std::unique_ptr<ParallelPool> decode_pool_;
    // Morph output decoded this frame (by layout, range and source) and memexport writes since: a later draw of the same vertices reuses the copy unless a memexport wrote there after
    struct MorphDecoded
    {
      gfx::GpuAddress gpu = 0;
      uint32_t size = 0;
      uint64_t seq = 0;
      uint32_t begin = 0, end = 0;
    };
    struct MemexportWrite
    {
      uint32_t begin = 0, end = 0;
      uint64_t seq = 0;
    };
    std::unordered_map<uint64_t, MorphDecoded> morph_decoded_;
    std::vector<MemexportWrite> memexport_writes_;
    uint64_t morph_frame_id_ = ~0ull, memexport_write_seq_ = 0;
#if defined(__aarch64__)
#if defined(__ANDROID__)
    static constexpr uint32_t kParallelDecodeMin = 3072; // The helpers may use the big cores: android_free_threads. ~75 ns a vertex, so from about 0.2 ms a draw
#else
    static constexpr uint32_t kParallelDecodeMin = 8192; // vertex_simd.h: waking other cores costs more than a small draw
#endif
#else
    static constexpr uint32_t kParallelDecodeMin = 1024;
#endif
    void *measure_hash_state_ = nullptr; // (xxhash.h's XXH3_state_t)
    void CheckVsPositions(const uint8_t *base, const DrawCall &call, uint32_t vs_obj, const ShaderEntry *vs_entry, uint32_t first_vertex, uint32_t vertex_count, uint32_t stream0, bool reads_morph, const float *host, uint32_t host_inputs);

    // View table slots. RTVs: the outputs, then render-target / resolve-texture slices. DSVs: the output depth buffer, then depth targets
    static uint32_t Rtv(uint32_t output) { return output; }
    static uint32_t RtRtv(uint32_t index) { return kOutputs + index; }
    static constexpr uint32_t kOutputDsv = 0;
    static uint32_t RtDsv(uint32_t index) { return 1 + index; }

    // Every guest render-target surface is a host texture at its logical size (the 640x736 tile surface drawn as one 1280x736); resolves copy into textures keyed by guest address; the last full-size resolve is shown
    struct HostRT
    {
      gfx::TextureRef resource;
      DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN; // RTV / DSV format
      uint32_t width = 0, height = 0;
      bool depth = false;
      uint32_t view = 0; // render-target / depth-target index (RtRtv / RtDsv)
      uint32_t srv = 0;  // shader-visible SRV slot (resolve source)
      D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
      uint32_t guest_format = 0;
      Scale2 scale;         // host size = width / height (guest pixels) x scale
      uint32_t samples = 1; // MSAA (3D scene targets, VIDEO > ANTI-ALIASING)

      // Clears a resolve asked for afterwards (flags 0x100 / 0x200), not done yet (sst_native_lazy_resolve_clears): done at the target's next use, dropped by a whole clear, merged into one once they cover it
      struct RectClear
      {
        D3D12_RECT rect;
        float color[4];
        float z;
        uint8_t stencil;
        D3D12_CLEAR_FLAGS flags; // (depth targets)
      };
      std::vector<RectClear> pending_clears;
      uint64_t glow_filled = ~0ull; // (the frame its depth got the scene's: glow occlusion)

      // Known to hold one value everywhere (a whole clear, nothing drawn since): its resolves clear their destination instead of copying. Colour: RGBA; depth: [0] = z (stencil not tracked)
      bool uniform = false;
      float uniform_value[4] = {};

      // Its picture went to the screen with its texture (native_present_swap): whoever uses the target before clearing it whole gets the picture back first
      bool swapped_out = false;
    };

    struct ResolvedTexture
    {
      gfx::TextureRef resource;
      DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
      uint32_t width = 0, height = 0, slices = 1;
      bool volume = false;
      uint32_t guest_format = 0;
      std::vector<uint32_t> rtvs; // per slice
      uint32_t srv = 0;           // identity view (presenting)
      bool rb_swapped = false;    // stored red/blue swapped (ARGB-style destination)
      D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
      Scale2 scale; // host size = width / height x scale

      // A slice known to hold one value everywhere (a uniform source's resolve): the same again needs no clear
      struct Uniform
      {
        bool valid = false;
        float v[4] = {};
      };
      std::vector<Uniform> uniform;
      void Ununiform(uint32_t slice)
      {
        if (slice < uniform.size())
          uniform[slice].valid = false;
      }
      void UnuniformAll() { uniform.clear(); }

      // What the texture cache samples for this page: this texture, or the 3D scene's target itself (SceneDirect); swap = red / blue swapped against the page's fetch
      gfx::Texture *ext_resource = nullptr;
      bool ext_swap = false;
    };

    bool RenderTargetsEnabled() const;
    HostRT *GetHostRT(const uint8_t *base, uint32_t surface, bool depth, Scale2 scale, uint32_t samples, uint32_t min_width, uint32_t min_height);
    void SetRTState(HostRT &rt, D3D12_RESOURCE_STATES state, bool flush_clears = true); // (flush_clears: run its pending clears first)
    void DeferRectClear(HostRT &rt, const HostRT::RectClear &c);
    void FlushRectClears(HostRT &rt, const D3D12_RECT *read = nullptr); // (read: only those up to the last one overlapping it)
    void DropRectClears(HostRT &rt, const D3D12_RECT &cleared, D3D12_CLEAR_FLAGS flags);
    uint32_t AllocateRtSrv();
    ResolvedTexture *GetResolvedTexture(uint32_t page, uint32_t guest_format, uint32_t width, uint32_t height, uint32_t slices, bool volume, Scale2 scale, bool keep_16bit = false);
    bool CreateBlitResources();

    // kind: 0 copy, 1 copy from MSAA (average / sample 0 for depth), 2 FXAA, 3 FPS counter text (alpha blended)
    gfx::Pipeline *GetBlitPipeline(DXGI_FORMAT format, uint32_t kind);

    // Copies src_srv texels (src_x, src_y)+ into RTV slot `rtv` at dst rect (one triangle; the caller handles states). Restores the draw layout
    void Blit(uint32_t src_srv, int32_t src_x, int32_t src_y, uint32_t rtv, DXGI_FORMAT format, const D3D12_RECT &dst, bool swap_rb = false, float gamma = 0, uint32_t src_samples = 1, bool fxaa = false);
    void RestoreDrawState();
    void PresentRenderTargets();
    void FillGlowDepth(HostRT &d, const ResolvedTexture &src); // (glow occlusion: sst_native_glow_occlusion)
    uint32_t scene_depth_page_ = 0;                            // this frame's full-size scene depth resolve (glow occlusion)
    uint64_t scene_depth_frame_ = ~0ull;
    // The scene depth's copy at 1/2 or 1/4 size when its readers are no larger (the glow layer, 320x180 of 1280x720): when a wider reader last sampled it, and the copy's size
    uint64_t depth_copy_full_frame_ = 0, depth_copy_half_frame_ = 0;
    uint32_t depth_copy_shift_ = 0;
    bool draw_reads_scene_depth_ = false;
    void NoteSceneDepthReader(uint32_t width);
    uint32_t DepthCopyShift();
    gfx::PipelineRef glow_depth_pso_;
    std::vector<uint8_t> blit_ps_depth_;

    std::unordered_map<uint32_t, HostRT> color_rts_, depth_rts_;
    std::unordered_map<uint32_t, std::unique_ptr<ResolvedTexture>> resolved_;
    uint32_t rt_rtv_next_ = 0, rt_dsv_next_ = 0, rt_srv_next_ = 0;
    bool blit_ready_ = false; // the blit shaders compiled (render targets are emulated)
    std::vector<uint8_t> blit_vs_, blit_ps_, blit_ps_ms_, blit_ps_fxaa_, blit_ps_text_, blit_ps_bspline_, blit_ps_touch_;
    void BlitSmooth(uint32_t src_srv, const D3D12_RECT &src_rect, uint32_t rtv, DXGI_FORMAT format, const D3D12_RECT &dst, bool swap_rb);

    // VIDEO > FPS COUNTER: frames shown per second (new frames handed to the display), drawn in the output's top-left corner
    std::atomic<uint64_t> shown_frames_{0};
    uint64_t fps_last_frames_ = 0, fps_last_tick_ = 0;
    uint32_t fps_tenths_ = 0;
    void DrawFpsCounter(const D3D12_RECT &output);
    void DrawTouchOverlay(const D3D12_RECT &output); // the touch controls (input/touch_controls.h)

    std::unordered_map<uint32_t, gfx::PipelineRef> blit_pipelines_;
    uint32_t present_page_ = 0; // page of this frame's front-buffer resolve (0: none)

    // The front-buffer resolve held back: the present reads the frame's target directly instead of two full-screen copies; anything touching the target or page first runs it (FlushDeferredFrontResolve)
    struct DeferredFront
    {
      bool valid = false;
      uint32_t page = 0, surface = 0;
      bool swap_rb = false;
    } deferred_front_;
    std::unordered_set<uint32_t> front_pages_;   // pages presented so far (the front buffers)
    std::unordered_set<uint32_t> front_skipped_; // pages whose copy was skipped (stale until resolved into again)
    bool front_defer_off_ = false;               // turned off for the session: a skipped page was sampled
    void FlushDeferredFrontResolve(const char *why);

    // The 3D scene's colour copy not made (sst_native_scene_direct): the page samples the scene's target until it's about to change (EndSceneDirect), then textures swap if fully covered next, else the copy is made
    struct SceneDirect
    {
      bool valid = false;
      uint32_t page = 0, surface = 0;
      bool swap_rb = false;
      gfx::Texture *resource = nullptr; // (the target's texture at the resolve)
    } scene_direct_;
    enum class SceneEnd
    {
      kCopy, // the target changes in part: copy
      kAuto, // its pending clears say
      kWhole // all of it is overwritten next
    };
    void EndSceneDirect(const char *why, SceneEnd how);
    bool IsSceneDirect(const HostRT &rt) const { return scene_direct_.valid && !rt.depth && rt.resource.get() == scene_direct_.resource; }
    void NoteUniform(HostRT &rt, const D3D12_RECT &area, const float value[4]); // (a clear of `area` with `value`: HostRT::uniform)
    void PointPage(uint32_t page, ResolvedTexture &t, gfx::Texture *resource, bool swap);
    HostRT *last_color_rt_ = nullptr;
    uint64_t bound_targets_ = 0; // (rtv, dsv) pair bound for draws, 0 = rebind

    // Replaced targets, released once the GPU has passed this fence value
    std::vector<std::pair<uint64_t, gfx::TextureRef>> retired_rts_;

    struct RtTrace
    {
      bool requested = false, active = false;
      uint64_t frame = 0;
      std::vector<std::string> lines;
      uint64_t pass_key = 0;
      bool has_pass = false;
      std::string pass_head;
      uint32_t pass_draws = 0, pass_morph = 0, pass_index = 0;
      std::unordered_map<uint32_t, uint32_t> pass_prims;
      std::vector<std::string> pass_textures;
      std::unordered_set<uint64_t> pass_texture_keys, pass_ps, surfaces_logged;
      std::unordered_set<uint64_t> shaders_dumped; // (HLSL logged for the small passes' shaders)
    } rt_trace_;
    uint64_t scene_frames_ = 0; // frames that drew the 3D scene (the automatic trace: sst_native_rt_trace_auto)
    bool frame_had_scene_ = false;

    void TraceBeginFrame();
    void TraceState(const uint8_t *base, uint32_t dev); // opens a new pass if the state changed
    void TraceClosePass();
    void TraceDraw(const uint8_t *base, uint32_t dev, const DrawCall &call, bool morph);
    std::string DescribeSurface(const uint8_t *base, uint32_t surface);
    std::string DescribeTexture(const uint32_t fetch[6]);

    // Draw: one step per function (renderer_draw.cpp), each filling in the draw's DrawContext (draw_context.h); false = not drawn
    struct DrawContext;
    bool MarkDraw(const DrawContext &d, uint32_t pixels);
    void PublishLeftOut(DrawContext &d, bool skinned); // shadow_skip.h
    // The superstar transformation's backdrop: > 1 = scale this draw up evenly about the screen's centre (renderer_backdrop.cpp)
    float BackdropScale(DrawContext &d);
    uint64_t backdrop_checked_ = 0, backdrop_scaled_ = 0;
    double backdrop_ms_ = 0;
    std::chrono::steady_clock::time_point backdrop_logged_{};
    gfx::GpuAddress GpuDecodeVertices(DrawContext &d, uint32_t host_stride, bool *check); // (renderer_gpu_memexport.cpp)
    bool RunMemexportDraw(DrawContext &d);                                                // true: a memory-export (morph) pass, run on the CPU
    bool SelectRenderTarget(DrawContext &d);
    bool ChooseTopology(DrawContext &d);
    bool ResolvePixelShader(DrawContext &d);
    bool BuildVertexLayout(DrawContext &d);
    bool BindDrawTargets(DrawContext &d);
    bool SelectShaderVariants(DrawContext &d);
    bool BuildPipelineKey(DrawContext &d);
    bool ReadIndices(DrawContext &d);
    bool GetDrawPipeline(DrawContext &d);
    bool ResolveVertexStreams(DrawContext &d);
    bool UploadVertices(DrawContext &d);
    bool UploadIndices(DrawContext &d);

    struct UiFit
    {
      bool fit = false;               // squeezed into the centred 16:9 box
      float edge_a = 0, edge_b = 0;   // a layer on one edge of the frame: clip x' = a x + b (0: none)
      float edge_ay = 0, edge_by = 0; // (screens taller than 16:9) a layer on the top or bottom edge: clip y' = a y + b (0: none)
      uint32_t loose = 0;             // with edge_ay: quads of the batch that are fitted to the box all the same (ui_quads.h)
      bool fill = false;              // the movie behind the main menu, stretched to the screen's right edge (edge_a / edge_b)
      bool cover = false;             // (phones) the title screen's movie: scaled up evenly to cover the whole screen (cropped above and below)
    };

    UiFit FitUi(DrawContext &d);
    bool SetConstantsAndViewport(DrawContext &d);
    void RecordDraw(DrawContext &d);

    // The draw path's debug hooks (renderer_debug.cpp)
    bool DebugFilterDraw(DrawContext &d);
    bool DebugBisectHides(DrawContext &d);
    void DebugAfterVertexDecode(DrawContext &d, const uint8_t *host);
    static bool DebugReadsVertices(); // whether that looks at all of a morph draw's vertices
    void DebugMarkDraw(DrawContext &d);
    void DebugAfterDraw(DrawContext &d);

    // Textures: fills the SharedConstants descriptor indices (sc[0..63]) for the samplers the shaders fetch from
    struct TextureUsage
    {
      uint32_t mask = 0;
      TextureFetchUse uses[32];
    };

    const TextureUsage &GetTextureUsage(const ShaderEntry *entry);
    void BindTextures(const uint8_t *base, uint32_t dev, const ShaderEntry *vs_entry, const ShaderEntry *ps_entry, uint32_t *sc);
    std::unique_ptr<TextureCache> textures_;
    std::unordered_map<const ShaderEntry *, TextureUsage> texture_usage_;

    gfx::Pipeline *GetPipeline(const struct PipelineKey &key, const std::vector<gfx::InputElement> &layout, const ShaderVariant *vs, const ShaderVariant *ps, bool urgent = false);

    std::unique_ptr<gfx::Device> gfx_;
    ShaderCache *shaders_ = nullptr;
    const uint8_t *physical_membase_ = nullptr;
    uint32_t width_ = 0, height_ = 0; // guest output size (1280x720)

    // Internal resolution, latched per frame: guest size x scale_ (sst_resolution / 720) for UI / output, scene_scale_ (x sst_render_scale %) for the 3D scene, shadow_scale_ (sst_shadow_size / 1024); x wide_x_ except shadows
    Scale2 scale_, scene_scale_, shadow_scale_;
    float wide_x_ = 1;   // display aspect / 16:9 (2.333 / 1.778 at 21:9): host targets' extra width
    Scale2 bloom_scale_; // the glow/bloom chain's targets (sst_native_bloom_guest_size: guest size x wide_x_ across; else scale_)

    // The final bloom image is stored at the frame's size with a smooth upscale (sst_native_bloom_smooth), so the game's bilinear magnification doesn't band
    bool bloom_small_seen_ = false;
    std::unordered_set<uint32_t> bloom_final_pages_, bloom_early_pages_;
    std::array<uint64_t, 256> solid_seen_{}; // The ones just put in, by their low bits
    std::unordered_set<uint64_t> solid_vs_;  // vertex shaders that drew solid geometry into the 3D scene this frame (FringeDepthPass)
    void FringeDepthPass(DrawContext &d);
    bool shadows_off_ = false;                             // no shadow map at all (CHAR SHADOWS and COURT SHADOWS both off)
    bool char_shadows_off_ = false;                        // SHADOWS OFF: skinned casters (characters, NPCs) left out of the shadow map
    bool npc_shadows_off_ = false;                         // SHADOWS LOW: of those, only the players' / COM's (PlayerDraw) kept
    bool court_shadows_off_ = false;                       // COURT SHADOWS OFF: the other casters left out, and the court's lit draws darkened
    bool Skinned(const ShaderEntry *vs) const;             // (a vertex shader with blend weights: characters, NPCs)
    uint32_t FirstStreamPhys(const DrawContext &d) const;  // guest physical address of the draw's first vertex stream; 0 for immediate draws
    bool CharacterDraw(const DrawContext &d) const;        // (CHAR SHADOWS: skinned, not from the court's GPU data)
    bool PlayerDraw(const DrawContext &d) const;           // (SHADOWS LOW: skinned and not from the court's data - the players / COM; the crowd and skinned scenery are in it)
    bool OutsideCourtData(const DrawContext &d) const;     // (vertices from outside the court's GPU data: missions' objects)
    bool RigidSkinned(DrawContext &d, bool probe = false); // (one bone for all its vertices: a tree's piece on OutRun's / Monkey Ball's court)
    std::unordered_map<uint64_t, bool> rigid_cache_;
    int rigid_logged_ = 0, rigid_probes_ = 0;
    uint32_t rigid_court_ = 0;                                // sst::court::CourtLoads() they are for
    uint32_t afterburner_court_ = 0, afterburner_frames_ = 0; // (the After Burner court's automatic render-target trace)
    void LogMissionCaster(const DrawContext &d);
    std::unordered_set<uint32_t> mission_caster_logged_;
    void LogShadowCaster(const DrawContext &d, bool skinned);
    std::unordered_set<uint64_t> caster_logged_;
    bool SamplesVolume(const ShaderEntry *ps);            // (a pixel shader with a 3D fetch: the shadow map)
    bool bloom_off_ = false;                              // VIDEO > BLOOM OFF: the quarter-size glow / bloom targets stay black
    bool fxaa_ = false;                                   // VIDEO > ANTI-ALIASING FXAA: on the 3D scene's colour resolves
    uint32_t msaa_ = 1;                                   // VIDEO > ANTI-ALIASING MSAA: samples of the 3D scene's targets
    std::unordered_map<uint32_t, uint32_t> msaa_support_; // format << 8 | samples -> usable
    uint32_t UsableSamples(DXGI_FORMAT format, uint32_t samples);
    bool BloomSurface(const HostRT &rt, uint32_t surface) const;
    bool BloomShape(uint32_t width, uint32_t height) const;
    bool ShimmerSurface(const HostRT &rt, uint32_t surface) const; // (After Burner's heat shimmer layer, 320x240)
    int frame16_supported_ = -1;
    bool Frame16Supported();
    float gamma_ = 1;                // present: output = colour ^ gamma_ (sst_brightness)
    std::atomic<bool> fps30_{false}; // read by Acquire (driver thread)
    std::unordered_set<uint32_t> scene_surfaces_, shadow_surfaces_;

    // VIDEO > ASPECT RATIO: the camera uses the chosen aspect and the presenter stretches the 16:9 frame to it; the UI is squeezed by ui_fit_ to keep its proportions; full-screen composites stay stretched
    float ui_fit_x_ = 1.0f, ui_fit_y_ = 1.0f;
    int aspect_ = 1;
    std::unordered_set<uint32_t> composite_pages_; // resolve textures holding full-screen images

    // (the scene's resolves in halves - Resolve; key = page, surface, depth)
    struct SplitResolve
    {
      uint64_t key = 0;
      LONG split = 0;
      uint64_t drawn = 0;
      bool valid = false;
    };
    SplitResolve split_left_, split_widened_;
    std::unordered_set<uint64_t> split_pairs_;

    // (the 3D scene's pass split in two - this frame's draws and last's - so vertex work overlaps pixel work: sst_native_scene_split)
    uint32_t scene_draws_frame_ = 0, scene_draws_last_ = 0;
    bool in_scene_pass_ = false;
    bool in_shadow_pass_ = false;
    // (the .gog file of a 64 KB page of guest physical memory: an id into model_names_; asked again once files load)
    std::unordered_map<uint32_t, uint32_t> model_page_ids_;
    std::unordered_map<std::string, uint32_t> model_ids_;
    std::vector<std::string> model_names_;
    uint32_t model_file_loads_ = ~0u;
    uint32_t ModelFileId(uint32_t phys);
    // A draw from a character's own model file (characters\<name>\<name>.gog): its unskinned parts are the racket (and its superstar effects)
    bool CharacterModelDraw(const DrawContext &d);
    void CheckReflections();
    static bool ReflectionsOn();
    bool FlatMaterial(const DrawContext &d);
    bool FromModelFile(const DrawContext &d, const char *prefix); // any of the draw's vertex data
    int reflections_seen_ = -1;
    std::vector<ShaderEntry *> shiny_; // pixel shaders of the game's that have versions for it
    std::unordered_set<const ShaderEntry *> known_shiny_;

    // BuildVertexLayout's results by shader + live fetch words (LayoutCacheEntry is complete only in renderer_vertices.cpp, hence shared_ptr)
    struct LayoutCacheEntry;
    std::unordered_map<uint64_t, std::shared_ptr<LayoutCacheEntry>> layout_cache_;

    struct LodEntry // lighter index buffers (model_lod.h, BindLod): state 1 building, 2 ready, 3 not worth it, 4 to build again
    {
      uint8_t state = 0;
      std::vector<uint32_t> indices;
      GeoEntry geo;
      uint32_t tris_before = 0, tris_after = 0;
      uint64_t key = 0;
      std::vector<uint32_t> used; // Sorted referenced vertices; only these are decoded for morphs
      uint32_t retries = 0;       // Retries for morph snapshots missing shapes
    };
    std::unordered_map<uint64_t, LodEntry> lod_entries_;
    FrontCache<LodEntry, 4096> lod_front_;
    std::unique_ptr<model_lod::Builder> lod_builder_;
    uint32_t lod_file_loads_ = ~0u, lod_budget_used_ = 0, lod_logged_ = 0;
    uint64_t lod_frame_ = ~0ull;

    // Where this frame's blend shape runs read from, by where they write (3 floats a vertex): vertices with the same shapes can share one
    struct MorphSource
    {
      uint32_t end = 0;                // of the output
      uint32_t src = 0, src_bytes = 0; // the input buffer
      uint32_t stride = 0, shapes = 0; // bytes a vertex; base and targets
      uint32_t offsets[5] = {};        // bytes
      uint64_t frame = ~0ull;
    };
    std::map<uint32_t, MorphSource> morph_sources_;
    uint32_t morph_miss_logged_ = 0;
    void NoteMorphSource(const uint32_t *ucode, uint32_t dwords, const float *constants, const uint32_t *fetch);

    // file_base: an address in the model file the draw's other vertex data comes from
    const MorphSource *FindMorphSource(const DrawContext &d, uint32_t &stream, uint32_t &first, uint32_t &file_base);

    // What such an input buffer holds (the game fills them itself, outside its model files): a hash, taken again only after a write; 0: it keeps changing
    struct SourceContent
    {
      uint64_t hash = 0, frame = ~0ull;
      uint32_t stamp = 0, changes = 0, false_alarms = 0;
      bool armed = false;
    };

    std::unordered_map<uint64_t, SourceContent> source_contents_;
    uint64_t MorphSourceContent(uint32_t phys, uint32_t bytes);
    LodEntry *FindLod(DrawContext &d); // the entry if it is ready, else null (starts building it)
    bool BindLod(DrawContext &d);
    std::unordered_set<uint64_t> top_shaders_saved_; // The heaviest vertex shaders' containers written to cache/top_shaders
    bool draw_composite_ = false;
    bool draw_texture_deferred_ = false; // this draw samples a texture whose upload waits for a later frame (BindTextures): not drawn
    bool draw_movie_ = false;            // this draw samples a movie's Y plane (1280x720, k_8: CRI's textures)
    std::string draw_textures_;          // F9 capture: textures this draw samples
    bool trace_draw_ = false;            // --sst_native_trace_vs matched this draw
    uint32_t traced_draws_ = 0;
    std::array<Scale2, kOutputs> output_scale_{};
    Scale2 depth_scale_;
    // FPS LIMIT 30: this frame is left undrawn (decided at the last frame's EndFrame); the last swap's time; frames left so far
    bool skip_frame_ = false;
    std::chrono::steady_clock::time_point fps30_swap_{};
    uint64_t frames_fps30_skipped_ = 0;

  public:
    bool SkippingFrame() const { return skip_frame_; }

  private:
    bool ApplyScale(); // (re)creates the current output / depth at scale_
    Scale2 SurfaceScale(const uint8_t *base, uint32_t dev, uint32_t color, uint32_t depth);
    int DisplayAspect() const;    // VIDEO > ASPECT RATIO in effect (0-4)
    float DisplayStretch() const; // display aspect / the frame's (16:9)

    // Output ring (handed to the sst graphics driver) + depth
    std::array<gfx::TextureRef, kOutputs> outputs_;
    // Vulkan, native_present_swap: the present gives the game's finished target to the output slot and takes the slot's texture for the next frame, instead of copying one into the other. The render-target view (an index as Rtv() / RtRtv() give)
    // and SRV slot go with the texture, so views of frames in flight stay as they are. Slots hold 8-bit textures while that is possible (output_format_)
    std::array<uint32_t, kOutputs> output_view_{}, output_srv_{};
    std::array<uint32_t, kOutputs> output_format_{}; // DXGI
    bool present_swap_wanted_ = false, present_swap_off_ = false;
    uint32_t present_swap_misses_ = 0;  // frames copied although trading textures was wanted
    int present_swap_from_ = -1;        // the slot that got the target last
    uint32_t present_swap_refills_ = 0; // times the old picture was needed after all
    uint32_t OutRtv() const { return output_view_[target_]; }
    bool SwapPresent(HostRT &rt);
    void RefillSwapped(HostRT &rt);
    std::array<uint64_t, kOutputs> output_seq_{}; // frame sequence held (0 = none)
    gfx::TextureRef depth_;

    // Bindless texture placeholders
    std::vector<gfx::TextureRef> placeholder_textures_;
    gfx::BufferRef zero_buffer_; // for VS inputs the decl lacks

    // Frame recording
    std::array<FrameResources, kSlots> frames_;
    std::unique_ptr<gfx::CommandList> list_;
    // The frame's texture uploads, recorded apart and submitted ahead of list_: a copy mid-drawing ends the render pass. Each texture uploads once a frame at first use, so no draw saw old contents
    std::unique_ptr<gfx::CommandList> upload_list_;
    bool upload_open_ = false;
    gfx::CommandList &TextureUploadList() { return upload_open_ ? *upload_list_ : *list_; }
    uint64_t submitted_ = 0;
    bool recording_ = false;
    uint32_t frame_res_ = 0; // index into frames_
    bool wait_deferred_ = false;
    double last_gpu_wait_ms_ = 0, last_gpu_frame_ms_ = 0;
    uint32_t target_ = 0; // output slot being rendered

    // Guest physical ranges written by memexport draws not run on the CPU this frame (--sst_native_memexport=false or failure); draws fetching from them are skipped
    std::vector<std::pair<uint32_t, uint32_t>> memexport_ranges_;

    // Ranges the CPU memexport wrote this / last frame (diagnostics)
    std::vector<std::pair<uint32_t, uint32_t>> memexport_written_, memexport_written_prev_;
    // Morph outputs a draw read only part of: their memexports also run on the CPU for a while (output start -> frame last seen), so guest memory holds this frame's output
    std::unordered_map<uint32_t, uint64_t> memexport_need_cpu_;
    void NoteMorphPartialRead(uint64_t read_begin, uint64_t read_end, bool previous = false);

    // --sst_native_rt=auto: targets seen drawing with / without a full-frame viewport (decides clears), and the last depth clear value (this game clears depth to 0: reversed depth)
    std::unordered_set<uint32_t> main_rts_, other_rts_;
    float last_depth_clear_ = 1.0f;

    std::unique_ptr<ShaderVariant> debug_ps_; // --sst_native_debug_shading

    // CPU memexport
    std::unique_ptr<MemexportRunner> memexport_;
    MemexportStats memexport_stats_;
    struct MemexportCacheEntry
    {
      uint64_t small_hash = 0, input_hash = 0, output_hash = 0;
      uint32_t output_begin = 0, output_size = 0;
    };

    std::unordered_map<uint64_t, MemexportCacheEntry> memexport_cache_;
    std::unordered_map<uint64_t, uint32_t> memexport_dumped_; // --sst_native_memexport_dump: runs written per shader
    struct MemexportShaderCost
    {
      uint64_t runs = 0, cached = 0, vertices = 0;
      uint64_t gpu = 0, vertices_gpu = 0; // runs on the GPU only
      double ms = 0;
    };
    std::unordered_map<uint64_t, MemexportShaderCost> memexport_costs_; // per shader, this logging period
    std::vector<uint32_t> memexport_ucode_, memexport_indices_;
    std::vector<float> memexport_constants_;

    // --sst_native_check_vs
    struct CheckEntry
    {
      uint64_t vs = 0;
      uint32_t stream = 0, prim = 0;
      bool morph = false;
      uint64_t checked = 0, flagged = 0;
    };

    std::unordered_map<uint64_t, CheckEntry> check_entries_;

    // Morph consumer jump check
    struct MorphHistory
    {
      std::vector<float> positions;
      float extent = 0;
      uint64_t frame = 0, draw = 0;
    };

    std::unordered_map<uint64_t, MorphHistory> morph_history_;
    struct ClipHistory
    {
      std::vector<float> ndc; // x/w, y/w per vertex (NaN behind the camera)
      uint64_t frame = 0;
    };

    std::unordered_map<uint64_t, ClipHistory> clip_history_;
    std::unordered_map<uint64_t, uint32_t> clip_occurrence_; // per frame
    struct LateRange
    {
      const uint8_t *ptr;
      size_t size;
      uint64_t hash;
      bool index;
    };

    struct LateCheck
    {
      uint64_t vs = 0, draw = 0;
      uint32_t prim = 0, count = 0;
      bool morph = false;
      std::vector<LateRange> ranges;
    };

    std::vector<LateCheck> late_checks_;

    // F9 capture (GPU stream output vs CPU)
    struct CapturedDraw
    {
      uint64_t vs_hash = 0, seq = 0;
      uint32_t prim = 0, count = 0, first_vertex = 0, vertex_count = 0, stream0 = 0;
      bool indexed = false, morph = false;
      float half_x = 0, half_y = 0;
      size_t so_offset = 0;
      std::vector<float> cpu; // CPU clip positions (empty if not run)
      std::string detail;     // inputs (live / original fetch, host values)

      uint64_t ps_hash = 0;
      uint32_t blend = 0, depth = 0, colour = 0, rt0 = 0, color_mask = 0;
      float alpha_ref = 0;
      bool scene = false, immediate = false;
    };

    bool pick_valid_ = false;
    float pick_x_ = 0, pick_y_ = 0;
    void CapturePickPoint();
    void LogPick(const uint8_t *so_data);

    bool capture_requested_ = false, capture_active_ = false, capture_quiet_ = false;
    uint64_t capture_mismatch_logged_ = 0, capture_frames_logged_ = 0;
    size_t so_used_ = 0;
    std::vector<CapturedDraw> captured_;
    std::string capture_detail_;
    const float *capture_host_ = nullptr;
    gfx::BufferRef so_buffer_, so_readback_, so_zero_;
    std::unordered_map<uint64_t, std::shared_ptr<void>> so_pipelines_; // ID3D12PipelineState (D3D12 only)

    struct MorphWrite
    {
      uint64_t frame = 0, draw = 0;
      bool cached = false;
      uint32_t size = 0;
      uint64_t hash = 0; // XXH3 of the output right after the morph
    };

    std::unordered_map<uint32_t, MorphWrite> morph_writes_;
    uint64_t draw_seq_ = 0;

    // Shader object address -> hash of its container copy at the last bind
    std::unordered_map<uint32_t, uint64_t> object_vhash_;
    std::unordered_map<uint32_t, uint32_t> object_ucode_; // microcode pointer at the last bind

    // Objects already validated this frame (ResolveShader fast path)
    struct ResolvedObject
    {
      uint64_t frame = UINT64_MAX;
      uint32_t ucode = 0;
      ShaderEntry *entry = nullptr;
    };

    std::unordered_map<uint32_t, ResolvedObject> resolved_objects_;

    struct ResolvedSlot
    {
      uint64_t frame = UINT64_MAX;
      uint32_t object = 0, ucode = 0, binds = 0;
      ShaderEntry *entry = nullptr;
    };

    std::array<ResolvedSlot, 1024> resolved_slots_{};
    std::vector<uint32_t> check_ucode_, check_indices_;
    std::vector<float> check_constants_, check_positions_;

    // Pipelines (used: the frame that last drew with it). With limited memory, ones unused for a while are freed (a Metal pipeline costs a few MB) and remade when needed
    struct PipelineEntry
    {
      gfx::PipelineRef pso;
      uint64_t used = 0;
      PipelineEntry(gfx::PipelineRef p) : pso(std::move(p)) {}
      gfx::Pipeline *get() const { return pso.get(); }
    };
    std::unordered_map<uint64_t, PipelineEntry> pipelines_;
    uint64_t pipelines_evicted_ = 0;
    std::unordered_set<uint64_t> remade_; // pipelines freed for memory this session (asked for again: made ahead of the queue, waited for)
    double frame_remade_wait_ms_ = 0;     // this frame's waiting for those
    static constexpr double kRemadeWaitMs = 50;
    void EvictPipelines();
    // Pipelines linked from shaders compiled on their own (gfx::Device::LinkPipeline), and their whole versions on the way
    void StartPipelineWorkers();
    void OptimisePipeline(uint64_t hash, const struct PipelineJob &job);
    void SwapOptimised();
    std::vector<std::shared_ptr<PipelineJob>> optimising_;
    std::unordered_set<const ShaderVariant *> prepared_;
    uint64_t pipelines_optimised_ = 0, links_ = 0;
    double link_ms_ = 0, link_max_ms_ = 0;
    std::unordered_set<uint64_t> failed_pipelines_;
    struct PipelineWorkers;
    std::unique_ptr<PipelineWorkers> pipeline_workers_;
    // Loading hold (HoldForPipelines): this frame's distinct pipelines and draws skipped for a compiling pipeline, the loading / arrival state, and what the game thread reads
    uint32_t frame_pipelines_used_ = 0, frame_pipeline_skips_ = 0, hold_low_frames_ = 0;
    bool hold_loading_ = false;
    uint64_t hold_arrival_until_ = 0, holds_ = 0, frames_held_ = 0, frames_skip_hidden_ = 0;
    uint32_t skip_hidden_run_ = 0; // frames in a row kept off screen for a missing draw (mid-match)
    std::atomic<bool> hold_game_{false};
    std::atomic<int> pipelines_outstanding_{0}; // queued or compiling (PipelineWorkers)
    std::atomic<int64_t> hold_spent_ms_{0};     // this arrival's holds so far
    std::unordered_map<uint64_t, std::shared_ptr<PipelineJob>> pending_pipelines_;
    std::unordered_map<const ShaderVariant *, uint64_t> dxil_hashes_;
    uint64_t DxilHash(const ShaderVariant *v);
    void FinishPipeline(uint64_t hash, PipelineJob &job, const struct PipelineKey &key);

    // Hand-off
    std::mutex slot_mutex_;
    int latest_ = -1;
    int pinned_ = -1;

    // Frame pacing at the hand-off (slot_mutex_): frames finished vs taken by the driver at the guest's swaps; repeats = taken twice, skips = never taken
    uint64_t latest_seq_ = 0, acquired_seq_ = 0;
    int acquired_slot_ = -1;
    int prev_acquired_slot_ = -1;      // the frame shown before: a paint taken just before the newest frame may still read it
    uint32_t draw_free_serial_ = 0;    // the draw being recorded's DrawCall::free_serial
    std::condition_variable frame_cv_; // a new frame finished (latest_seq_)
    uint64_t acquires_ = 0, acquire_repeats_ = 0, acquire_skips_ = 0;

    // Stats (render thread)
    struct Stats
    {
      uint64_t draws = 0, drawn = 0;
      uint64_t skip_shader = 0, skip_pending = 0, skip_decl = 0, skip_prim = 0, skip_rt = 0, skip_pipeline = 0, skip_data = 0, skip_cull = 0, skip_memexport = 0, vertex_copies_used = 0;
      uint64_t memexport_draws = 0, memexport_run = 0, memexport_cached = 0, memexport_failed = 0;
      uint64_t memexport_skips_kept_morph = 0; // skipped runs whose output writes no longer undo morph reuse
      uint64_t memexport_async = 0, memexport_waits = 0, memexport_gpu_only = 0, memexport_cpu_for_partial = 0;
      uint64_t memexport_freed_skips = 0; // runs into memory the game freed since it issued the draw
      double memexport_wait_ms = 0;
      double memexport_ms = 0;
      uint64_t memexport_bad_outputs = 0, memexport_bad_logged = 0;
      uint64_t morph_consumers = 0, morph_consumer_overrun = 0, morph_consumer_stale = 0, morph_consumer_bad = 0, morph_consumer_bad_logged = 0, morph_prev_gpu = 0, morph_prev_cpu = 0, morph_prev_gpu_failed = 0;
      uint64_t check_draws = 0, check_flagged = 0, check_logged = 0;
      uint64_t measured_draws = 0, measured_3d_early = 0, measured_sampled = 0, measured_cached = 0, measured_known_3d = 0; // UI fit (MeasureDraw)
      uint64_t morph_jump_checks = 0, morph_jump_draws = 0, morph_jump_logged = 0;
      uint64_t morph_modified = 0, morph_modified_logged = 0;
      uint64_t check_jump_checks = 0, check_jump_draws = 0, check_jump_logged = 0;
      uint64_t late_checked = 0, late_changed = 0, late_changed_index = 0, late_logged = 0;
      uint64_t shader_rebinds = 0, shader_rebinds_logged = 0, computed_fetch_draws = 0, fetch_remapped = 0;
      uint64_t clears = 0, clear_logged = 0, sample_logged = 0, depth_only = 0, fringe_depth = 0, shaders_from_objects = 0, skip_shader_logged = 0;
      uint64_t upload_bytes = 0;
      uint64_t textured_draws = 0, texture_placeholders = 0, shadow_placeholders = 0, skip_texture_wait = 0;
      uint64_t constants_uploaded = 0, constants_reused = 0;
      uint64_t resolves = 0, resolves_logged = 0;
      uint64_t present_swaps = 0; // frames whose target went to the screen itself
      uint64_t resolves_done = 0, resolves_skipped = 0, rects_converted = 0, host_rts = 0, presented_from_resolve = 0, resolves_merged = 0, front_copies_skipped = 0, front_copies_run_late = 0, uniform_copies = 0, uniform_copies_skipped = 0, uniform_clears_skipped = 0, scene_direct = 0, scene_direct_swaps = 0, scene_direct_copies = 0;
      uint64_t glow_depth_fills = 0;
      uint64_t shimmer_occluded = 0; // (After Burner heat shimmer draws given the scene depth)
      uint64_t shadow_char_draws = 0, shadow_court_draws = 0, shadow_left_out = 0, court_darkened = 0, shadow_mission_objects = 0, shadow_rigid_left = 0, shadow_rackets = 0;
      uint64_t rect_clears_deferred = 0, rect_clears_dropped = 0, rect_clears_merged = 0, rect_clears_run = 0;
      uint64_t layout_cache_hits = 0, layout_cache_misses = 0;                                                                 // vertex layout cache
      uint64_t lod_jobs = 0, lod_built = 0, lod_useless = 0, lod_draws = 0, lod_triangles_before = 0, lod_triangles_after = 0; // MODEL DETAIL (model_lod.h): builds asked / finished / not worth it; draws given lighter indices and their triangles before / after
      uint64_t lod_simplified[3] = {}, lod_unknown_files = 0, lod_kept[4] = {};                                                // court / animated people & scenery / characters; alpha-tested, blended, no depth write, depth bias
      double lod_build_ms = 0;
      uint64_t geo_vertex_hits = 0, geo_index_hits = 0, geo_stores = 0, geo_store_bytes = 0, geo_dynamic = 0, geo_flushes = 0, geo_trusted = 0, geo_watch_trusted = 0, geo_watch_arms = 0, geo_watch_false = 0;
      // Where the vertex phase goes (CPU load): hashing for the geometry cache, and decoding by why the data wasn't cached
      double vtx_hash_ms = 0, vtx_decode_ms = 0;
      uint64_t vtx_parallel_draws = 0;                              // (big draws decoded on several threads)
      uint64_t geo_store_later = 0;                                 // (past the frame's geometry copies)
      uint64_t upload_prepass_frames = 0;                           // (frames whose texture uploads ran ahead of the drawing)
      uint64_t vtx_morph_reused = 0, vtx_morph_reused_vertices = 0; // (morph output decoded earlier in the frame, used again)
      uint64_t pipelines_remade = 0, pipelines_remade_in_time = 0;  // (freed earlier, asked for again: waited for / ready within the wait)
      double submit_targets_ms = 0, submit_call_ms = 0;             // (frame end: presenting the render targets / the driver's submit)
      double submit_end_ms = 0, submit_uploads_ms = 0;
      double one_ahead_wait_ms = 0;
      uint64_t vtx_hash_bytes = 0, vtx_decoded_morph = 0, vtx_decoded_dynamic = 0, vtx_decoded_miss = 0, vtx_decoded_uncacheable = 0, vtx_decoded_computed = 0, vtx_decoded_fast = 0, vtx_decoded_left_out = 0, vtx_morph_whole = 0, flat_draws = 0, morph_source_hashes = 0, morph_source_changes = 0;
      uint64_t scissored_draws = 0;
      uint64_t pipelines_created = 0, pipelines_failed = 0, pipelines_from_cache = 0, skip_pipeline_pending = 0;
      double pipeline_ms = 0;
      uint64_t pipelines_urgent = 0; // built at once for a UI-like draw instead of in the background
      double pipeline_urgent_ms = 0;
      std::unordered_map<uint32_t, uint64_t> prims; // xenos prim -> draws
      // (the 3D scene's and the shadow maps' draws by vertex shader - draws and vertices - to find the heavy ones)
      struct VsLoad
      {
        uint64_t draws = 0, vertices = 0;
        const ShaderEntry *entry = nullptr;
      };
      std::unordered_map<uint64_t, VsLoad> scene_vs, shadow_vs;
      // (the same by the .gog file the vertices come from - key: file id << 1 | skinned; indices drawn and the vertex span vmin..vmax)
      struct ModelLoad
      {
        uint64_t draws = 0, indices = 0, vertices = 0;
      };
      std::unordered_map<uint32_t, ModelLoad> scene_models, shadow_models;
      uint64_t frames_counted = 0;
      std::unordered_map<uint32_t, uint64_t> clear_flags;    // flags -> count
      std::unordered_map<uint64_t, uint64_t> render_targets; // (rt0 object<<32 | size word)
    } stats_;

    uint64_t last_stats_frame_ = 0;
    std::unordered_set<uint64_t> logged_once_;
    bool LogOnce(uint64_t key) { return logged_once_.insert(key).second; }
  };
}
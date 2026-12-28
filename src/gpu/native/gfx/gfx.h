// The renderer describes resources and state with D3D12 / DXGI plain-data types and records through gfx::Device / gfx::CommandList, implemented by a backend (D3D12, Vulkan, Metal)

#pragma once

#include "gpu/native/gfx/d3d_vocab.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace sst::gfx
{
  using GpuAddress = uint64_t;

  enum class Backend : uint8_t
  {
    kD3D12,
    kVulkan,
    kMetal
  };

  enum class ShaderFormat : uint8_t
  {
    kDxil,
    kSpirv
  };

  enum class HeapType : uint8_t
  {
    kDefault,
    kUpload,    // CPU-written, persistently mapped (Buffer::cpu)
    kReadback,  // GPU-written, read with Buffer::Map
    kGpuOutput, // written by compute (Dispatch) and read by the CPU (Buffer::Map, coherent: mapped for good) and the GPU (vertices, later dispatches)
  };

  // The language of compute kernels (ComputeKernel's source)
  enum class KernelLanguage : uint8_t
  {
    kNone, // no compute
    kMsl,
    kHlslSpirv, // HLSL for Vulkan: buffers by device address (push constants)
    kHlslDxil,  // HLSL for D3D12: root views and descriptor tables (ShaderAddress)
  };

  class Resource
  {
  public:
    virtual ~Resource() = default;
    virtual void SetName(std::string_view name) = 0;
  };

  class Texture : public Resource
  {
  public:
    D3D12_RESOURCE_DESC desc = {};
  };

  class Buffer : public Resource
  {
  public:
    uint64_t size = 0;
    GpuAddress gpu = 0;     // device address (vertex / index / constant reads)
    uint8_t *cpu = nullptr; // upload heap: mapped for the buffer's lifetime

    // Readback heap: maps [begin, end) for reading (returns the whole buffer). Null on failure
    virtual const uint8_t *Map(size_t begin, size_t end) = 0;
    virtual void Unmap() = 0;
  };

  class Pipeline
  {
  public:
    virtual ~Pipeline() = default;
  };

  using TextureRef = std::shared_ptr<Texture>;
  using BufferRef = std::shared_ptr<Buffer>;
  using PipelineRef = std::shared_ptr<Pipeline>;

  // Shader bytecode (DXIL or SPIR-V, per ShaderFormat) and, for SPIR-V, specialization constant 0
  struct ShaderCode
  {
    const uint8_t *data = nullptr;
    size_t size = 0;
    uint32_t spec = 0;

    explicit operator bool() const { return data && size; }
  };

  // A vertex input: D3D12's description plus the shader input location it feeds (Vulkan)
  struct InputElement
  {
    D3D12_INPUT_ELEMENT_DESC d3d = {};
    uint32_t location = 0;
  };

  // Root signature / pipeline layout
  enum class Layout : uint8_t
  {
    kDraw, // the translated shaders: VS / PS / shared constants + the bindless texture and sampler tables
    kBlit, // the renderer's own full-screen passes: 8 32-bit constants + one source SRV slot + a linear clamp sampler
  };

  struct PipelineDesc
  {
    Layout layout = Layout::kDraw;
    ShaderCode vs, ps; // ps empty: depth-only
    D3D12_BLEND_DESC blend = {};
    D3D12_RASTERIZER_DESC raster = {};
    D3D12_DEPTH_STENCIL_DESC depth = {};
    std::vector<InputElement> inputs;
    D3D12_INDEX_BUFFER_STRIP_CUT_VALUE strip_cut = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;
    D3D12_PRIMITIVE_TOPOLOGY_TYPE topology = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    DXGI_FORMAT rtv = DXGI_FORMAT_UNKNOWN; // UNKNOWN: no colour target
    DXGI_FORMAT dsv = DXGI_FORMAT_UNKNOWN; // UNKNOWN: no depth target
    uint32_t samples = 1;
  };

  // Pipelines kept between runs (D3D12: ID3D12PipelineLibrary; Vulkan: a VkPipelineCache)
  class PipelineCache
  {
  public:
    virtual ~PipelineCache() = default;

    // A pipeline stored under 'name' in an earlier run (null if absent or the driver can't use it)
    virtual PipelineRef Load(const std::wstring &name, const PipelineDesc &desc) = 0;

    // Creates the pipeline and stores it under 'name'. 'error': the backend's failure code (HRESULT / VkResult)
    virtual PipelineRef Create(const std::wstring &name, const PipelineDesc &desc, int32_t *error) = 0;

    // Writes the cache file if it gained pipelines; returns the bytes written (0: nothing written)
    virtual size_t Save() = 0;
    virtual bool Dirty() const = 0;
    virtual size_t FileBytes() const = 0; // the file read at startup
  };

  // Timestamps: 'count' per pool, read back through a readback buffer
  class TimestampPool
  {
  public:
    virtual ~TimestampPool() = default;
  };

  using TimestampPoolRef = std::shared_ptr<TimestampPool>;

  // Sizes of the view tables (fixed at startup)
  struct TableSizes
  {
    uint32_t srv = 0, sampler = 0, rtv = 0, dsv = 0;
  };

  class CommandList
  {
  public:
    virtual ~CommandList() = default;

    // Starts recording into frame slot 'slot' (the GPU must be done with it) / finishes recording
    virtual void Begin(uint32_t slot, std::string_view name) = 0;
    virtual void End() = 0;

    // Transitions (the whole resource)
    virtual void Barrier(Texture &texture, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) = 0;
    virtual void Barrier(Buffer &buffer, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) = 0;

    // Clears (rects in the target's pixels; none = all of it)
    virtual void ClearRtv(uint32_t rtv, const float color[4], const D3D12_RECT *rects = nullptr, uint32_t rect_count = 0) = 0;
    virtual void ClearDsv(uint32_t dsv, D3D12_CLEAR_FLAGS flags, float depth, uint8_t stencil, const D3D12_RECT *rects = nullptr, uint32_t rect_count = 0) = 0;

    // The next pass on this colour target overwrites 'covered' opaquely: if that's the whole target, its contents needn't be loaded. Call right before setting targets and drawing
    virtual void DiscardNext(uint32_t /*rtv*/, const D3D12_RECT & /*covered*/) {}
    virtual uint64_t DiscardedLoads() const { return 0; }

    // Output targets (view table slots; kNoView = none)
    static constexpr uint32_t kNoView = UINT32_MAX;
    virtual void SetTargets(uint32_t rtv, uint32_t dsv) = 0;

    virtual void SetViewport(const D3D12_VIEWPORT &viewport) = 0;
    virtual void SetScissor(const D3D12_RECT &rect) = 0;
    virtual void SetBlendFactor(const float factor[4]) = 0;

    // Layout + its bindings. kDraw: the bindless tables are bound with it
    virtual void SetLayout(Layout layout) = 0;
    virtual void SetPipeline(Pipeline &pipeline) = 0;
    virtual void SetDrawConstants(GpuAddress vs, GpuAddress ps, GpuAddress shared) = 0;
    virtual void SetBlitConstants(const int32_t *values, uint32_t count) = 0; // up to 8
    virtual void SetBlitSource(uint32_t srv) = 0;

    virtual void SetVertexBuffer(uint32_t slot, GpuAddress address, uint32_t size, uint32_t stride) = 0;
    virtual void SetIndexBuffer(GpuAddress address, uint32_t size, DXGI_FORMAT format) = 0;
    virtual void SetTopology(D3D_PRIMITIVE_TOPOLOGY topology) = 0;
    virtual void Draw(uint32_t vertices, uint32_t first_vertex) = 0;
    virtual void DrawIndexed(uint32_t indices, uint32_t first_index, int32_t base_vertex) = 0;

    // Copies. Textures: placed footprints as from Device::Footprints (offset into 'src')
    virtual void CopyBufferToTexture(Texture &dst, uint32_t subresource, Buffer &src, const D3D12_PLACED_SUBRESOURCE_FOOTPRINT &footprint) = 0;
    virtual void CopyBuffer(Buffer &dst, uint64_t dst_offset, Buffer &src, uint64_t src_offset, uint64_t size) = 0;
    virtual void CopyBufferAll(Buffer &dst, Buffer &src) = 0;

    // Timestamps
    virtual void WriteTimestamp(TimestampPool &pool, uint32_t index) = 0;

    // Counts samples passing the next draw's depth test (Vulkan). TookCount() indicates a result is available.
    virtual void CountNextDraw(TimestampPool & /*pool*/, uint32_t /*index*/) {}
    virtual bool TookCount() const { return false; }

    // What the passes from here on are (id < 16; name: a static string), for the GPU-by-encoder breakdown
    virtual void PassLabel(uint8_t /*id*/, const char * /*name*/) {}

    // The next draw's vertex shader samples textures earlier passes wrote: wait for them before its vertex stage (Metal waits before fragment only)
    virtual void VertexReadsTextures() {}

    // Diagnostics: end the open render pass here, so what follows is timed apart (Metal; nothing elsewhere)
    virtual void SplitPass() {}

    // Diagnostics: time a frame-sized pass in a few render-target formats (Metal; logged in EncoderStats)
    virtual void FormatProbe(uint32_t /*width*/, uint32_t /*height*/, bool /*frame_end*/) {}
    virtual void ResolveTimestamps(TimestampPool &pool, uint32_t first, uint32_t count, Buffer &dst, uint64_t dst_offset) = 0;

    // Debug marker (RenderDoc / PIX)
    virtual void Marker(std::string_view text) = 0;

    // Compute: runs `kernel` with `threads` threads, buffers 0..count-1 at these GPU addresses, ordered like a copy; `barrier` waits for earlier dispatches. No-op without compute
    virtual void Dispatch(void * /*kernel*/, const GpuAddress * /*buffers*/, uint32_t /*count*/, uint32_t /*threads*/, bool /*barrier*/ = false) {}
  };

  // A standalone compute job (memexport_gpu.h's check): MSL `source`, kernel `entry`, `threads` threads; buffers 0 params, 1 input, 2 output (read back), 3 counters. `done` runs on a GPU completion thread
  struct ComputeRun
  {
    const std::string *source = nullptr; // (kept alive by the caller for good: a static)
    std::string entry;
    std::vector<uint32_t> params;
    std::vector<uint8_t> input, output;
    uint32_t threads = 0, counters = 16;
    std::function<void(bool ok, const uint8_t *output, const uint32_t *counters, double gpu_ms, const std::string &error)> done;
  };

  class Device
  {
  public:
    virtual ~Device() = default;

    virtual Backend backend() const = 0;
    virtual ShaderFormat shader_format() const = 0;
    virtual KernelLanguage kernel_language() const { return KernelLanguage::kNone; }

    // A buffer address as a kernel reads it from its parameters (D3D12: descriptor slot and offset; elsewhere the address). 0 when the kernel can't read it
    virtual GpuAddress ShaderAddress(GpuAddress address) { return address; }

    // Resources. Buffers: 'desc' is ignored, the size is 'size'
    virtual TextureRef CreateTexture(const D3D12_RESOURCE_DESC &desc, D3D12_RESOURCE_STATES initial, const D3D12_CLEAR_VALUE *clear = nullptr) = 0;
    virtual BufferRef CreateBuffer(uint64_t size, HeapType heap, D3D12_RESOURCE_STATES initial) = 0;

    // Video memory a texture of this description takes
    virtual uint64_t TextureBytes(const D3D12_RESOURCE_DESC &desc) = 0;

    // Upload layout of subresources [first, first + count) (offsets from 0), as D3D12's GetCopyableFootprints
    virtual void Footprints(const D3D12_RESOURCE_DESC &desc, uint32_t first, uint32_t count, D3D12_PLACED_SUBRESOURCE_FOOTPRINT *footprints, uint32_t *rows, uint64_t *row_bytes, uint64_t *total) = 0;

    // MSAA support for a render-target / depth format
    virtual bool SupportsSamples(DXGI_FORMAT format, uint32_t samples) = 0;

    // Can a texture of this format be created and sampled? (iPhone GPUs under MoltenVK have no BC formats)
    virtual bool SupportsSampling(DXGI_FORMAT /*format*/) { return true; }

    // Largest width / height / depth of a 3D texture when the renderer must stay under it (Metal: 2048); 0 = no limit to plan for
    virtual uint32_t MaxVolumeSize() const { return 0; }

    // View tables; a backend may lower sizes.srv / sizes.sampler to the GPU's limits - use the sizes returned
    virtual bool CreateTables(TableSizes &sizes) = 0;
    virtual void WriteSrv(uint32_t slot, Texture &texture, const D3D12_SHADER_RESOURCE_VIEW_DESC &desc) = 0;
    virtual void WriteSampler(uint32_t slot, const D3D12_SAMPLER_DESC &desc) = 0;
    virtual void WriteRtv(uint32_t slot, Texture &texture, const D3D12_RENDER_TARGET_VIEW_DESC *desc) = 0;
    virtual void WriteDsv(uint32_t slot, Texture &texture, const D3D12_DEPTH_STENCIL_VIEW_DESC *desc) = 0;

    // Layouts (call once, after CreateTables)
    virtual bool CreateLayouts() = 0;

    // Pipelines (thread-safe)
    virtual PipelineRef CreatePipeline(const PipelineDesc &desc, int32_t *error = nullptr) = 0;
    virtual std::unique_ptr<PipelineCache> OpenPipelineCache(const std::filesystem::path &path) = 0;

    // Precompile shader stages using Vulkan pipeline libraries. Initialize once on a single thread.
    virtual bool OpenShaderHalves(const std::filesystem::path & /*path*/) { return false; }

    // Compiles one shader into that cache; keep: also held ready for LinkPipeline
    virtual bool PrepareShader(const ShaderCode & /*code*/, bool /*vertex*/, bool /*keep*/) { return false; }

    // A pipeline from two prepared shaders, in well under a millisecond. build: compile a missing one here; otherwise null when one isn't ready
    virtual PipelineRef LinkPipeline(const PipelineDesc & /*desc*/, bool /*build*/) { return nullptr; }

    // That cache (null: none): Save() and FileBytes()
    virtual PipelineCache *ShaderHalvesCache() { return nullptr; }

    // Timestamps (null: unsupported)
    virtual TimestampPoolRef CreateTimestampPool(uint32_t count) = 0;
    virtual TimestampPoolRef CreateSampleCountPool(uint32_t /*count*/) { return nullptr; }
    virtual uint64_t TimestampFrequency() = 0;

    // Command lists: 'slots' frames of recording memory
    virtual std::unique_ptr<CommandList> CreateCommandList(uint32_t slots) = 0;

    // Runs a recorded list, after 'first' if given (one submission: uploads ahead of draws); returns its fence value
    virtual uint64_t Submit(CommandList &list, CommandList *first = nullptr) = 0;
    virtual uint64_t CompletedFence() = 0;
    virtual void WaitFence(uint64_t value) = 0;
    virtual uint64_t LastSubmitted() const = 0;

    // Frees released objects now (backends keep them until the GPU is past them). Only between frames with the GPU idle
    virtual void FreeReleased() {}

    // Memory figures for the log ("" when the backend has none)
    virtual std::string MemoryStats() { return {}; }

    // GPU memory the driver has given this app (Metal's currentAllocatedSize; 0 = unknown)
    virtual uint64_t GpuMemoryUsed() { return 0; }

    // Where shader / pipeline compile time went since the last call ("" when not measured)
    virtual std::string CompileStats() { return {}; }

    // Called on each background pipeline-compile thread as it starts (Metal: compiles share sst_metal_compile_jobs slots)
    virtual void CompileWorkerThread() {}

    // Where the driver's submit time went since the last call; empty if unknown
    virtual std::string SubmitStats() { return {}; }

    // GPU time by encoder / render pass since the last call; empty where not measured
    virtual std::string EncoderStats() { return {}; }

    // Starts `run` (ComputeRun); false when it can't now (no compute, kernel compiling or failed, app in the background) - `done` is then never called
    virtual bool RunCompute(std::shared_ptr<ComputeRun> /*run*/) { return false; }

    // A compute kernel for Dispatch from `source` in kernel_language() (kept alive by the caller); null while compiling (on its own thread), on failure, or without compute
    virtual void *ComputeKernel(const std::string * /*source*/, std::string_view /*entry*/) { return nullptr; }
  };
}
// D3D12 backend of gfx

#include "gpu/native/gfx/d3d12/d3d12_gfx.h"
#include "gpu/native/gfx/hlsl_kernels.h"

#include <rex/logging/log_category.h>
#include "gpu/xenos/host/d3d12/d3d12_provider.h"
#include "gpu/xenos/host/d3d12/d3d12_objects.h"

#include <wrl/client.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <unordered_set>

namespace sst::gfx::d3d12
{
  namespace
  {
    using Microsoft::WRL::ComPtr;

    std::wstring Wide(std::string_view s)
    {
      return std::wstring(s.begin(), s.end());
    }

    D3D12_RESOURCE_BARRIER Transition(ID3D12Resource *r, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
    {
      D3D12_RESOURCE_BARRIER b = {};
      b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
      b.Transition.pResource = r;
      b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
      b.Transition.StateBefore = before;
      b.Transition.StateAfter = after;
      return b;
    }

    D3D12_RESOURCE_DESC BufferDesc(uint64_t size)
    {
      D3D12_RESOURCE_DESC bd = {};
      bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
      bd.Width = size;
      bd.Height = 1;
      bd.DepthOrArraySize = 1;
      bd.MipLevels = 1;
      bd.SampleDesc.Count = 1;
      bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
      return bd;
    }

    class D3D12Texture final : public Texture
    {
    public:
      void SetName(std::string_view name) override { resource->SetName(Wide(name).c_str()); }
      ComPtr<ID3D12Resource> resource;
    };

    class D3D12Device;

    class D3D12Buffer final : public Buffer
    {
    public:
      ~D3D12Buffer() override;
      void SetName(std::string_view name) override { resource->SetName(Wide(name).c_str()); }

      const uint8_t *Map(size_t begin, size_t end) override
      {
        const D3D12_RANGE range = {begin, end};
        void *p = nullptr;

        if (FAILED(resource->Map(0, &range, &p)))
          return nullptr;

        return static_cast<const uint8_t *>(p);
      }

      void Unmap() override
      {
        const D3D12_RANGE none = {0, 0};
        resource->Unmap(0, &none);
      }

      ComPtr<ID3D12Resource> resource;
      HeapType heap = HeapType::kDefault;

      // (compute: the device that knows the buffer by address, and the buffer's descriptors for kernels - ShaderAddress)
      D3D12Device *owner = nullptr;
      std::shared_ptr<std::atomic<bool>> alive;
      uint32_t srv = UINT32_MAX, uav = UINT32_MAX;
    };

    class D3D12Pipeline final : public Pipeline
    {
    public:
      ComPtr<ID3D12PipelineState> pso;
    };

    class D3D12TimestampPool final : public TimestampPool
    {
    public:
      ComPtr<ID3D12QueryHeap> heap;
    };

    class D3D12CommandList final : public CommandList
    {
    public:
      D3D12CommandList(D3D12Device &device) : device_(device) {}
      bool Create(uint32_t slots);

      void Begin(uint32_t slot, std::string_view name) override;
      void End() override;

      void Barrier(Texture &texture, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) override
      {
        auto b = Transition(static_cast<D3D12Texture &>(texture).resource.Get(), before, after);
        list_->ResourceBarrier(1, &b);
      }

      void Barrier(Buffer &buffer, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) override
      {
        auto b = Transition(static_cast<D3D12Buffer &>(buffer).resource.Get(), before, after);
        list_->ResourceBarrier(1, &b);
      }

      void ClearRtv(uint32_t rtv, const float color[4], const D3D12_RECT *rects, uint32_t rect_count) override;
      void ClearDsv(uint32_t dsv, D3D12_CLEAR_FLAGS flags, float depth, uint8_t stencil, const D3D12_RECT *rects, uint32_t rect_count) override;
      void SetTargets(uint32_t rtv, uint32_t dsv) override;

      void SetViewport(const D3D12_VIEWPORT &viewport) override { list_->RSSetViewports(1, &viewport); }
      void SetScissor(const D3D12_RECT &rect) override { list_->RSSetScissorRects(1, &rect); }
      void SetBlendFactor(const float factor[4]) override { list_->OMSetBlendFactor(factor); }

      void SetLayout(Layout layout) override;
      void SetPipeline(Pipeline &pipeline) override { list_->SetPipelineState(static_cast<D3D12Pipeline &>(pipeline).pso.Get()); }
      void SetDrawConstants(GpuAddress vs, GpuAddress ps, GpuAddress shared) override;
      void SetBlitConstants(const int32_t *values, uint32_t count) override { list_->SetGraphicsRoot32BitConstants(0, count, values, 0); }
      void SetBlitSource(uint32_t srv) override;

      void SetVertexBuffer(uint32_t slot, GpuAddress address, uint32_t size, uint32_t stride) override
      {
        const D3D12_VERTEX_BUFFER_VIEW vbv = {address, size, stride};
        list_->IASetVertexBuffers(slot, 1, &vbv);
      }

      void SetIndexBuffer(GpuAddress address, uint32_t size, DXGI_FORMAT format) override
      {
        const D3D12_INDEX_BUFFER_VIEW ibv = {address, size, format};
        list_->IASetIndexBuffer(&ibv);
      }

      void SetTopology(D3D_PRIMITIVE_TOPOLOGY topology) override { list_->IASetPrimitiveTopology(topology); }
      void Draw(uint32_t vertices, uint32_t first_vertex) override { list_->DrawInstanced(vertices, 1, first_vertex, 0); }
      void DrawIndexed(uint32_t indices, uint32_t first_index, int32_t base_vertex) override { list_->DrawIndexedInstanced(indices, 1, first_index, base_vertex, 0); }

      void CopyBufferToTexture(Texture &dst, uint32_t subresource, Buffer &src, const D3D12_PLACED_SUBRESOURCE_FOOTPRINT &footprint) override
      {
        D3D12_TEXTURE_COPY_LOCATION d = {};
        d.pResource = static_cast<D3D12Texture &>(dst).resource.Get();
        d.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        d.SubresourceIndex = subresource;
        D3D12_TEXTURE_COPY_LOCATION s = {};
        s.pResource = static_cast<D3D12Buffer &>(src).resource.Get();
        s.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        s.PlacedFootprint = footprint;
        list_->CopyTextureRegion(&d, 0, 0, 0, &s, nullptr);
      }

      void CopyBuffer(Buffer &dst, uint64_t dst_offset, Buffer &src, uint64_t src_offset, uint64_t size) override
      {
        list_->CopyBufferRegion(static_cast<D3D12Buffer &>(dst).resource.Get(), dst_offset, static_cast<D3D12Buffer &>(src).resource.Get(), src_offset, size);
      }

      void CopyBufferAll(Buffer &dst, Buffer &src) override
      {
        list_->CopyResource(static_cast<D3D12Buffer &>(dst).resource.Get(), static_cast<D3D12Buffer &>(src).resource.Get());
      }

      void WriteTimestamp(TimestampPool &pool, uint32_t index) override
      {
        list_->EndQuery(static_cast<D3D12TimestampPool &>(pool).heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, index);
      }

      void ResolveTimestamps(TimestampPool &pool, uint32_t first, uint32_t count, Buffer &dst, uint64_t dst_offset) override
      {
        list_->ResolveQueryData(static_cast<D3D12TimestampPool &>(pool).heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, first, count, static_cast<D3D12Buffer &>(dst).resource.Get(), dst_offset);
      }

      void Marker(std::string_view text) override
      {
        const std::wstring wide = Wide(text);
        list_->SetMarker(0, wide.c_str(), UINT((wide.size() + 1) * sizeof(wchar_t)));
      }

      void Dispatch(void *kernel, const GpuAddress *buffers, uint32_t count, uint32_t threads, bool barrier) override;

      ID3D12GraphicsCommandList *list() const { return list_.Get(); }

    private:
      D3D12Device &device_;
      bool dispatched_ = false;
      std::vector<ComPtr<ID3D12CommandAllocator>> allocators_;
      ComPtr<ID3D12GraphicsCommandList> list_;
    };

    class D3D12PipelineCache;

    class D3D12Device final : public Device
    {
    public:
      explicit D3D12Device(const rex::gpu::d3d12::D3D12Provider &provider) : provider_(provider), device_(provider.GetDevice()), queue_(provider.GetDirectQueue()) {}

      ~D3D12Device() override
      {
        if (fence_)
          WaitFence(fence_value_);

        kernels_.reset();
        alive_->store(false);

        if (event_)
          CloseHandle(event_);
      }

      bool Initialize()
      {
        if (!device_ || !queue_ || FAILED(device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_))))
          return false;

        // Compute kernels (GPU memexport) need unbounded SRV tables, 64-bit integers and wave operations
        D3D12_FEATURE_DATA_D3D12_OPTIONS o = {};
        D3D12_FEATURE_DATA_D3D12_OPTIONS1 o1 = {};
        D3D12_FEATURE_DATA_SHADER_MODEL sm = {D3D_SHADER_MODEL_6_0};
        compute_supported_ = SUCCEEDED(device_->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &o, sizeof(o))) && o.ResourceBindingTier >= D3D12_RESOURCE_BINDING_TIER_2 &&
                             SUCCEEDED(device_->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1, &o1, sizeof(o1))) && o1.WaveOps && o1.Int64ShaderOps &&
                             SUCCEEDED(device_->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm, sizeof(sm))) && sm.HighestShaderModel >= D3D_SHADER_MODEL_6_0;

        if (!compute_supported_)
          REXLOG_INFO("[sst-native] D3D12: no compute kernels (needs resource binding tier 2, wave operations and 64-bit integers in shaders): memory-export shaders stay on the CPU");

        event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        return event_ != nullptr;
      }

      Backend backend() const override { return Backend::kD3D12; }
      ShaderFormat shader_format() const override { return ShaderFormat::kDxil; }
      KernelLanguage kernel_language() const override { return kernels_ ? KernelLanguage::kHlslDxil : KernelLanguage::kNone; }

      void *ComputeKernel(const std::string *source, std::string_view entry) override { return source && kernels_ ? kernels_->Get(*source, entry) : nullptr; }

      // An address in an upload buffer: an SRV in the kernels' read table; in compute output: a UAV in their writable table (bit 31 of the slot). The slot is the high word, the offset in the buffer the low
      GpuAddress ShaderAddress(GpuAddress address) override
      {
        std::lock_guard lock(buffers_mutex_);
        D3D12Buffer *b = Find(address);

        if (!b || !kernels_ || address - b->gpu > 0xFFFFFFFFu)
          return 0;

        const bool rw = b->heap == HeapType::kGpuOutput;
        uint32_t &slot = rw ? b->uav : b->srv;

        if (slot == UINT32_MAX)
        {
          slot = TakeSlot(rw ? uav_slots_ : srv_slots_);

          if (slot == UINT32_MAX)
          {
            if (!slots_full_logged_.exchange(true))
              REXLOG_WARN("[sst-native] D3D12: compute descriptors used up ({} buffers read by kernels): the rest go to the CPU", kComputeSrvs + kComputeUavs);

            return 0;
          }

          WriteComputeView(*b, rw);
        }

        if (rw)
          uavs_.insert(b->resource.Get());

        return (uint64_t(slot | (rw ? 0x80000000u : 0)) << 32) | (address - b->gpu);
      }

      // A dispatch's root UAV: compute output memory only; remembered for the transition back at the list's end
      bool NoteUav(GpuAddress address)
      {
        std::lock_guard lock(buffers_mutex_);
        D3D12Buffer *b = Find(address);

        if (!b || b->heap != HeapType::kGpuOutput)
          return false;

        uavs_.insert(b->resource.Get());
        return true;
      }

      std::vector<ID3D12Resource *> TakeUavs()
      {
        std::lock_guard lock(buffers_mutex_);
        std::vector<ID3D12Resource *> out(uavs_.begin(), uavs_.end());
        uavs_.clear();
        return out;
      }

      void ForgetBuffer(D3D12Buffer *b)
      {
        std::lock_guard lock(buffers_mutex_);

        if (auto it = buffers_.find(b->gpu); it != buffers_.end() && it->second == b)
          buffers_.erase(it);

        // (a list being recorded may still read the slots: reused once the GPU is past it)
        const uint64_t after = fence_value_.load() + 2;

        if (b->srv != UINT32_MAX)
          srv_slots_.retired.push_back({after, b->srv});

        if (b->uav != UINT32_MAX)
          uav_slots_.retired.push_back({after, b->uav});
      }

      ID3D12RootSignature *compute_root() const { return compute_root_.Get(); }
      D3D12_GPU_DESCRIPTOR_HANDLE compute_srvs() const { return SrvGpu(compute_base_); }
      D3D12_GPU_DESCRIPTOR_HANDLE compute_uavs() const { return SrvGpu(compute_base_ + kComputeSrvs); }

      TextureRef CreateTexture(const D3D12_RESOURCE_DESC &desc, D3D12_RESOURCE_STATES initial, const D3D12_CLEAR_VALUE *clear) override
      {
        auto t = std::make_shared<D3D12Texture>();

        if (FAILED(device_->CreateCommittedResource(&rex::gpu::d3d12::objects::kHeapPropertiesDefault, D3D12_HEAP_FLAG_NONE, &desc, initial, clear, IID_PPV_ARGS(&t->resource))))
          return nullptr;

        t->desc = desc;
        return t;
      }

      BufferRef CreateBuffer(uint64_t size, HeapType heap, D3D12_RESOURCE_STATES initial) override
      {
        D3D12_HEAP_PROPERTIES props = {heap == HeapType::kUpload ? D3D12_HEAP_TYPE_UPLOAD : heap == HeapType::kReadback ? D3D12_HEAP_TYPE_READBACK
                                                                                                                        : D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC bd = BufferDesc(size);
        const bool output = heap == HeapType::kGpuOutput;

        // Compute output: system memory the CPU reads cached and kernels write as UAVs (a readback heap can't be one); starts in COMMON, promoted by each use
        if (output)
        {
          props = {D3D12_HEAP_TYPE_CUSTOM, D3D12_CPU_PAGE_PROPERTY_WRITE_BACK, D3D12_MEMORY_POOL_L0};
          bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
          initial = D3D12_RESOURCE_STATE_COMMON;
        }

        auto b = std::make_shared<D3D12Buffer>();

        if (FAILED(device_->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &bd, initial, nullptr, IID_PPV_ARGS(&b->resource))))
          return nullptr;

        b->size = size;
        b->heap = heap;

        if (heap != HeapType::kReadback)
          b->gpu = b->resource->GetGPUVirtualAddress();

        if (heap == HeapType::kUpload && FAILED(b->resource->Map(0, nullptr, reinterpret_cast<void **>(&b->cpu))))
          return nullptr;

        // (what kernels may read or write: known by address)
        if (heap == HeapType::kUpload || output)
        {
          std::lock_guard lock(buffers_mutex_);
          b->owner = this;
          b->alive = alive_;
          buffers_[b->gpu] = b.get();
        }

        return b;
      }

      uint64_t TextureBytes(const D3D12_RESOURCE_DESC &desc) override { return device_->GetResourceAllocationInfo(0, 1, &desc).SizeInBytes; }

      void Footprints(const D3D12_RESOURCE_DESC &desc, uint32_t first, uint32_t count, D3D12_PLACED_SUBRESOURCE_FOOTPRINT *footprints, uint32_t *rows, uint64_t *row_bytes, uint64_t *total) override
      {
        device_->GetCopyableFootprints(&desc, first, count, 0, footprints, rows, row_bytes, total);
      }

      bool SupportsSamples(DXGI_FORMAT format, uint32_t samples) override
      {
        D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS q = {};
        q.Format = format;
        q.SampleCount = samples;
        return SUCCEEDED(device_->CheckFeatureSupport(D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &q, sizeof(q))) && q.NumQualityLevels > 0;
      }

      bool CreateTables(TableSizes &sizes) override
      {
        auto heap = [&](D3D12_DESCRIPTOR_HEAP_TYPE type, uint32_t count, bool visible, ComPtr<ID3D12DescriptorHeap> &out, uint32_t &increment)
        {
          D3D12_DESCRIPTOR_HEAP_DESC hd = {};
          hd.Type = type;
          hd.NumDescriptors = std::max(count, 1u);
          hd.Flags = visible ? D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE : D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
          increment = device_->GetDescriptorHandleIncrementSize(type);
          return SUCCEEDED(device_->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&out)));
        };

        // (compute's read and writable tables after the renderer's views: the draw shaders index from the heap's start)
        compute_base_ = sizes.srv;
        const uint32_t compute = compute_supported_ ? kComputeSrvs + kComputeUavs : 0;

        if (!heap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, sizes.srv + compute, true, srv_heap_, srv_size_) || !heap(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, sizes.sampler, true, sampler_heap_, sampler_size_) ||
            !heap(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, sizes.rtv, false, rtv_heap_, rtv_size_) || !heap(D3D12_DESCRIPTOR_HEAP_TYPE_DSV, sizes.dsv, false, dsv_heap_, dsv_size_))
          return false;

        // (binding tier 2: a UAV table's every descriptor must be valid)
        for (uint32_t i = 0; compute && i < kComputeUavs; ++i)
        {
          D3D12_UNORDERED_ACCESS_VIEW_DESC ud = {};
          ud.Format = DXGI_FORMAT_R32_TYPELESS;
          ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
          ud.Buffer.NumElements = 1;
          ud.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
          device_->CreateUnorderedAccessView(nullptr, nullptr, &ud, Cpu(srv_heap_.Get(), srv_size_, compute_base_ + kComputeSrvs + i));
        }

        return true;
      }

      void WriteSrv(uint32_t slot, Texture &texture, const D3D12_SHADER_RESOURCE_VIEW_DESC &desc) override
      {
        device_->CreateShaderResourceView(static_cast<D3D12Texture &>(texture).resource.Get(), &desc, Cpu(srv_heap_.Get(), srv_size_, slot));
      }

      void WriteSampler(uint32_t slot, const D3D12_SAMPLER_DESC &desc) override
      {
        device_->CreateSampler(&desc, Cpu(sampler_heap_.Get(), sampler_size_, slot));
      }

      void WriteRtv(uint32_t slot, Texture &texture, const D3D12_RENDER_TARGET_VIEW_DESC *desc) override
      {
        device_->CreateRenderTargetView(static_cast<D3D12Texture &>(texture).resource.Get(), desc, Rtv(slot));
      }

      void WriteDsv(uint32_t slot, Texture &texture, const D3D12_DEPTH_STENCIL_VIEW_DESC *desc) override
      {
        device_->CreateDepthStencilView(static_cast<D3D12Texture &>(texture).resource.Get(), desc, Dsv(slot));
      }

      bool CreateLayouts() override
      {
        if (!CreateDrawRoot() || !CreateBlitRoot())
          return false;

        CreateCompute();
        return true;
      }

      PipelineRef CreatePipeline(const PipelineDesc &desc, int32_t *error) override
      {
        std::vector<D3D12_INPUT_ELEMENT_DESC> layout;
        const D3D12_GRAPHICS_PIPELINE_STATE_DESC d = Translate(desc, layout);
        auto p = std::make_shared<D3D12Pipeline>();
        const HRESULT hr = device_->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&p->pso));

        if (error)
          *error = int32_t(hr);

        return SUCCEEDED(hr) ? p : nullptr;
      }

      std::unique_ptr<PipelineCache> OpenPipelineCache(const std::filesystem::path &path) override;

      TimestampPoolRef CreateTimestampPool(uint32_t count) override
      {
        D3D12_QUERY_HEAP_DESC qd = {};
        qd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
        qd.Count = count;
        auto p = std::make_shared<D3D12TimestampPool>();

        if (FAILED(device_->CreateQueryHeap(&qd, IID_PPV_ARGS(&p->heap))))
          return nullptr;

        return p;
      }

      uint64_t TimestampFrequency() override
      {
        uint64_t f = 0;
        return SUCCEEDED(queue_->GetTimestampFrequency(&f)) ? f : 0;
      }

      std::unique_ptr<CommandList> CreateCommandList(uint32_t slots) override
      {
        auto l = std::make_unique<D3D12CommandList>(*this);
        return l->Create(slots) ? std::move(l) : nullptr;
      }

      uint64_t Submit(CommandList &list, CommandList *first) override
      {
        ID3D12CommandList *lists[2];
        UINT n = 0;

        if (first)
          lists[n++] = static_cast<D3D12CommandList &>(*first).list();

        lists[n++] = static_cast<D3D12CommandList &>(list).list();
        queue_->ExecuteCommandLists(n, lists);
        const uint64_t value = ++fence_value_;
        queue_->Signal(fence_.Get(), value);
        return value;
      }

      uint64_t CompletedFence() override { return fence_->GetCompletedValue(); }

      void WaitFence(uint64_t value) override
      {
        if (!value || fence_->GetCompletedValue() >= value)
          return;

        if (SUCCEEDED(fence_->SetEventOnCompletion(value, event_)))
          WaitForSingleObject(event_, INFINITE);
      }

      uint64_t LastSubmitted() const override { return fence_value_; }

      // For the command list
      D3D12_CPU_DESCRIPTOR_HANDLE Rtv(uint32_t slot) const { return Cpu(rtv_heap_.Get(), rtv_size_, slot); }
      D3D12_CPU_DESCRIPTOR_HANDLE Dsv(uint32_t slot) const { return Cpu(dsv_heap_.Get(), dsv_size_, slot); }

      D3D12_GPU_DESCRIPTOR_HANDLE SrvGpu(uint32_t slot) const
      {
        D3D12_GPU_DESCRIPTOR_HANDLE h = srv_heap_->GetGPUDescriptorHandleForHeapStart();
        h.ptr += size_t(slot) * srv_size_;
        return h;
      }

      ID3D12DescriptorHeap *srv_heap() const { return srv_heap_.Get(); }
      ID3D12DescriptorHeap *sampler_heap() const { return sampler_heap_.Get(); }
      ID3D12RootSignature *root(Layout layout) const { return layout == Layout::kDraw ? draw_root_.Get() : blit_root_.Get(); }
      ID3D12Device *device() const { return device_; }
      ID3D12CommandQueue *queue() const { return queue_; }

      D3D12_GRAPHICS_PIPELINE_STATE_DESC Translate(const PipelineDesc &desc, std::vector<D3D12_INPUT_ELEMENT_DESC> &layout) const
      {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC d = {};
        d.pRootSignature = root(desc.layout);
        d.VS = {desc.vs.data, desc.vs.size};

        if (desc.ps)
          d.PS = {desc.ps.data, desc.ps.size};

        d.BlendState = desc.blend;
        d.SampleMask = UINT_MAX;
        d.RasterizerState = desc.raster;
        d.DepthStencilState = desc.depth;
        layout.clear();

        for (const InputElement &e : desc.inputs)
          layout.push_back(e.d3d);

        d.InputLayout = {layout.data(), UINT(layout.size())};
        d.IBStripCutValue = desc.strip_cut;
        d.PrimitiveTopologyType = desc.topology;

        if (desc.rtv != DXGI_FORMAT_UNKNOWN)
        {
          d.NumRenderTargets = 1;
          d.RTVFormats[0] = desc.rtv;
        }

        d.DSVFormat = desc.dsv;
        d.SampleDesc.Count = desc.samples;
        return d;
      }

    private:
      static D3D12_CPU_DESCRIPTOR_HANDLE Cpu(ID3D12DescriptorHeap *heap, uint32_t increment, uint32_t slot)
      {
        D3D12_CPU_DESCRIPTOR_HANDLE h = heap->GetCPUDescriptorHandleForHeapStart();
        h.ptr += size_t(slot) * increment;
        return h;
      }

      bool Serialize(const D3D12_ROOT_SIGNATURE_DESC &rs, ComPtr<ID3D12RootSignature> &out)
      {
        ComPtr<ID3DBlob> blob, error;

        if (FAILED(D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error)))
        {
          if (error)
            REXLOG_ERROR("[sst-native] root signature: {}", std::string(static_cast<const char *>(error->GetBufferPointer()), error->GetBufferSize()));

          return false;
        }

        return SUCCEEDED(device_->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&out)));
      }

      // XenosRecomp's D3D12 layout: root CBVs b0-b2 space4 (VS / PS / shared constants), b3-b4 space4 (VS / PS constants as arrays), SRV tables t0 spaces 0-2 (2D / 3D / cube), samplers s0 space3
      bool CreateDrawRoot()
      {
        D3D12_ROOT_PARAMETER params[9] = {};

        for (UINT i = 0; i < 5; ++i)
        {
          params[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
          params[i].Descriptor.ShaderRegister = i;
          params[i].Descriptor.RegisterSpace = 4;
          params[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        }

        D3D12_DESCRIPTOR_RANGE ranges[4] = {};

        for (UINT i = 0; i < 4; ++i)
        {
          ranges[i].RangeType = i < 3 ? D3D12_DESCRIPTOR_RANGE_TYPE_SRV : D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
          ranges[i].NumDescriptors = UINT_MAX; // unbounded (resource binding tier 2+)
          ranges[i].BaseShaderRegister = 0;
          ranges[i].RegisterSpace = i;
          ranges[i].OffsetInDescriptorsFromTableStart = 0;
          D3D12_ROOT_PARAMETER &p = params[5 + i];
          p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
          p.DescriptorTable.NumDescriptorRanges = 1;
          p.DescriptorTable.pDescriptorRanges = &ranges[i];
          p.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        }

        D3D12_ROOT_SIGNATURE_DESC rs = {};
        rs.NumParameters = 9;
        rs.pParameters = params;
        rs.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT | D3D12_ROOT_SIGNATURE_FLAG_ALLOW_STREAM_OUTPUT; // F9 capture
        return Serialize(rs, draw_root_);
      }

      // Compute (memexport_gpu_kernel.h's D3D12 prelude): 0 root SRV t0 (parameters), 1 / 2 root UAVs u0 / u1 (output, counters), 3 the read table (t0 space1, unbounded), 4 the writable table (u0 space1)
      void CreateCompute()
      {
        if (!compute_supported_ || !srv_heap_)
          return;

        const D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, UINT_MAX, 0, 1, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, kComputeUavs, 0, 1, 0}};
        D3D12_ROOT_PARAMETER params[5] = {};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        params[2].Descriptor.ShaderRegister = 1;

        for (UINT i = 0; i < 2; ++i)
        {
          params[3 + i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
          params[3 + i].DescriptorTable = {1, &ranges[i]};
        }

        D3D12_ROOT_SIGNATURE_DESC rs = {};
        rs.NumParameters = 5;
        rs.pParameters = params;

        if (!Serialize(rs, compute_root_))
          return;

        // (the pipelines live until the device: released with kernels_ once the GPU is idle)
        kernels_ = std::make_unique<HlslKernels>(ShaderFormat::kDxil, "D3D12", [this](const std::vector<uint8_t> &code, const std::string &, std::string &error) -> std::shared_ptr<void>
                                                 {
          D3D12_COMPUTE_PIPELINE_STATE_DESC d = {};
          d.pRootSignature = compute_root_.Get();
          d.CS = {code.data(), code.size()};
          ID3D12PipelineState *pso = nullptr;
          const HRESULT hr = device_->CreateComputePipelineState(&d, IID_PPV_ARGS(&pso));

          if (FAILED(hr))
          {
            char text[96];
            std::snprintf(text, sizeof(text), "CreateComputePipelineState failed (%08X; is dxil.dll next to the exe?)", uint32_t(hr));
            error = text;
            return nullptr;
          }

          return std::shared_ptr<void>(pso, [](void *p) { static_cast<ID3D12PipelineState *>(p)->Release(); }); });
      }

      struct SlotPool
      {
        uint32_t count = 0, next = 0;
        std::vector<uint32_t> free;
        std::vector<std::pair<uint64_t, uint32_t>> retired; // (reusable once the fence reaches .first)
      };

      uint32_t TakeSlot(SlotPool &pool)
      {
        const uint64_t done = fence_->GetCompletedValue();

        for (auto it = pool.retired.begin(); it != pool.retired.end();)
        {
          if (it->first <= done)
          {
            pool.free.push_back(it->second);
            it = pool.retired.erase(it);
          }
          else
          {
            ++it;
          }
        }

        if (!pool.free.empty())
        {
          const uint32_t slot = pool.free.back();
          pool.free.pop_back();
          return slot;
        }

        return pool.next < pool.count ? pool.next++ : UINT32_MAX;
      }

      // A raw view of the whole buffer at its slot (buffers_mutex_ held)
      void WriteComputeView(const D3D12Buffer &b, bool rw)
      {
        const UINT words = UINT(std::min<uint64_t>(b.size / 4, 1u << 27));

        if (rw)
        {
          D3D12_UNORDERED_ACCESS_VIEW_DESC ud = {};
          ud.Format = DXGI_FORMAT_R32_TYPELESS;
          ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
          ud.Buffer.NumElements = words;
          ud.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
          device_->CreateUnorderedAccessView(b.resource.Get(), nullptr, &ud, Cpu(srv_heap_.Get(), srv_size_, compute_base_ + kComputeSrvs + b.uav));
          return;
        }

        D3D12_SHADER_RESOURCE_VIEW_DESC sd = {};
        sd.Format = DXGI_FORMAT_R32_TYPELESS;
        sd.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Buffer.NumElements = words;
        sd.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        device_->CreateShaderResourceView(b.resource.Get(), &sd, Cpu(srv_heap_.Get(), srv_size_, compute_base_ + b.srv));
      }

      // The buffer holding `address` (buffers_mutex_ held)
      D3D12Buffer *Find(GpuAddress address)
      {
        auto it = buffers_.upper_bound(address);

        if (it == buffers_.begin())
          return nullptr;

        --it;
        return address < it->first + it->second->size ? it->second : nullptr;
      }

      // b0 = 8 root constants (source offset, flags, gamma; FXAA source rect), t0 = source, s0 = linear clamp
      bool CreateBlitRoot()
      {
        D3D12_DESCRIPTOR_RANGE range = {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
        D3D12_ROOT_PARAMETER params[2] = {};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants = {0, 0, 8};
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable = {1, &range};
        params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_STATIC_SAMPLER_DESC linear = {};
        linear.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        linear.AddressU = linear.AddressV = linear.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        linear.MaxLOD = D3D12_FLOAT32_MAX;
        linear.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_ROOT_SIGNATURE_DESC rs = {};
        rs.NumParameters = 2;
        rs.pParameters = params;
        rs.NumStaticSamplers = 1;
        rs.pStaticSamplers = &linear;
        return Serialize(rs, blit_root_);
      }

      const rex::gpu::d3d12::D3D12Provider &provider_;
      ID3D12Device *device_;
      ID3D12CommandQueue *queue_;
      ComPtr<ID3D12Fence> fence_;
      HANDLE event_ = nullptr;
      std::atomic<uint64_t> fence_value_{0};
      ComPtr<ID3D12DescriptorHeap> srv_heap_, sampler_heap_, rtv_heap_, dsv_heap_;
      uint32_t srv_size_ = 0, sampler_size_ = 0, rtv_size_ = 0, dsv_size_ = 0;
      ComPtr<ID3D12RootSignature> draw_root_, blit_root_;

      // Compute: kernels' descriptors (8192 read, 32 writable: binding tier 2 allows 64 UAVs a stage), buffers by address
      static constexpr uint32_t kComputeSrvs = 8192, kComputeUavs = 32;
      bool compute_supported_ = false;
      uint32_t compute_base_ = 0;
      ComPtr<ID3D12RootSignature> compute_root_;
      std::mutex buffers_mutex_;
      std::map<GpuAddress, D3D12Buffer *> buffers_;
      SlotPool srv_slots_{kComputeSrvs, 1}, uav_slots_{kComputeUavs}; // (read slot 0 unused: its offset 0 would encode as 0, "no address")
      std::unordered_set<ID3D12Resource *> uavs_;                     // (promoted to UAVs since the last list's end)
      std::atomic<bool> slots_full_logged_{false};
      const std::shared_ptr<std::atomic<bool>> alive_ = std::make_shared<std::atomic<bool>>(true);
      std::unique_ptr<HlslKernels> kernels_;
    };

    D3D12Buffer::~D3D12Buffer()
    {
      if (owner && *alive)
        owner->ForgetBuffer(this);
    }

    bool D3D12CommandList::Create(uint32_t slots)
    {
      allocators_.resize(slots);

      for (auto &a : allocators_)
      {
        if (FAILED(device_.device()->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&a))))
          return false;
      }

      if (FAILED(device_.device()->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocators_[0].Get(), nullptr, IID_PPV_ARGS(&list_))))
        return false;

      list_->Close();
      return true;
    }

    void D3D12CommandList::Begin(uint32_t slot, std::string_view name)
    {
      ID3D12CommandAllocator *a = allocators_[slot % allocators_.size()].Get();
      a->Reset();
      list_->Reset(a, nullptr);
      dispatched_ = false;

      if (!name.empty())
        list_->SetName(Wide(name).c_str());

      if (device_.srv_heap())
      {
        ID3D12DescriptorHeap *heaps[] = {device_.srv_heap(), device_.sampler_heap()};
        list_->SetDescriptorHeaps(2, heaps);
      }
    }

    void D3D12CommandList::End()
    {
      // Compute output read later (vertices, copies, the next frames' kernels): back to COMMON, from which each use promotes it
      if (dispatched_)
      {
        std::vector<D3D12_RESOURCE_BARRIER> barriers;

        for (ID3D12Resource *r : device_.TakeUavs())
          barriers.push_back(Transition(r, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON));

        if (!barriers.empty())
          list_->ResourceBarrier(UINT(barriers.size()), barriers.data());

        dispatched_ = false;
      }

      list_->Close();
    }

    // The kernels' buffers (memexport_gpu_kernel.h): 0 parameters (root SRV); memexport's 2 output and 3 counters, the vertex decode's 1 output (root UAVs). Memexport's 1 (its old input) is unused
    void D3D12CommandList::Dispatch(void *kernel, const GpuAddress *buffers, uint32_t count, uint32_t threads, bool barrier)
    {
      if (!kernel || !threads || count < 2 || count > 4)
        return;

      const GpuAddress output = buffers[count >= 3 ? 2 : 1], stats = count >= 4 ? buffers[3] : output;

      if (!device_.NoteUav(output) || !device_.NoteUav(stats))
        return;

      if (!dispatched_)
      {
        list_->SetComputeRootSignature(device_.compute_root());
        list_->SetComputeRootDescriptorTable(3, device_.compute_srvs());
        list_->SetComputeRootDescriptorTable(4, device_.compute_uavs());
      }
      else if (barrier)
      {
        D3D12_RESOURCE_BARRIER b = {};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV; // (every UAV: a dispatch reading an earlier one's output)
        list_->ResourceBarrier(1, &b);
      }

      dispatched_ = true;
      list_->SetPipelineState(static_cast<ID3D12PipelineState *>(kernel));
      list_->SetComputeRootShaderResourceView(0, buffers[0]);
      list_->SetComputeRootUnorderedAccessView(1, output);
      list_->SetComputeRootUnorderedAccessView(2, stats);
      list_->Dispatch((threads + 63) / 64, 1, 1);
    }

    void D3D12CommandList::ClearRtv(uint32_t rtv, const float color[4], const D3D12_RECT *rects, uint32_t rect_count)
    {
      list_->ClearRenderTargetView(device_.Rtv(rtv), color, rect_count, rect_count ? rects : nullptr);
    }

    void D3D12CommandList::ClearDsv(uint32_t dsv, D3D12_CLEAR_FLAGS flags, float depth, uint8_t stencil, const D3D12_RECT *rects, uint32_t rect_count)
    {
      list_->ClearDepthStencilView(device_.Dsv(dsv), flags, depth, stencil, rect_count, rect_count ? rects : nullptr);
    }

    void D3D12CommandList::SetTargets(uint32_t rtv, uint32_t dsv)
    {
      const D3D12_CPU_DESCRIPTOR_HANDLE r = rtv != kNoView ? device_.Rtv(rtv) : D3D12_CPU_DESCRIPTOR_HANDLE{};
      const D3D12_CPU_DESCRIPTOR_HANDLE d = dsv != kNoView ? device_.Dsv(dsv) : D3D12_CPU_DESCRIPTOR_HANDLE{};
      list_->OMSetRenderTargets(rtv != kNoView ? 1 : 0, rtv != kNoView ? &r : nullptr, FALSE, dsv != kNoView ? &d : nullptr);
    }

    void D3D12CommandList::SetLayout(Layout layout)
    {
      list_->SetGraphicsRootSignature(device_.root(layout));

      if (layout == Layout::kDraw)
      {
        // (every table starts at the heap's start: the shaders index the whole heap)
        for (UINT i = 0; i < 3; ++i)
          list_->SetGraphicsRootDescriptorTable(5 + i, device_.srv_heap()->GetGPUDescriptorHandleForHeapStart());

        list_->SetGraphicsRootDescriptorTable(8, device_.sampler_heap()->GetGPUDescriptorHandleForHeapStart());
      }
    }

    void D3D12CommandList::SetDrawConstants(GpuAddress vs, GpuAddress ps, GpuAddress shared)
    {
      // Root parameters: 0 VS constants, 1 PS constants, 2 shared, 3 / 4 the VS / PS constants as raw arrays
      list_->SetGraphicsRootConstantBufferView(0, vs);
      list_->SetGraphicsRootConstantBufferView(3, vs);
      list_->SetGraphicsRootConstantBufferView(1, ps);
      list_->SetGraphicsRootConstantBufferView(4, ps);
      list_->SetGraphicsRootConstantBufferView(2, shared);
    }

    void D3D12CommandList::SetBlitSource(uint32_t srv)
    {
      list_->SetGraphicsRootDescriptorTable(1, device_.SrvGpu(srv));
    }

    // ID3D12PipelineLibrary in a file (cache/pipelines*.bin). Rejected files (another driver) are replaced
    class D3D12PipelineCache final : public PipelineCache
    {
    public:
      D3D12PipelineCache(D3D12Device &device, std::filesystem::path path) : device_(device), path_(std::move(path)) {}

      bool Open()
      {
        ComPtr<ID3D12Device1> device1;

        if (FAILED(device_.device()->QueryInterface(IID_PPV_ARGS(&device1))))
          return false;

        {
          std::ifstream in(path_, std::ios::binary);

          if (in)
            blob_.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        }

        HRESULT hr = E_FAIL;

        if (!blob_.empty())
        {
          hr = device1->CreatePipelineLibrary(blob_.data(), blob_.size(), IID_PPV_ARGS(&library_));

          if (FAILED(hr))
            REXLOG_INFO("[sst-native] pipeline cache {} not usable ({:08X}: new driver?); starting a new one", path_.string(), uint32_t(hr));
        }

        if (!library_)
        {
          blob_.clear();
          hr = device1->CreatePipelineLibrary(nullptr, 0, IID_PPV_ARGS(&library_));

          if (FAILED(hr))
          {
            library_.Reset();
            REXLOG_WARN("[sst-native] pipeline cache unavailable ({:08X})", uint32_t(hr));
            return false;
          }
        }

        file_bytes_ = blob_.size();
        REXLOG_INFO("[sst-native] pipeline cache: {} ({} KB)", path_.string(), blob_.size() >> 10);
        return true;
      }

      PipelineRef Load(const std::wstring &name, const PipelineDesc &desc) override
      {
        std::vector<D3D12_INPUT_ELEMENT_DESC> layout;
        const D3D12_GRAPHICS_PIPELINE_STATE_DESC d = device_.Translate(desc, layout);
        auto p = std::make_shared<D3D12Pipeline>();
        std::lock_guard lock(mutex_);

        if (FAILED(library_->LoadGraphicsPipeline(name.c_str(), &d, IID_PPV_ARGS(&p->pso))))
          return nullptr;

        return p;
      }

      PipelineRef Create(const std::wstring &name, const PipelineDesc &desc, int32_t *error) override
      {
        std::vector<D3D12_INPUT_ELEMENT_DESC> layout;
        const D3D12_GRAPHICS_PIPELINE_STATE_DESC d = device_.Translate(desc, layout);
        auto p = std::make_shared<D3D12Pipeline>();
        const HRESULT hr = device_.device()->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&p->pso));

        if (error)
          *error = int32_t(hr);

        if (FAILED(hr))
          return nullptr;

        std::lock_guard lock(mutex_);

        if (SUCCEEDED(library_->StorePipeline(name.c_str(), p->pso.Get())))
          dirty_ = true;

        return p;
      }

      size_t Save() override
      {
        std::vector<uint8_t> data;

        {
          std::lock_guard lock(mutex_);

          if (!dirty_)
            return 0;

          dirty_ = false;
          data.resize(library_->GetSerializedSize());

          if (data.empty() || FAILED(library_->Serialize(data.data(), data.size())))
            return 0;
        }

        std::error_code ec;
        std::filesystem::create_directories(path_.parent_path(), ec);
        const auto tmp = std::filesystem::path(path_).concat(".tmp");

        {
          std::ofstream out(tmp, std::ios::binary | std::ios::trunc);

          if (!out)
            return 0;

          out.write(reinterpret_cast<const char *>(data.data()), std::streamsize(data.size()));

          if (!out)
            return 0;
        }

        std::filesystem::rename(tmp, path_, ec);
        return ec ? 0 : data.size();
      }

      bool Dirty() const override
      {
        std::lock_guard lock(mutex_);
        return dirty_;
      }

      size_t FileBytes() const override { return file_bytes_; }

    private:
      D3D12Device &device_;
      std::filesystem::path path_;
      ComPtr<ID3D12PipelineLibrary> library_;
      std::vector<uint8_t> blob_; // must outlive the library
      mutable std::mutex mutex_;
      bool dirty_ = false;
      size_t file_bytes_ = 0;
    };

    std::unique_ptr<PipelineCache> D3D12Device::OpenPipelineCache(const std::filesystem::path &path)
    {
      auto cache = std::make_unique<D3D12PipelineCache>(*this, path);
      return cache->Open() ? std::move(cache) : nullptr;
    }
  }

  std::unique_ptr<Device> CreateDevice(const rex::gpu::d3d12::D3D12Provider &provider)
  {
    auto device = std::make_unique<D3D12Device>(provider);
    return device->Initialize() ? std::move(device) : nullptr;
  }

  ID3D12Device *NativeDevice(Device &device)
  {
    auto *d = dynamic_cast<D3D12Device *>(&device);
    return d ? d->device() : nullptr;
  }

  ID3D12CommandQueue *NativeQueue(Device &device)
  {
    auto *d = dynamic_cast<D3D12Device *>(&device);
    return d ? d->queue() : nullptr;
  }

  ID3D12GraphicsCommandList *NativeList(CommandList &list)
  {
    auto *l = dynamic_cast<D3D12CommandList *>(&list);
    return l ? l->list() : nullptr;
  }

  ID3D12Resource *NativeResource(Texture &texture)
  {
    auto *t = dynamic_cast<D3D12Texture *>(&texture);
    return t ? t->resource.Get() : nullptr;
  }

  ID3D12Resource *NativeResource(Buffer &buffer)
  {
    auto *b = dynamic_cast<D3D12Buffer *>(&buffer);
    return b ? b->resource.Get() : nullptr;
  }

  ID3D12RootSignature *NativeRootSignature(Device &device, Layout layout)
  {
    auto *d = dynamic_cast<D3D12Device *>(&device);
    return d ? d->root(layout) : nullptr;
  }
}
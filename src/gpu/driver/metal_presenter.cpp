// SST Metal provider and presenter (iOS, Apple silicon Macs)

#include "metal_presenter.h"

#include "gpu/app_background.h"

#include <rex/logging/log_category.h>
#include "gpu/xenos/host/surface.h"

#include <Foundation/Foundation.hpp>
#include <Metal/Metal.hpp>

#include <CoreGraphics/CGGeometry.h>
#include <objc/message.h>
#include <objc/runtime.h>

#include "platform/cvars.h"

#include <TargetConditionals.h>

#include <algorithm>
#include <span>

SST_CVAR_DECLARE(bool, vsync);

SST_CVAR(bool, metal_paint_direct, true, "Metal (battery): the presenter paints the renderer's finished frame itself instead of a copy of it made at each swap (one full-screen copy a frame less: ~10 MB read and ~10 MB written at 1080P). The renderer keeps the two frames shown last untouched");

namespace sst::gpu::metal
{
  namespace
  {
    // CAMetalLayer / CAMetalDrawable messages (not covered by metal-cpp)
    template <typename R, typename... Args>
    R Send(const void *object, const char *selector, Args... args)
    {
      return reinterpret_cast<R (*)(const void *, SEL, Args...)>(objc_msgSend)(object, sel_registerName(selector), args...);
    }

    MTL::Device *Dev(void *p) { return static_cast<MTL::Device *>(p); }
    MTL::CommandQueue *Queue(void *p) { return static_cast<MTL::CommandQueue *>(p); }
    MTL::Texture *Tex(void *p) { return static_cast<MTL::Texture *>(p); }

    // Draw one triangle over the viewport with bilinear sampling
    constexpr const char *kPaintShader = R"(
#include <metal_stdlib>
using namespace metal;

struct PaintVertex
{
  float4 position [[position]];
  float2 uv;
};

vertex PaintVertex paint_vs(uint id [[vertex_id]])
{
  const float2 p = float2(float((id << 1) & 2), float(id & 2));
  PaintVertex v;
  v.position = float4(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, 0.0, 1.0);
  v.uv = p;
  return v;
}

fragment float4 paint_fs(PaintVertex v [[stage_in]], texture2d<float> image [[texture(0)]], sampler linear [[sampler(0)]])
{
  return float4(image.sample(linear, v.uv).rgb, 1.0);
}
)";

    // Window drawable format
    constexpr MTL::PixelFormat kDrawableFormat = MTL::PixelFormatBGRA8Unorm;

    std::string ErrorText(NS::Error *error)
    {
      return error && error->localizedDescription() ? error->localizedDescription()->utf8String() : "unknown error";
    }
  }

  // No-op overlay drawer with size-only textures
  namespace
  {
    class NullOverlayTexture final : public rex::gpu::OverlayTexture
    {
    public:
      NullOverlayTexture(uint32_t width, uint32_t height) : OverlayTexture(width, height) {}
    };

    class NullOverlayDrawer final : public rex::gpu::OverlayDrawer
    {
    public:
      rex::Result<std::unique_ptr<rex::gpu::OverlayTexture>> CreateTexture(uint32_t width, uint32_t height, rex::gpu::OverlayTextureFilter, bool, std::span<const uint8_t>) override
      {
        return std::unique_ptr<rex::gpu::OverlayTexture>(std::make_unique<NullOverlayTexture>(width, height));
      }

      void BeginBatch(const rex::gpu::OverlayBatch &) override {}
      void Draw(const rex::gpu::OverlayDraw &) override {}
      void EndBatch() override {}
    };
  }

  std::unique_ptr<rex::gpu::OverlayDrawer> MetalProvider::CreateImmediateDrawer()
  {
    return std::make_unique<NullOverlayDrawer>();
  }

  // Provider

  std::unique_ptr<MetalProvider> MetalProvider::Create()
  {
    NS::AutoreleasePool *pool = NS::AutoreleasePool::alloc()->init();
    MTL::Device *device = MTL::CreateSystemDefaultDevice();

    if (!device)
    {
      pool->release();
      REXLOG_ERROR("[sst-gpu] Metal: no Metal device");
      return nullptr;
    }

    MTL::CommandQueue *queue = device->newCommandQueue();

    if (!queue)
    {
      device->release();
      pool->release();
      REXLOG_ERROR("[sst-gpu] Metal: couldn't make a command queue");
      return nullptr;
    }

    queue->setLabel(NS::String::string("sst", NS::UTF8StringEncoding));
    std::unique_ptr<MetalProvider> provider(new MetalProvider());
    provider->device_ = device;
    provider->queue_ = queue;
    provider->device_name_ = device->name() ? device->name()->utf8String() : "Apple GPU";
    pool->release();
    REXLOG_INFO("[sst-gpu] Metal: {}", provider->device_name_);
    return provider;
  }

  bool MetalProvider::CanRunRenderer(std::string *why) const
  {
    auto fail = [&](const char *reason)
    {
      if (why)
        *why = reason;

      return false;
    };

    MTL::Device *device = Dev(device_);

    if (!device)
      return fail("no Metal device");

    // (The same checks as the renderer's Dev::Initialize, made before the presenter exists so the Mac can still choose Vulkan)
    if (!device->supportsFamily(MTL::GPUFamilyMetal3))
      return fail("the GPU isn't Metal 3");

    if (!device->supportsFamily(MTL::GPUFamilyApple7))
      return fail("not an Apple GPU - the Metal renderer is built for Apple silicon");

    if (!class_respondsToSelector(object_getClass(reinterpret_cast<id>(device)), sel_registerName("newResidencySetWithDescriptor:error:")))
      return fail("no Metal residency sets - macOS 15 or newer is needed");

    return true;
  }

  MetalProvider::~MetalProvider()
  {
    if (queue_)
      Queue(queue_)->release();

    if (device_)
      Dev(device_)->release();
  }

  std::unique_ptr<rex::gpu::Presenter> MetalProvider::CreatePresenter(const rex::gpu::XenosGraphicsDriverBase &driver, rex::gpu::Presenter::HostGPULossCallback host_gpu_loss_callback)
  {
    auto presenter = std::make_unique<MetalPresenter>(std::move(host_gpu_loss_callback), driver, device_, queue_);

    if (!presenter->Initialize())
      return nullptr;

    return presenter;
  }

  // Guest output refresh

  bool MetalGuestOutputRefreshContext::Copy(void *texture)
  {
    MTL::Texture *source = Tex(texture);

    if (!source)
      return false;

    // Use the renderer frame directly; the last two presented frames stay untouched and the shared queue orders painting after rendering
    if (sst::cvars::metal_paint_direct.Get())
    {
      presenter_.SetGuestOutputTexture(mailbox_index_, source);
      SetIs8bpc(true);
      return true;
    }

    NS::AutoreleasePool *pool = NS::AutoreleasePool::alloc()->init();
    const uint32_t w = uint32_t(source->width()), h = uint32_t(source->height());
    MTL::Texture *target = Tex(presenter_.GuestOutputTexture(mailbox_index_, w, h, uint64_t(source->pixelFormat())));
    bool ok = false;

    if (target)
    {
      MTL::CommandBuffer *cb = Queue(presenter_.queue_)->commandBuffer();
      MTL::BlitCommandEncoder *blit = cb->blitCommandEncoder();
      blit->copyFromTexture(source, target);
      blit->endEncoding();

      {
        const background::SubmitScope gate; // Block GPU submissions in the iOS background (gpu/app_background.h)
        cb->commit();
      }
      ok = true;
    }

    pool->release();

    // 10-bit UNORM frames contain only 8-bit channel data
    SetIs8bpc(true);
    return ok;
  }

  bool MetalGuestOutputRefreshContext::Clear(const float rgba[4])
  {
    NS::AutoreleasePool *pool = NS::AutoreleasePool::alloc()->init();
    MTL::Texture *target = Tex(presenter_.GuestOutputTexture(mailbox_index_, width_, height_, uint64_t(MTL::PixelFormatRGBA8Unorm)));
    bool ok = false;

    if (target)
    {
      MTL::RenderPassDescriptor *rp = MTL::RenderPassDescriptor::renderPassDescriptor();
      auto *color = rp->colorAttachments()->object(0);
      color->setTexture(target);
      color->setLoadAction(MTL::LoadActionClear);
      color->setStoreAction(MTL::StoreActionStore);
      color->setClearColor(MTL::ClearColor(rgba[0], rgba[1], rgba[2], rgba[3]));
      MTL::CommandBuffer *cb = Queue(presenter_.queue_)->commandBuffer();
      cb->renderCommandEncoder(rp)->endEncoding();

      {
        const background::SubmitScope gate;
        cb->commit();
      }
      ok = true;
    }

    pool->release();
    SetIs8bpc(true);
    return ok;
  }

  // Presenter

  MetalPresenter::MetalPresenter(HostGPULossCallback host_gpu_loss_callback, const rex::gpu::XenosGraphicsDriverBase &driver, void *device, void *queue) : Presenter(std::move(host_gpu_loss_callback), driver), device_(device), queue_(queue) {}

  MetalPresenter::~MetalPresenter()
  {
    // Release remaining resources after window disconnect
    if (layer_)
      Send<void>(layer_, "release");

    for (void *&t : textures_)
    {
      if (t)
        Tex(t)->release();

      t = nullptr;
    }

    if (pipeline_)
      static_cast<MTL::RenderPipelineState *>(pipeline_)->release();

    if (sampler_)
      static_cast<MTL::SamplerState *>(sampler_)->release();
  }

  bool MetalPresenter::Initialize()
  {
    NS::AutoreleasePool *pool = NS::AutoreleasePool::alloc()->init();
    NS::Error *error = nullptr;
    MTL::Library *library = Dev(device_)->newLibrary(NS::String::string(kPaintShader, NS::UTF8StringEncoding), nullptr, &error);

    if (!library)
    {
      REXLOG_ERROR("[sst-gpu] Metal presenter: the paint shader didn't compile: {}", ErrorText(error));
      pool->release();
      return false;
    }

    MTL::Function *vs = library->newFunction(NS::String::string("paint_vs", NS::UTF8StringEncoding));
    MTL::Function *fs = library->newFunction(NS::String::string("paint_fs", NS::UTF8StringEncoding));
    MTL::RenderPipelineDescriptor *desc = MTL::RenderPipelineDescriptor::alloc()->init();
    desc->setVertexFunction(vs);
    desc->setFragmentFunction(fs);
    desc->colorAttachments()->object(0)->setPixelFormat(kDrawableFormat);
    desc->setLabel(NS::String::string("sst present", NS::UTF8StringEncoding));
    pipeline_ = Dev(device_)->newRenderPipelineState(desc, &error);
    desc->release();

    if (vs)
      vs->release();

    if (fs)
      fs->release();

    library->release();

    if (!pipeline_)
    {
      REXLOG_ERROR("[sst-gpu] Metal presenter: no paint pipeline: {}", ErrorText(error));
      pool->release();
      return false;
    }

    MTL::SamplerDescriptor *sd = MTL::SamplerDescriptor::alloc()->init();
    sd->setMinFilter(MTL::SamplerMinMagFilterLinear);
    sd->setMagFilter(MTL::SamplerMinMagFilterLinear);
    sd->setSAddressMode(MTL::SamplerAddressModeClampToEdge);
    sd->setTAddressMode(MTL::SamplerAddressModeClampToEdge);
    sampler_ = Dev(device_)->newSamplerState(sd);
    sd->release();
    pool->release();

    if (!sampler_)
    {
      REXLOG_ERROR("[sst-gpu] Metal presenter: no sampler");
      return false;
    }

    return InitializeCommonSurfaceIndependent();
  }

  MetalPresenter::SurfacePaintConnectResult MetalPresenter::ConnectOrReconnectPaintingToSurfaceFromUIThread(rex::gpu::Surface &new_surface, uint32_t new_surface_width, uint32_t new_surface_height, bool was_paintable, bool &is_vsync_implicit_out)
  {
    if (new_surface.GetType() != rex::gpu::Surface::kTypeIndexCAMetalLayer)
      return SurfacePaintConnectResult::kFailureSurfaceUnusable;

    void *layer = const_cast<void *>(static_cast<rex::gpu::NativeSurface &>(new_surface).GetLayer());

    if (!layer)
      return SurfacePaintConnectResult::kFailureSurfaceUnusable;

    // CAMetalLayer provides implicit vsync; paint on the UI thread, not during swap
    is_vsync_implicit_out = true;

    if (was_paintable && layer == layer_ && new_surface_width == layer_width_ && new_surface_height == layer_height_)
      return SurfacePaintConnectResult::kSuccessUnchanged;

    if (layer != layer_)
    {
      if (layer_)
        Send<void>(layer_, "release");

      layer_ = Send<void *>(layer, "retain");
      layer_vsync_ = -1; // (applied to the new layer at the next paint)
      Send<void>(layer_, "setDevice:", device_);
      Send<void>(layer_, "setPixelFormat:", NS::UInteger(kDrawableFormat));
      Send<void>(layer_, "setFramebufferOnly:", true);
      Send<void>(layer_, "setMaximumDrawableCount:", NS::UInteger(3));
    }

    Send<void>(layer_, "setDrawableSize:", CGSizeMake(CGFloat(new_surface_width), CGFloat(new_surface_height)));
    layer_width_ = new_surface_width;
    layer_height_ = new_surface_height;
    REXLOG_INFO("[sst-gpu] Metal presenter: painting to the window's layer at {}x{}", new_surface_width, new_surface_height);
    return SurfacePaintConnectResult::kSuccess;
  }

  void MetalPresenter::DriverDisconnectPaintingFromSurface()
  {
    if (layer_)
      Send<void>(layer_, "release");

    layer_ = nullptr;
    layer_width_ = layer_height_ = 0;
  }

  void MetalPresenter::SetGuestOutputTexture(uint32_t mailbox_index, void *texture)
  {
    if (mailbox_index >= textures_.size() || !texture)
      return;

    MTL::Texture *t = Tex(texture)->retain(), *old = nullptr;

    {
      std::lock_guard lock(textures_mutex_);
      old = Tex(textures_[mailbox_index]);
      textures_[mailbox_index] = t;
      owned_[mailbox_index] = false;
    }

    if (old)
      old->release();
  }

  void *MetalPresenter::GuestOutputTexture(uint32_t mailbox_index, uint32_t width, uint32_t height, uint64_t pixel_format)
  {
    if (mailbox_index >= textures_.size() || !width || !height)
      return nullptr;

    MTL::Texture *t = Tex(textures_[mailbox_index]);

    // Reuse only mailbox-owned textures, never direct renderer frames
    if (t && owned_[mailbox_index] && t->width() == width && t->height() == height && uint64_t(t->pixelFormat()) == pixel_format)
      return t;

    MTL::TextureDescriptor *td = MTL::TextureDescriptor::texture2DDescriptor(MTL::PixelFormat(pixel_format), width, height, false);
    td->setUsage(MTL::TextureUsageShaderRead | MTL::TextureUsageRenderTarget);
    td->setStorageMode(MTL::StorageModePrivate);
    MTL::Texture *made = Dev(device_)->newTexture(td);

    if (!made)
    {
      REXLOG_ERROR("[sst-gpu] Metal presenter: no {}x{} guest output image", width, height);
      return nullptr;
    }

    made->setLabel(NS::String::string("sst guest output", NS::UTF8StringEncoding));

    {
      std::lock_guard lock(textures_mutex_);
      textures_[mailbox_index] = made;
      owned_[mailbox_index] = true;
    }

    // Encoded command buffers retain the old texture
    if (t)
      t->release();

    return made;
  }

  bool MetalPresenter::DriverRefreshGuestOutput(uint32_t mailbox_index, uint32_t frontbuffer_width, uint32_t frontbuffer_height, rex::MoveOnlyFunction<bool(GuestOutputRefreshContext &context)> refresher, bool &is_8bpc_out_ref)
  {
    MetalGuestOutputRefreshContext context(is_8bpc_out_ref, *this, mailbox_index, frontbuffer_width, frontbuffer_height);
    return refresher(context);
  }

  MetalPresenter::PaintResult MetalPresenter::DriverPaintAndPresent(bool /*execute_ui_drawers*/)
  {
    // No ImGui overlays; overlay drawing is a no-op
    if (!layer_ || background::InBackground())
      return PaintResult::kNotPresented;

#if TARGET_OS_OSX
    // macOS: VIDEO > VSYNC OFF shows each frame as soon as it's drawn (CAMetalLayer.displaySyncEnabled; iOS layers always wait for the display)
    if (const int vsync = sst::cvars::vsync.Get() ? 1 : 0; vsync != layer_vsync_)
    {
      Send<void>(layer_, "setDisplaySyncEnabled:", vsync != 0);
      layer_vsync_ = vsync;
      REXLOG_INFO("[sst-gpu] Metal presenter: VSync {}", vsync ? "on (each frame waits for the display)" : "off (frames shown as soon as they're drawn)");
    }
#endif

    NS::AutoreleasePool *pool = NS::AutoreleasePool::alloc()->init();
    void *drawable = Send<void *>(layer_, "nextDrawable"); // Wait for a free drawable at display pace

    if (!drawable)
    {
      pool->release();

      if (++paint_failures_ <= 8)
        REXLOG_WARN("[sst-gpu] Metal presenter: no drawable");

      return PaintResult::kNotPresented;
    }

    MTL::Texture *target = Send<MTL::Texture *>(drawable, "texture");
    const uint32_t tw = uint32_t(target->width()), th = uint32_t(target->height());

    // Retain the latest guest output before releasing the consumer lock
    MTL::Texture *image = nullptr;
    GuestOutputProperties properties;
    GuestOutputPaintConfig config;

    {
      uint32_t mailbox_index;
      auto consumer_lock = ConsumeGuestOutput(mailbox_index, &properties, &config);

      if (mailbox_index != UINT32_MAX)
      {
        std::lock_guard lock(textures_mutex_);

        if (MTL::Texture *t = Tex(textures_[mailbox_index]))
          image = t->retain();
      }
    }

    MTL::RenderPassDescriptor *rp = MTL::RenderPassDescriptor::renderPassDescriptor();
    auto *color = rp->colorAttachments()->object(0);
    color->setTexture(target);
    color->setLoadAction(MTL::LoadActionClear); // Black letterbox and initial background
    color->setStoreAction(MTL::StoreActionStore);
    color->setClearColor(MTL::ClearColor(0.0, 0.0, 0.0, 1.0));
    MTL::CommandBuffer *cb = Queue(queue_)->commandBuffer();
    MTL::RenderCommandEncoder *enc = cb->renderCommandEncoder(rp);

    if (image)
    {
      const GuestOutputPaintFlow flow = GetGuestOutputPaintFlow(properties, tw, th, 16384, 16384, config);

      if (flow.has_effect)
      {
        // Bilinear sampling directly into the drawable output rectangle
        const auto [ow, oh] = flow.effect_output_size;
        enc->setRenderPipelineState(static_cast<MTL::RenderPipelineState *>(pipeline_));
        enc->setViewport(MTL::Viewport{double(flow.output_x), double(flow.output_y), double(ow), double(oh), 0.0, 1.0});
        enc->setFragmentTexture(image, 0);
        enc->setFragmentSamplerState(static_cast<MTL::SamplerState *>(sampler_), 0);
        enc->drawPrimitives(MTL::PrimitiveTypeTriangle, NS::UInteger(0), NS::UInteger(3));
      }
    }

    enc->endEncoding();
    cb->presentDrawable(static_cast<MTL::Drawable *>(drawable));

    {
      const background::SubmitScope gate; // Block GPU submissions in the iOS background
      cb->commit();
    }

    if (image)
      image->release();

    pool->release();

    if (++paints_ == 1)
      REXLOG_INFO("[sst-gpu] Metal presenter: first frame presented ({}x{})", tw, th);

    return PaintResult::kPresented;
  }
}
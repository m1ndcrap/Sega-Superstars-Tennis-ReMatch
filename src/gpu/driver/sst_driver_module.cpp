// SST graphics driver module and native frame hand-off

#include "sst_driver_module.h"
#include "sst_graphics_system.h"

#include "gpu/frame_source.h"
#if SST_DRIVER_METAL
#include "metal_presenter.h"
#endif

#include <rex/driver.h>
#include <rex/driver_module.h>
#include <rex/driver_registration.h>
#include <rex/gpu/graphics_driver.h>
#include <rex/gpu/graphics_system.h>
#include <rex/logging/log_category.h>

#include <array>

// Defined in SDK command_processor.cpp
extern "C" void rex_sst_set_gpu_progress_callback(void (*fn)());

namespace sst::gpu
{
  namespace
  {
    std::mutex g_source_mutex;
    FrameSource g_source;
    bool g_has_source = false;
    std::atomic<uint32_t> g_api{kApiD3D12};
    std::atomic<rex::gpu::GraphicsProvider *> g_provider{nullptr};

    std::unique_ptr<rex::IDriver> CreateDriver() { return std::make_unique<SstGraphicsDriver>(); }

    constexpr std::array<rex::DriverRegistration, 1> kDrivers = {rex::DriverRegistration{rex::DriverType::kGraphics, "sst", rex::GraphicsFamily::kXenos, &CreateDriver}};
  }

  // Frame hand-off
  void SetFrameSource(const FrameSource *source)
  {
    std::lock_guard lock(g_source_mutex);

    if (source && source->acquire && source->release)
    {
      g_source = *source;
      g_has_source = true;
      REXLOG_INFO("[sst-gpu] native renderer attached");
      return;
    }

    if (g_has_source)
      REXLOG_INFO("[sst-gpu] native renderer detached");

    g_source = {};
    g_has_source = false;
  }

  NativeFrame AcquireNativeFrame()
  {
    NativeFrame frame;
    frame.lock = std::unique_lock(g_source_mutex);

    if (!g_has_source)
      return frame;

    frame.image = g_source.acquire(g_source.user, &frame.slot, &frame.width, &frame.height);

    if (frame.image && g_source.format)
      frame.format = g_source.format(g_source.user, frame.slot);

    if (g_source.display_aspect)
      g_source.display_aspect(g_source.user, &frame.aspect_x, &frame.aspect_y);

    return frame;
  }

  void ReleaseNativeFrame(NativeFrame &frame)
  {
    if (frame.image && g_has_source)
      g_source.release(g_source.user, frame.slot);

    frame.image = nullptr;

    if (frame.lock.owns_lock())
      frame.lock.unlock();
  }

  uint32_t Api() { return g_api.load(); }

  rex::gpu::GraphicsProvider *Provider() { return g_provider.load(); }

  void SetProvider(rex::gpu::GraphicsProvider *provider, uint32_t api)
  {
    g_api.store(api);
    g_provider.store(provider);
  }

  bool MetalObjects(void **device, void **queue)
  {
#if SST_DRIVER_METAL
    if (auto *provider = static_cast<metal::MetalProvider *>(g_provider.load()); provider && g_api.load() == kApiMetal)
    {
      *device = provider->device();
      *queue = provider->queue();
      return true;
    }
#endif
    *device = nullptr;
    *queue = nullptr;
    return false;
  }

  void SetProgressCallback(void (*callback)()) { rex_sst_set_gpu_progress_callback(callback); }

  // Driver module
  class SstDriverModule final : public rex::IModule, public rex::IDriverModule
  {
  public:
    REX_MODULE_SERVES(::rex::IDriverModule)

    std::string_view GetName() const override { return "sst-gpu"; }
    std::span<const rex::InterfaceType> GetRequiredInterfaces() const override { return {}; }
    rex::Result<void> Connect(rex::IInterfaceFactory &) override { return {}; }

    void Disconnect() override { rex::gpu::XenosGraphicsDriverBase::SetGraphicsSettings(nullptr); }

    // Resolve the graphics system after all modules connect
    rex::Result<void> Init() override
    {
      rex::IInterfaceFactory *factory = rex::detail::GetAppInterfaceFactory();
      auto *graphics = factory ? factory->Get<rex::gpu::IGraphicsSystem>() : nullptr;

      if (!graphics)
        return rex::Err(rex::ErrorCategory::kModule, "sst-gpu: no graphics system");

      rex::gpu::XenosGraphicsDriverBase::SetGraphicsSettings(&graphics->GetSettings());
      return {};
    }

    void Shutdown() override {}
    rex::IInterface *QueryInterface(std::string_view name, uint32_t version) override { return rex::FindModuleInterface<rex::IDriverModule>(*this, name, version); }
    std::span<const rex::DriverRegistration> GetDrivers() const override { return kDrivers; }
  };

  rex::IModule &DriverModule()
  {
    static SstDriverModule module;
    return module;
  }
}
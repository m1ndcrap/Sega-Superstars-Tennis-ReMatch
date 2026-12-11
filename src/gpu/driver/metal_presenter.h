// Metal graphics provider and presenter for iOS and Apple silicon Macs.
// Uses a shared command queue for rendering, copying, and presentation.
// Presents through CAMetalLayer with bilinear filtering, letterboxing, and no overlays.

#pragma once

#include "gpu/xenos/host/graphics_provider.h"
#include "gpu/xenos/host/immediate_drawer.h"
#include "gpu/xenos/host/presenter.h"

#include <array>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>

namespace sst::gpu::metal
{
  class MetalPresenter;

  class MetalProvider final : public rex::gpu::GraphicsProvider
  {
  public:
    // Create the default Metal device and command queue; null on failure
    static std::unique_ptr<MetalProvider> Create();
    ~MetalProvider() override;

    std::unique_ptr<rex::gpu::Presenter> CreatePresenter(const rex::gpu::XenosGraphicsDriverBase &driver, rex::gpu::Presenter::HostGPULossCallback host_gpu_loss_callback) override;

    // No-op overlay drawer required by the SDK
    std::unique_ptr<rex::gpu::OverlayDrawer> CreateImmediateDrawer() override;

    void *device() const { return device_; } // MTL::Device *
    void *queue() const { return queue_; }   // MTL::CommandQueue *
    const std::string &device_name() const { return device_name_; }

    // Requires Metal 3, Apple silicon and residency sets (macOS 15 / iOS 18).
    // Otherwise, macOS falls back to MoltenVK; `why` explains why.
    bool CanRunRenderer(std::string *why) const;

  private:
    MetalProvider() = default;

    void *device_ = nullptr;
    void *queue_ = nullptr;
    std::string device_name_;
  };

  // Copies or clears guest output using the provider's command queue
  class MetalGuestOutputRefreshContext final : public rex::gpu::Presenter::GuestOutputRefreshContext
  {
  public:
    MetalGuestOutputRefreshContext(bool &is_8bpc_out_ref, MetalPresenter &presenter, uint32_t mailbox_index, uint32_t width, uint32_t height)
        : GuestOutputRefreshContext(is_8bpc_out_ref), presenter_(presenter), mailbox_index_(mailbox_index), width_(width), height_(height) {}

    // Copy the renderer's finished MTL::Texture from the same queue
    bool Copy(void *texture);
    bool Clear(const float rgba[4]);

  private:
    MetalPresenter &presenter_;
    uint32_t mailbox_index_, width_, height_;
  };

  class MetalPresenter final : public rex::gpu::Presenter
  {
  public:
    MetalPresenter(HostGPULossCallback host_gpu_loss_callback, const rex::gpu::XenosGraphicsDriverBase &driver, void *device, void *queue);
    ~MetalPresenter() override;

    // SDL Metal surface on macOS and iOS
    rex::gpu::Surface::TypeFlags GetSupportedSurfaceTypes() const override { return rex::gpu::Surface::kTypeFlagCAMetalLayer; }

    // Initialize presentation shaders and pipeline; false on failure
    bool Initialize();

  protected:
    SurfacePaintConnectResult ConnectOrReconnectPaintingToSurfaceFromUIThread(rex::gpu::Surface &new_surface, uint32_t new_surface_width, uint32_t new_surface_height,
                                                                              bool was_paintable, bool &is_vsync_implicit_out) override;

    void DriverDisconnectPaintingFromSurface() override;
    bool DriverRefreshGuestOutput(uint32_t mailbox_index, uint32_t frontbuffer_width, uint32_t frontbuffer_height,
                                  rex::MoveOnlyFunction<bool(GuestOutputRefreshContext &context)> refresher, bool &is_8bpc_out_ref) override;

    PaintResult DriverPaintAndPresent(bool execute_ui_drawers) override;

  private:
    friend class MetalGuestOutputRefreshContext;

    // Create or reuse a retained texture matching the requested size and format.
    // Only the producer may access its writable slot.
    void *GuestOutputTexture(uint32_t mailbox_index, uint32_t width, uint32_t height, uint64_t pixel_format);

    // Retain the renderer's texture for direct presentation (sst_metal_paint_direct)
    void SetGuestOutputTexture(uint32_t mailbox_index, void *texture);

    void *device_;             // MTL::Device * (non-owning)
    void *queue_;              // MTL::CommandQueue * (non-owning)
    void *pipeline_ = nullptr; // MTL::RenderPipelineState *
    void *sampler_ = nullptr;  // MTL::SamplerState *
    void *layer_ = nullptr;    // CAMetalLayer * (retained while connected)
    int layer_vsync_ = -1;     // macOS: the layer's displaySyncEnabled as last set (-1: not yet)
    uint32_t layer_width_ = 0, layer_height_ = 0;

    // Mailbox locking separates producer and painter access.
    // The mutex protects texture replacement and retention.
    std::mutex textures_mutex_;
    std::array<void *, kGuestOutputMailboxSize> textures_{}; // Retained MTL::Texture *
    std::array<bool, kGuestOutputMailboxSize> owned_{};      // Presenter-owned textures

    uint64_t paints_ = 0, paint_failures_ = 0;
  };
}
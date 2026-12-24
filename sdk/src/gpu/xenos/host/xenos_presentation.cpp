#include "gpu/xenos/host/xenos_presentation.h"

#include <new>
#include <utility>

#include <imgui.h>

#include "gpu/xenos/host/immediate_drawer.h"

namespace rex::gpu
{

  XenosPresentation::XenosPresentation(const NativeWindow &window) : window_(window), surface_(window) {}

  std::unique_ptr<XenosPresentation> XenosPresentation::Create(
      const NativeWindow &window, GraphicsProvider &provider, const XenosGraphicsDriverBase &driver,
      Presenter::HostGPULossCallback loss_callback)
  {
    std::unique_ptr<XenosPresentation> presentation(new XenosPresentation(window));
    presentation->presenter_ = provider.CreatePresenter(driver, std::move(loss_callback));
    if (!presentation->presenter_)
    {
      return nullptr;
    }
    presentation->drawer_ = provider.CreateImmediateDrawer();
    if (!presentation->drawer_)
    {
      return nullptr;
    }
    presentation->drawer_->SetPresenter(presentation->presenter_.get());
    presentation->overlay_ = std::make_unique<ImGuiOverlay>(*presentation->drawer_);
    presentation->presenter_->AddOverlayLayer(presentation.get(), 0);
    presentation->layer_added_ = true;
    return presentation;
  }

  XenosPresentation::~XenosPresentation()
  {
    if (presenter_)
    {
      presenter_->RemoveOverlayLayer(this);
      presenter_->Attach(nullptr, nullptr);
    }
    overlay_.reset();
    if (drawer_)
    {
      drawer_->SetPresenter(nullptr);
    }
    drawer_.reset();
    presenter_.reset();
  }

  void XenosPresentation::Resize(u32 width, u32 height)
  {
    surface_.SetSize(width, height);
    if (attached_)
    {
      presenter_->OnSurfaceResize();
    }
  }

  bool XenosPresentation::ConnectToWindow()
  {
    u32 width = 0;
    u32 height = 0;
    if (!surface_.GetSize(width, height))
    {
      return false;
    }
    if (!attached_)
    {
      attached_ = presenter_->Attach(this, &surface_);
    }
    return attached_;
  }

  void XenosPresentation::ReplaceWindow(const NativeWindow &window)
  {
    u32 width = 0;
    u32 height = 0;
    const bool sized = surface_.GetSize(width, height);

    if (attached_)
    {
      presenter_->Attach(nullptr, nullptr);
      attached_ = false;
    }

    window_ = window;
    surface_.~NativeSurface();
    new (&surface_) NativeSurface(window);

    if (sized && window.window)
    {
      surface_.SetSize(width, height);
    }
  }

  void XenosPresentation::SetOverlays(ImDrawData &draw_data)
  {
    overlay_->UpdateTextures(draw_data);
    draw_data_ = &draw_data;
  }

  void XenosPresentation::Present()
  {
    if (draw_data_ == nullptr && direct_when_idle_.load(std::memory_order_relaxed))
    {
      if (layer_added_)
      {
        // Nothing to draw any more: painting goes to the thread that refreshes the guest output. One more paint here wipes the overlay.
        presenter_->RemoveOverlayLayer(this);
        layer_added_ = false;
        paint_requested_.store(true, std::memory_order_release);
      }

      if (paint_requested_.exchange(false, std::memory_order_acq_rel))
      {
        presenter_->Paint(true);
      }

      return;
    }

    if (!layer_added_)
    {
      presenter_->AddOverlayLayer(this, 0);
      layer_added_ = true;
    }

    presenter_->Paint(true);
    draw_data_ = nullptr;
  }

  void XenosPresentation::Draw(OverlayDrawContext &context)
  {
    if (draw_data_ != nullptr)
    {
      overlay_->Render(context, *draw_data_);
    }
  }

} // namespace rex::gpu
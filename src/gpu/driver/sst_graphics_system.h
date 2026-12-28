// Native renderer graphics driver.
// Uses the SDK's Xenos command processing but skips emulated draws and resolves.
// Presents the latest native frame on swap, or black if unavailable.

#pragma once

#include <condition_variable>
#include <mutex>
#include <thread>

#include "gpu/xenos/command_processor.h"
#include "gpu/xenos/xenos_graphics_driver_base.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>

#if defined(_WIN32)
#include "gpu/xenos/host/d3d12/d3d12_settings.h"

#include <d3d12.h>
#include <wrl/client.h>
#endif

#if SST_DRIVER_VULKAN
#include "gpu/xenos/host/vulkan/vulkan_presenter.h"
#include "gpu/xenos/host/vulkan/vulkan_settings.h"
#endif

namespace sst::gpu
{
  class SstGraphicsDriver final : public rex::gpu::XenosGraphicsDriverBase
  {
  public:
    std::string_view GetName() const override { return "sst"; }

    rex::Result<void> Initialize(rex::IDriverContext &context) override;
    void Shutdown() override;

#if defined(__ANDROID__)
    // Android: the activity's surface is made anew after the app was in the background
    bool BeginPresent() override;
#endif

    // Replace the SDK's vblank thread with precise 60 Hz display synchronization
    rex::Result<void> AttachTitle(const rex::TitleInfo &info, rex::IPhysicalMemory &memory, rex::IPhysicalWriteWatch &watch, rex::IGuestInterrupts &interrupts) override;
    void DetachTitle() override;

    // Active graphics API (D3D12 fallback on Windows; Metal only on iOS; Metal or Vulkan on macOS)
    bool vulkan() const { return vulkan_; }
    bool metal() const { return metal_; }

    // Guest vblank count and latest timestamp
    uint64_t vblank_ticks() const { return vblank_ticks_.load(std::memory_order_acquire); }
    int64_t last_vblank_time() const { return last_vblank_time_.load(std::memory_order_acquire); }

#if SST_DRIVER_VULKAN
    const rex::gpu::vulkan::VulkanSettings &vulkan_settings() const { return vulkan_settings_; }

    // Update Vulkan present mode on VSync changes (FIFO on, IMMEDIATE off)
    void SyncPresentMode();
#endif

  protected:
    void CreateProvider(bool with_presentation) override;
    std::unique_ptr<rex::gpu::CommandProcessor> CreateCommandProcessor() override;

  private:
    void VblankLoop(const std::stop_token &stop);

    bool vulkan_ = false;
    bool metal_ = false;
    rex::ISettingsRegistry *registry_ = nullptr;
    rex::IDriverContext *context_ = nullptr;
    rex::ScopeGuard vblank_thread_;
    std::atomic<uint64_t> vblank_ticks_{0};
    std::atomic<int64_t> last_vblank_time_{0};
#if SST_DRIVER_VULKAN
    rex::gpu::vulkan::VulkanSettings vulkan_settings_;
    std::atomic<int> present_vsync_{-1}; // Current VSync state (-1 = unset)
#endif
#if defined(_WIN32)
    rex::gpu::d3d12::D3D12Settings d3d12_settings_;
#endif
  };

  class SstCommandProcessor final : public rex::gpu::CommandProcessor
  {
  public:
    SstCommandProcessor(SstGraphicsDriver *driver, const rex::TitleInfo &info, rex::IPhysicalMemory &memory, rex::IPhysicalWriteWatch &watch, rex::IGuestInterrupts &interrupts);
    ~SstCommandProcessor() override;

    void IssueSwap(uint32_t frontbuffer_ptr, uint32_t frontbuffer_width, uint32_t frontbuffer_height) override;

  protected:
    bool SetupContext() override;
    void ShutdownContext() override;

    // Skip emulated shader translation; native renderer uses XenosRecomp shaders
    rex::gpu::Shader *LoadShader(rex::xenos::ShaderType, uint32_t, const uint32_t *, uint32_t) override { return nullptr; }

    // Skip emulated draws and resolves
    bool IssueDraw(rex::xenos::PrimitiveType, uint32_t, IndexBuffer *, bool) override { return true; }
    bool IssueCopy() override { return true; }

    // Enable bulk register writes
    bool PlainRegisterWrites() const override { return true; }

  private:
    static constexpr uint32_t kOutputWidth = 1280;
    static constexpr uint32_t kOutputHeight = 720;
    static constexpr uint32_t kFramesInFlight = 3;

    SstGraphicsDriver &driver() const { return static_cast<SstGraphicsDriver &>(GetGraphicsDriver()); }
    void LogSwapPacing(int64_t start);

    // Get the newest native frame, copy it to the guest output, paint and present. On the guest's GPU thread, or with vk_present_thread on a thread of its own so the presenter's waits don't hold up the guest
    void PresentFrame();
    void PresentThread();
    void StopPresentThread();

#if defined(_WIN32)
    bool WaitForFrameSlot(uint32_t slot);
    bool SetupD3D12();
    void ShutdownD3D12();
#endif

    bool vulkan_ = false;
    bool metal_ = false;
#if SST_DRIVER_VULKAN
    // Vulkan frame copying with per-slot command buffers and fences
    bool SetupVulkan();
    void ShutdownVulkan();
    bool RefreshVulkan(rex::gpu::Presenter::GuestOutputRefreshContext &context, VkImage native_frame, uint32_t width, uint32_t height, bool eight_bits);

    std::array<VkCommandPool, kFramesInFlight> vk_pools_{};
    std::array<VkCommandBuffer, kFramesInFlight> vk_buffers_{};
    std::array<VkFence, kFramesInFlight> vk_fences_{};
    PFN_vkCmdCopyImage vk_copy_image_ = nullptr;
    PFN_vkCmdBlitImage vk_blit_image_ = nullptr; // a frame of 8 bits a channel into the presenter's 10-bit image
#endif

#if defined(_WIN32)
    Microsoft::WRL::ComPtr<ID3D12Resource> output_; // Native frame render target
    Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> rtv_heap_;
    std::array<Microsoft::WRL::ComPtr<ID3D12CommandAllocator>, kFramesInFlight> allocators_;
    std::array<uint64_t, kFramesInFlight> slot_fence_values_{};
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> command_list_;
    Microsoft::WRL::ComPtr<ID3D12Fence> fence_;
    HANDLE fence_event_ = nullptr;
    uint64_t fence_value_ = 0;
#endif
    uint64_t frame_ = 0;
    uint64_t present_frame_ = 0; // frames presented (PresentFrame)
    int present_threaded_ = -1;  // vk_present_thread, read at the first swap
    std::thread present_thread_;
    std::mutex present_mutex_;
    std::condition_variable present_cv_;
    uint32_t direct_paints_ = 0; // frames painted straight from the renderer's image (vk_direct_paint)
    bool present_pending_ = false, present_quit_ = false;
    uint32_t presents_coalesced_ = 0; // swaps that came while the previous one was still waiting to be presented

    // Swap pacing stats every 600 swaps: vblank intervals, frame timing, and swap duration
    uint64_t last_swap_ticks_ = 0;
    uint32_t swaps_ = 0, swaps_multi_vblank_ = 0, swaps_late_phase_ = 0;
    double phase_sum_ms_ = 0, phase_max_ms_ = 0, issue_sum_ms_ = 0, issue_max_ms_ = 0;
    // "presenting" split: getting the native frame, the copy's fence wait and submit, and the presenter's own work (its submit, swapchain acquire, paint, present)
    double split_frame_ms_ = 0, split_frame_max_ = 0, split_fence_ms_ = 0, split_fence_max_ = 0, split_submit_ms_ = 0, split_submit_max_ = 0, split_paint_ms_ = 0, split_paint_max_ = 0;
  };

  // Native frame with source locked until release
  struct NativeFrame
  {
    void *image = nullptr; // ID3D12Resource, VkImage, or MTLTexture
    uint32_t slot = 0, width = 0, height = 0;
    uint32_t aspect_x = 16, aspect_y = 9;
    uint32_t format = 0; // DXGI (FrameSource::format)
    std::unique_lock<std::mutex> lock;
  };

  // Acquire the latest frame; release after submitting its copy
  NativeFrame AcquireNativeFrame();
  void ReleaseNativeFrame(NativeFrame &frame);

  // Set or clear the active graphics provider and API
  void SetProvider(rex::gpu::GraphicsProvider *provider, uint32_t api);
}
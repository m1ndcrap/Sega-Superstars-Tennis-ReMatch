// Native renderer memory headroom before the OS limit (0 = unknown)

#pragma once

#include <atomic>
#include <cstdint>

#if defined(__APPLE__)
#include <TargetConditionals.h>
#if TARGET_OS_IPHONE
#include <os/proc.h>
#define SST_APP_MEMORY_LIMITED 1
#endif
#elif defined(__ANDROID__)
#define SST_APP_MEMORY_LIMITED 1
#endif

namespace sst::native
{
  // iOS: release a 64 MB reserve on allocation failure and track memory shortages
  void InstallMemoryGuards();
  uint32_t MemoryShortages();
  void RestoreMemoryReserve(); // Restore when memory is available
  bool MemoryShortRecently();  // Shortage within 15 s
  void ReportMemoryShortage(); // Release reserve and trigger memory cleanup

  // Release reserve and unused textures, not pipelines
  void ReportTextureShortage();
  uint32_t PipelineShortages(); // Non-texture shortages
  bool PipelineShortRecently(); // Pipeline shortage within 15 s

#if defined(__ANDROID__)
  // Android memory headroom: MemAvailable + 700 MB, refreshed at most every 250 ms.
  uint64_t AndroidMemoryHeadroom();

  // App resident memory (RSS) for compile logs.
  uint64_t AndroidFootprint();
#endif

  inline uint64_t AppMemoryHeadroom()
  {
#if defined(SST_APP_MEMORY_LIMITED) && defined(__ANDROID__)
    return AndroidMemoryHeadroom();
#elif defined(SST_APP_MEMORY_LIMITED)
    return uint64_t(os_proc_available_memory());
#else
    return 0;
#endif
  }

  // Memory limits for restricted platforms
  constexpr uint64_t kLimitedTextureBudget = 384ull << 20; // Texture cache budget (default: 1536 MB)
  constexpr uint64_t kLimitedGeometryCache = 64ull << 20;  // Geometry cache budget (default: 384 MB)

  // GPU memory threshold for cache eviction and blocking new Metal texture heaps
  // iOS: 760 MB. Apple silicon Macs: based on the GPU's recommended working set
  inline std::atomic<uint64_t> g_gpu_memory_high{760ull << 20};
  inline uint64_t GpuMemoryHigh() { return g_gpu_memory_high.load(std::memory_order_relaxed); }
  inline void SetGpuMemoryHigh(uint64_t bytes) { g_gpu_memory_high.store(bytes, std::memory_order_relaxed); }
  constexpr uint64_t kLowHeadroom = 1000ull << 20;       // Evict unused textures below this threshold
  constexpr uint64_t kLimitedFrameUploads = 16ull << 20; // Texture uploads per frame (64 MB elsewhere)
}
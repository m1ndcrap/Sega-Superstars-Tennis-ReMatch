// Native renderer memory headroom before the OS limit (0 = unknown)

#pragma once

#include <cstdint>

#if defined(__APPLE__)
#include <TargetConditionals.h>
#if TARGET_OS_IPHONE
#include <os/proc.h>
#define SST_APP_MEMORY_LIMITED 1
#endif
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

  inline uint64_t AppMemoryHeadroom()
  {
#if defined(SST_APP_MEMORY_LIMITED)
    return uint64_t(os_proc_available_memory());
#else
    return 0;
#endif
  }

  // Memory limits for restricted platforms
  constexpr uint64_t kLimitedTextureBudget = 384ull << 20; // Texture cache budget (default: 1536 MB)
  constexpr uint64_t kLimitedGeometryCache = 64ull << 20;  // Geometry cache budget (default: 384 MB)

  // Metal memory threshold to avoid driver allocation failures
  constexpr uint64_t kGpuMemoryHigh = 760ull << 20;
  constexpr uint64_t kLowHeadroom = 1000ull << 20;       // Evict unused textures below this threshold
  constexpr uint64_t kLimitedFrameUploads = 16ull << 20; // Texture uploads per frame (64 MB elsewhere)
}
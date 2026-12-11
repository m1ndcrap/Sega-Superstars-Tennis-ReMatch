// Native renderer memory reserve and low-memory handling

#include "gpu/native/app_memory.h"

#include <rex/logging/log_category.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <new>

#if defined(SST_APP_MEMORY_LIMITED)
#include <SDL3/SDL_events.h>
#endif

namespace sst::native
{
  namespace
  {
    std::atomic<uint32_t> g_shortages{0}, g_pipeline_shortages{0};
    std::atomic<int64_t> g_last_shortage_ms{0}, g_last_pipeline_shortage_ms{0};

    int64_t NowMs()
    {
      return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    void NoteShortage(bool texture = false)
    {
      const int64_t now = NowMs();
      g_shortages.fetch_add(1);
      g_last_shortage_ms = now;

      if (!texture)
      {
        g_pipeline_shortages.fetch_add(1);
        g_last_pipeline_shortage_ms = now;
      }
    }

#if defined(SST_APP_MEMORY_LIMITED)
    constexpr size_t kReserveBytes = 64u << 20; // Keep reserved memory small
    std::atomic<void *> g_reserve{nullptr};

    // Release the reserve once to retry a failed allocation
    void OnNewFailure()
    {
      void *reserve = g_reserve.exchange(nullptr);

      if (!reserve)
      {
        std::set_new_handler(nullptr);
        throw std::bad_alloc();
      }

      std::free(reserve);
      NoteShortage();
    }

    bool SDLCALL OnEvent(void *, SDL_Event *e)
    {
      if (e->type == SDL_EVENT_LOW_MEMORY)
        NoteShortage();

      return true;
    }
#endif
  }

  void InstallMemoryGuards()
  {
#if defined(SST_APP_MEMORY_LIMITED)
    static std::atomic<bool> installed{false};

    if (installed.exchange(true))
      return;

    // Commit reserve pages so freeing them restores iOS memory headroom
    if (void *p = std::malloc(kReserveBytes))
    {
      std::memset(p, 1, kReserveBytes);
      g_reserve = p;
    }

    std::set_new_handler(OnNewFailure);
    SDL_AddEventWatch(OnEvent, nullptr);
    REXLOG_INFO("[sst-native] memory guards: {} MB reserve, low-memory warnings watched", g_reserve.load() ? kReserveBytes >> 20 : 0);
#endif
  }

  uint32_t MemoryShortages()
  {
    return g_shortages.load(std::memory_order_relaxed);
  }

  void ReportMemoryShortage()
  {
#if defined(SST_APP_MEMORY_LIMITED)
    if (void *reserve = g_reserve.exchange(nullptr))
      std::free(reserve);

    NoteShortage();
#endif
  }

  void ReportTextureShortage()
  {
#if defined(SST_APP_MEMORY_LIMITED)
    if (void *reserve = g_reserve.exchange(nullptr))
      std::free(reserve);

    NoteShortage(true);
#endif
  }

  uint32_t PipelineShortages()
  {
    return g_pipeline_shortages.load(std::memory_order_relaxed);
  }

  bool PipelineShortRecently()
  {
    const int64_t t = g_last_pipeline_shortage_ms.load(std::memory_order_relaxed);
    return t && NowMs() - t < 15000;
  }

  bool MemoryShortRecently()
  {
    const int64_t t = g_last_shortage_ms.load(std::memory_order_relaxed);
    return t && NowMs() - t < 15000;
  }

  // Restore the reserve when enough memory is available
  void RestoreMemoryReserve()
  {
#if defined(SST_APP_MEMORY_LIMITED)
    if (g_reserve.load() || AppMemoryHeadroom() < (900ull << 20))
      return;

    if (void *p = std::malloc(kReserveBytes))
    {
      std::memset(p, 1, kReserveBytes);
      void *expected = nullptr;

      if (!g_reserve.compare_exchange_strong(expected, p))
        std::free(p);
      else
        std::set_new_handler(OnNewFailure);
    }
#endif
  }
}
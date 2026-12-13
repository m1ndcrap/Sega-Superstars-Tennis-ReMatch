// Blocks GPU submissions and presentation while a phone app is in the background (iOS; Android, whose surface is gone meanwhile). Keeps iOS's main run loop active while waiting for foreground. No GPU gating on other platforms.

#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

#if defined(__APPLE__)
#include <TargetConditionals.h>
#if TARGET_OS_IPHONE
#include <CoreFoundation/CoreFoundation.h>
#include <pthread.h>
#define SST_GPU_BACKGROUND_GATE 1
#endif
#elif defined(__ANDROID__)
#define SST_GPU_BACKGROUND_GATE 1
#endif

namespace sst::gpu::background
{
  inline std::atomic<bool> g_background{false};
  inline std::mutex g_mutex;
  inline std::condition_variable g_wake;

  inline bool InBackground()
  {
    return g_background.load(std::memory_order_acquire);
  }

  inline void Set(bool background)
  {
    {
      std::lock_guard lock(g_mutex);
      g_background.store(background, std::memory_order_release);
    }

    g_wake.notify_all();
  }

  inline std::atomic<int> g_submitting{0}; // Active GPU submissions

  // Wait for foreground; returns true if blocked
  inline bool WaitForForeground()
  {
#if defined(SST_GPU_BACKGROUND_GATE)
    if (!InBackground())
      return false;

#if defined(__APPLE__)
    if (pthread_main_np())
    {
      // Process foreground notifications on the main thread
      while (InBackground())
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.05, true);

      return true;
    }
#endif

    std::unique_lock lock(g_mutex);
    g_wake.wait(lock, []
                { return !g_background.load(std::memory_order_acquire); });
    return true;
#else
    return false;
#endif
  }

  // Track active submissions and block while in the background
  struct SubmitScope
  {
    SubmitScope()
    {
#if defined(SST_GPU_BACKGROUND_GATE)
      for (;;)
      {
        g_submitting.fetch_add(1, std::memory_order_acq_rel);

        if (!InBackground())
          return;

        g_submitting.fetch_sub(1, std::memory_order_acq_rel);
        WaitForForeground();
      }
#endif
    }

    ~SubmitScope()
    {
#if defined(SST_GPU_BACKGROUND_GATE)
      g_submitting.fetch_sub(1, std::memory_order_acq_rel);
#endif
    }

    SubmitScope(const SubmitScope &) = delete;
    SubmitScope &operator=(const SubmitScope &) = delete;
  };

  // Block new submissions and wait up to 500 ms for active ones
  inline void Close()
  {
    Set(true);

    for (int i = 0; i < 500 && g_submitting.load(std::memory_order_acquire) > 0; ++i)
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
}
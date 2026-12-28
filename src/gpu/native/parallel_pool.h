// Render-thread worker pool. Run() splits work between workers and the caller,
// waits for completion, and operates separately from the memexport pool.

#pragma once

#if defined(__ANDROID__)
#include "platform/android_app.h"
#endif
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace sst::native
{
  class ParallelPool
  {
  public:
    explicit ParallelPool(uint32_t n)
    {
      for (uint32_t i = 0; i < n; ++i)
        threads_.emplace_back([this]
                              { Worker(); });
    }

    ~ParallelPool()
    {
      {
        std::lock_guard lock(mutex_);
        quit_ = true;
      }

      wake_.notify_all();

      for (auto &t : threads_)
        t.join();
    }

    ParallelPool(const ParallelPool &) = delete;
    ParallelPool &operator=(const ParallelPool &) = delete;

    uint32_t threads() const { return uint32_t(threads_.size()); }

    void Run(uint32_t parts, const std::function<void(uint32_t)> &fn)
    {
      {
        std::lock_guard lock(mutex_);
        job_ = &fn;
        job_parts_ = parts;
        next_.store(0);
        remaining_.store(parts, std::memory_order_relaxed);
        ++generation_;
      }

      wake_.notify_all();
      Work(fn, parts);

      // The last pieces take a few microseconds; sleeping and being woken takes longer
      for (int i = 0; i < 2000 && remaining_.load(std::memory_order_acquire); ++i)
      {
#if defined(__aarch64__)
        __asm__ __volatile__("isb");
#endif
      }

      std::unique_lock lock(mutex_);

      // Wait for all parts and workers to finish before starting another job
      done_.wait(lock, [&]
                 { return remaining_.load(std::memory_order_acquire) == 0 && active_ == 0; });
      job_ = nullptr;
    }

  private:
    void Work(const std::function<void(uint32_t)> &fn, uint32_t parts)
    {
      for (uint32_t part; (part = next_.fetch_add(1)) < parts;)
      {
        fn(part);

        if (remaining_.fetch_sub(1, std::memory_order_acq_rel) == 1)
        {
          std::lock_guard lock(mutex_);
          done_.notify_all();
        }
      }
    }

    void Worker()
    {
#if defined(__ANDROID__)
      sst::android::HelperThread("vertex decoding");
#endif
      uint64_t seen = 0;

      for (;;)
      {
        const std::function<void(uint32_t)> *fn;
        uint32_t parts;

        {
          std::unique_lock lock(mutex_);
          wake_.wait(lock, [&]
                     { return quit_ || (generation_ != seen && job_); });

          if (quit_)
            return;

          seen = generation_;
          fn = job_;
          parts = job_parts_;
          ++active_;
        }

        Work(*fn, parts);
        std::lock_guard lock(mutex_);

        if (--active_ == 0)
          done_.notify_all();
      }
    }

    std::vector<std::thread> threads_;
    std::mutex mutex_;
    std::condition_variable wake_, done_;
    const std::function<void(uint32_t)> *job_ = nullptr;
    uint32_t job_parts_ = 0, active_ = 0;
    std::atomic<uint32_t> remaining_{0};
    std::atomic<uint32_t> next_{0};
    uint64_t generation_ = 0;
    bool quit_ = false;
  };
}
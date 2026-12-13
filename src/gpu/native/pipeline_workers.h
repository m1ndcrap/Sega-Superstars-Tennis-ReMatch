// Native renderer: background pipeline compiles and the on-disk pipeline cache (gfx::PipelineCache)

#pragma once

#if defined(__ANDROID__)
#include "platform/android_app.h"
#endif
#include "gpu/native/renderer_internal.h"
#include "platform/paths.h"
#include "gpu/native/app_memory.h"

#include <exception>

#if defined(SST_APP_MEMORY_LIMITED) && !defined(__ANDROID__)
#include <mach/mach.h>
#endif

namespace sst::native
{
  using namespace renderer_detail;

  struct Renderer::PipelineWorkers
  {
    using Job = PipelineJob;

    PipelineWorkers(gfx::Device &device, uint32_t threads, bool use_library, bool fast_shaders, std::atomic<int> *outstanding) : device(device), outstanding(outstanding)
    {
      // SHADER PRECISION: FAST pipelines hold other shader code under the same names: a file of their own
      if (use_library)
        cache = device.OpenPipelineCache(sst::paths::FastCacheDir() / (fast_shaders ? "pipelines_fast.bin" : "pipelines.bin"));

      for (uint32_t i = 0; i < threads; ++i)
        workers.emplace_back([this, i]
                             { Main(i); });
    }

    ~PipelineWorkers()
    {
      {
        std::lock_guard lock(mutex);
        quit = true;
      }

      wake.notify_all();

      for (auto &t : workers)
        t.join();

      while (saving.load())
        std::this_thread::sleep_for(std::chrono::milliseconds(1));

      Save();
    }

    // front: ahead of the queue (a pipeline made earlier this session and freed since: Metal's cache remakes it in milliseconds)
    void Submit(std::shared_ptr<Job> job, bool front = false)
    {
      {
        std::lock_guard lock(mutex);

        if (front)
          queue.push_front(std::move(job));
        else
          queue.push_back(std::move(job));
      }

      if (outstanding)
        outstanding->fetch_add(1, std::memory_order_acq_rel);

      // all: extra workers held back for memory also wait on 'wake', so a notify_one could wake the wrong one and leave a job queued forever
      wake.notify_all();
    }

    // Pipelines already in the cache file load in well under a millisecond: done right away by the render thread, so the draw isn't skipped
    bool TryLoad(Job &job)
    {
      if (!cache)
        return false;

      const auto t0 = std::chrono::steady_clock::now();
      job.pso = cache->Load(job.name, job.desc);

      if (!job.pso)
        return false;

      job.from_library = true;
      job.ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
      job.state.store(1, std::memory_order_release);
      return true;
    }

    void Build(Job &job)
    {
      const auto t0 = std::chrono::steady_clock::now();

      if (cache)
      {
        job.pso = cache->Load(job.name, job.desc);

        if (job.pso)
          job.from_library = true;
        else
          job.pso = cache->Create(job.name, job.desc, &job.error);
      }
      else
      {
        job.pso = device.CreatePipeline(job.desc, &job.error);
      }

      job.ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();

      {
        std::lock_guard lock(built_mutex);
        ++built;
        built_ms += job.ms;
        built_max = std::max(built_max, job.ms);
      }

      job.state.store(job.pso ? 1 : 2, std::memory_order_release);
    }

    // Pipelines built since the last call: count, total ms, the longest
    std::tuple<uint32_t, double, double> TakeBuilt()
    {
      std::lock_guard lock(built_mutex);
      const auto r = std::make_tuple(built, built_ms, built_max);
      built = 0, built_ms = 0, built_max = 0;
      return r;
    }

    size_t Queued()
    {
      std::lock_guard lock(mutex);
      return queue.size();
    }

    // Writes the cache file if it gained pipelines
    void Save()
    {
      if (!cache)
        return;

      // Anything else the save allocates: a failure skips this save instead of ending the app
      try
      {
        if (const size_t bytes = cache->Save())
          saved_bytes = bytes;
      }
      catch (const std::exception &e)
      {
        REXLOG_WARN("[sst-native] pipeline cache: not saved ({})", e.what());
      }
    }

    void SaveInBackground()
    {
      if (!cache || !cache->Dirty())
        return;

#if defined(SST_APP_MEMORY_LIMITED)
      // Not while memory is very short: the cache copy it makes adds to the pressure; a failure there is caught
      if (AppMemoryHeadroom() < (1100ull << 20))
        return;
#endif

      if (saving.exchange(true))
        return;

      std::thread(
          [this]
          {
            Save();
            saving = false;
          })
          .detach();
    }

    void Main(uint32_t index)
    {
#if defined(_WIN32)
      SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL); // background
#elif defined(__ANDROID__)
      sst::android::HelperThread("pipeline");
#endif

      (void)index;
      device.CompileWorkerThread();

      for (;;)
      {
#if defined(SST_APP_MEMORY_LIMITED)
        // Extra workers (index > 0) take no job below kExtraHeadroom: a compile can take ~100 MB while it runs
        constexpr uint64_t kExtraHeadroom = 1500ull << 20;

        while (index > 0 && AppMemoryHeadroom() < kExtraHeadroom)
        {
          std::unique_lock lock(mutex);

          if (wake.wait_for(lock, std::chrono::milliseconds(100), [&]
                            { return quit; }))
            return;
        }
#endif

        std::shared_ptr<Job> job;

        {
          std::unique_lock lock(mutex);
          wake.wait(lock, [&]
                    { return quit || !queue.empty(); });

          if (quit)
            return;

          job = std::move(queue.front());
          queue.pop_front();
        }

#if defined(SST_APP_MEMORY_LIMITED)
        // iOS: Apple's in-app shader compiler throws and ends the app when it can't get memory. Below kCompileHeadroom: ask the renderer to free what it can and wait up to 1 s for room (draws needing it are skipped)
        constexpr uint64_t kCompileHeadroom = 1100ull << 20;

        if (AppMemoryHeadroom() < kCompileHeadroom)
        {
          ReportMemoryShortage();

          for (int i = 0; i < 20 && AppMemoryHeadroom() < kCompileHeadroom; ++i)
          {
            std::unique_lock lock(mutex);

            if (wake.wait_for(lock, std::chrono::milliseconds(50), [&]
                              { return quit; }))
              return;
          }
        }

        const uint64_t before = Footprint();
#endif

        Build(*job);

        if (outstanding)
          outstanding->fetch_sub(1, std::memory_order_acq_rel);

#if defined(SST_APP_MEMORY_LIMITED)
        // (what each compile keeps: the big ones, and every one while memory is tight)
        const uint64_t after = Footprint();

        if (after > before + (24ull << 20) || AppMemoryHeadroom() < kCompileHeadroom)
          REXLOG_INFO("[sst-native] pipeline compiled in {:.0f} ms: the app's memory {:+} MB, {} MB left before the OS's memory limit", job->ms,
                      (int64_t(after) - int64_t(before)) >> 20, AppMemoryHeadroom() >> 20);
#endif
      }
    }

#if defined(SST_APP_MEMORY_LIMITED)
    static uint64_t Footprint()
    {
#if defined(__ANDROID__)
      return AndroidFootprint();
#else
      task_vm_info_data_t vi = {};
      mach_msg_type_number_t n = TASK_VM_INFO_COUNT;
      return task_info(mach_task_self(), TASK_VM_INFO, reinterpret_cast<task_info_t>(&vi), &n) == KERN_SUCCESS ? vi.phys_footprint : 0;
#endif
    }
#endif

    gfx::Device &device;
    std::atomic<int> *outstanding = nullptr; // The renderer's count of jobs queued or compiling: the loading hold
    std::unique_ptr<gfx::PipelineCache> cache;
    std::mutex mutex;
    std::condition_variable wake;
    std::deque<std::shared_ptr<Job>> queue;
    std::vector<std::thread> workers;
    bool quit = false;
    std::mutex built_mutex;
    uint32_t built = 0;
    double built_ms = 0, built_max = 0;
    std::atomic<bool> saving{false};
    size_t saved_bytes = 0;
  };
}
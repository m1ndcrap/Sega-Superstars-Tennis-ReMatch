// Native renderer: background pipeline compiles and the on-disk pipeline cache (gfx::PipelineCache)

#pragma once

#if defined(__ANDROID__)
#include "platform/android_app.h"
#endif
#include "gpu/native/renderer_internal.h"
#include "platform/paths.h"
#include "gpu/native/app_memory.h"

#include <exception>
#include <format>
#include <fstream>

#if defined(SST_APP_MEMORY_LIMITED) && !defined(__ANDROID__)
#include <mach/mach.h>
#endif

namespace sst::native
{
  using namespace renderer_detail;

  struct Renderer::PipelineWorkers
  {
    using Job = PipelineJob;

    PipelineWorkers(gfx::Device &device, uint32_t threads, bool use_library, bool fast_shaders, uint64_t pack_id, std::atomic<int> *outstanding) : device(device), outstanding(outstanding)
    {
      if (sst::cvars::native_shader_halves.Get())
      {
        // A file per shader pack: another pack's shaders would only fill it up
        const std::string base = fast_shaders ? "shaders_fast" : "shaders", name = std::format("{}_{:016X}", base, pack_id);
        std::error_code ec;
        std::vector<std::filesystem::path> old;

        for (const auto &e : std::filesystem::directory_iterator(sst::paths::FastCacheDir(), ec))
        {
          const std::string f = e.path().filename().string();

          std::error_code size_ec;

          // Reuse the previous shader cache if it is below 160 MB.
          if (f.ends_with(".vulkan.bin") && f.starts_with(base + "_") && f.size() == name.size() + 11 && f != name + ".vulkan.bin" && !std::filesystem::exists(sst::paths::FastCacheDir() / (name + ".vulkan.bin"), size_ec) &&
              e.file_size(size_ec) < (160u << 20))
          {
            std::filesystem::rename(e.path(), sst::paths::FastCacheDir() / (name + ".vulkan.bin"), size_ec);

            if (!size_ec)
              continue;
          }

          if (f.ends_with(".vulkan.bin") && (f == base + ".vulkan.bin" || (f.starts_with(base + "_") && f.size() == name.size() + 11)) && f != name + ".vulkan.bin")
            old.push_back(e.path());
        }

        for (const auto &p : old)
          std::filesystem::remove(p, ec);

        halves = device.OpenShaderHalves(sst::paths::FastCacheDir() / (name + ".bin"));
      }

      if (sst::cvars::native_shader_halves.Get())
        REXLOG_INFO("[sst-native] shaders compiled ahead of the draws: {}", halves ? "yes (VK_EXT_graphics_pipeline_library)" : "no, this graphics driver can't: each pair is compiled at its first draw");

      // SHADER PRECISION: FAST pipelines hold other shader code under the same names: a file of their own
      if (use_library)
        cache = device.OpenPipelineCache(sst::paths::FastCacheDir() / (fast_shaders ? "pipelines_fast.bin" : "pipelines.bin"));

      for (uint32_t i = 0; i < threads; ++i)
        workers.emplace_back([this, i]
                             { Main(i, false); });

#if defined(__ANDROID__)
      // While the game waits for a court's shaders its two big cores have nothing to do: two more threads compile on them
      for (uint32_t i = 0; i < 2; ++i)
        workers.emplace_back([this, i]
                             { Main(i, true); });
#endif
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
      SaveHalves();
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
        else if (halves && !job.whole && (job.pso = device.LinkPipeline(job.desc, true)))
          job.linked = true;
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

    // Optimising: the whole pipeline compiled after its linked version is already drawing (the driver drops what one shader writes and the other never reads). Behind everything a draw waits for
    void SubmitWhole(std::shared_ptr<Job> job)
    {
      {
        std::lock_guard lock(mutex);
        whole.push_back(std::move(job));
      }

      wake.notify_all();
    }

    // A shader the game just created: compiled before a draw asks, and kept ready
    void Prepare(const gfx::ShaderCode &code, bool vertex)
    {
      if (!halves || !code)
        return;

      {
        std::lock_guard lock(mutex);
        created.push_back({code, vertex});
      }

      wake.notify_all();
    }

    // Every shader of the pack, compiled into the cache file in the background, once per install (and again after a driver or shader change)
    void PreparePack(std::vector<std::pair<gfx::ShaderCode, bool>> list, uint64_t id)
    {
      gfx::PipelineCache *file = halves ? device.ShaderHalvesCache() : nullptr;

      if (!file || list.empty())
        return;

      pack_mark = std::format("{:016X} {}", id, list.size());
      pack_mark_path = sst::paths::FastCacheDir() / "shaders_prepared.txt";
      std::string was;

      if (std::ifstream in(pack_mark_path); in)
        std::getline(in, was);

      if (was == pack_mark && file->FileBytes() > (1u << 20))
      {
        REXLOG_INFO("[sst-native] shaders: all {} are prepared for this graphics driver (cache file {} KB)", list.size(), file->FileBytes() >> 10);
        return;
      }

      REXLOG_INFO("[sst-native] shaders: preparing all {} for this graphics driver in the background (once; {} KB so far)", list.size(), file->FileBytes() >> 10);

      {
        std::lock_guard lock(mutex);
        pack = std::move(list);
        pack_next = pack_done = 0;
        pack_t0 = halves_saved = std::chrono::steady_clock::now();
      }

      wake.notify_all();
    }

    // quiet: menus, movies, loading screens - every thread prepares the pack; in a match only one does
    void SetQuiet(bool on)
    {
      if (quiet.exchange(on) != on && on)
      {
        std::lock_guard lock(mutex);
        wake.notify_all();
      }
    }

    // The game is about to wait: the big cores' threads join in until the queue is empty
    void Burst()
    {
      {
        std::lock_guard lock(mutex);
        burst = true;
      }

      wake.notify_all();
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

    // For the log: shaders of the pack done / in all (0 of 0: nothing to do), created ones and whole pipelines waiting
    std::string Progress()
    {
      std::lock_guard lock(mutex);
      return halves ? std::format("shaders compiled ahead: {} created ones waiting, {} pipelines to optimise{}", created.size(), whole.size(), pack.empty() ? std::string() : std::format(", all shaders {} of {}", pack_done, pack.size())) : "shaders compiled ahead: no";
    }

    void SaveHalves()
    {
      gfx::PipelineCache *file = halves ? device.ShaderHalvesCache() : nullptr;

      if (!file)
        return;

      std::lock_guard lock(halves_save_mutex);

      try
      {
        const size_t bytes = file->Save();
        halves_saved = std::chrono::steady_clock::now();

        if (bytes)
          REXLOG_INFO("[sst-native] shaders compiled ahead: {} KB saved", bytes >> 10);
      }
      catch (const std::exception &e)
      {
        REXLOG_WARN("[sst-native] shaders compiled ahead: not saved ({})", e.what());
      }
    }

    // The next shader of the pack; true when there was one
    bool PreparePackShader()
    {
      std::pair<gfx::ShaderCode, bool> s;

      {
        std::lock_guard lock(mutex);

        if (pack_next >= pack.size())
          return false;

        s = pack[pack_next++];
      }

      const bool ok = device.PrepareShader(s.first, s.second, false);
      size_t done;
      bool last;

      {
        std::lock_guard lock(mutex);
        done = ++pack_done;
        pack_failed += ok ? 0 : 1;
        last = done == pack.size();
      }

      if (last)
      {
        SaveHalves();
        std::ofstream(pack_mark_path, std::ios::trunc) << pack_mark << "\n";
        REXLOG_INFO("[sst-native] shaders: all {} prepared in {:.0f} s ({} failed): later runs start with them", done, std::chrono::duration<double>(std::chrono::steady_clock::now() - pack_t0).count(), pack_failed);
        std::lock_guard lock(mutex);
        pack.clear();
        pack_next = pack_done = 0;
      }
      else if (done % 100 == 0)
      {
        // A session ended early goes on from here; the file grows to ~100 MB, so not often
        std::unique_lock lock(halves_save_mutex);
        const bool due = std::chrono::steady_clock::now() - halves_saved > std::chrono::seconds(60);

        if (due)
          halves_saved = std::chrono::steady_clock::now();

        lock.unlock();

        if (due)
          SaveHalves();
      }

      return true;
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
      // The shaders' own file: large, so at most once a minute, and not while the pack is on its way: it saves itself
      bool save_halves = false;

      if (gfx::PipelineCache *file = halves ? device.ShaderHalvesCache() : nullptr; file && file->Dirty())
      {
        std::lock_guard lock(mutex);
        save_halves = pack.empty();
      }

      if (save_halves)
      {
        std::lock_guard lock(halves_save_mutex);
        save_halves = std::chrono::steady_clock::now() - halves_saved > std::chrono::seconds(60);
      }

      if (!cache || (!cache->Dirty() && !save_halves))
        return;

#if defined(SST_APP_MEMORY_LIMITED)
      // Not while memory is very short: the cache copy it makes adds to the pressure; a failure there is caught
      if (AppMemoryHeadroom() < (1100ull << 20))
        return;
#endif

      if (saving.exchange(true))
        return;

      std::thread(
          [this, save_halves]
          {
            Save();

            if (save_halves)
              SaveHalves();

            saving = false;
          })
          .detach();
    }

    // big: on any core, the two fast ones too, so only while the game needs them little: when it waits for pipelines (Burst), and in menus, movies and loading screens
    void Main(uint32_t index, bool big)
    {
#if defined(_WIN32)
      SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL); // background
#elif defined(__ANDROID__)
      if (big)
        sst::android::AnyCoreThread();
      else
        sst::android::KeepOffBigCores("pipeline");
#endif

      (void)index;
      device.CompileWorkerThread();
#if defined(__ANDROID__)
      int nice = -100; // This thread's priority, once set
#endif

      for (;;)
      {
#if defined(SST_APP_MEMORY_LIMITED)
        // Extra workers (index > 0) take no job below kExtraHeadroom: a compile can take ~100 MB while it runs
        constexpr uint64_t kExtraHeadroom = 1500ull << 20;

        while ((index > 0 || big) && AppMemoryHeadroom() < kExtraHeadroom)
        {
          std::unique_lock lock(mutex);

          if (wake.wait_for(lock, std::chrono::milliseconds(100), [&]
                            { return quit; }))
            return;
        }
#endif

        std::shared_ptr<Job> job;
        std::pair<gfx::ShaderCode, bool> shader;
        bool for_draw = false;

        {
          std::unique_lock lock(mutex);

          // Precompile shaders on small cores during menus, movies and loading screens. Disable most gameplay compilation on Android to avoid FPS drops.
#if defined(__ANDROID__)
          constexpr bool kDuringPlay = false;
#else
          constexpr bool kDuringPlay = true;
#endif
          const auto idle = [&]
          { return quiet.load(std::memory_order_relaxed); };
          const auto pack_turn = [&]
          { return !big && pack_next < pack.size() && (idle() || (kDuringPlay && index == 0)); };
          const auto created_turn = [&]
          { return !big && !created.empty() && (idle() || kDuringPlay); };
          const auto whole_turn = [&] // Allow one worker during gameplay to reduce GPU load
          { return !big && !whole.empty() && (index == 0 || idle() || kDuringPlay); };
          const auto big_turn = [&]
          { return !queue.empty() && (burst || quiet.load(std::memory_order_relaxed)); };

          wake.wait(lock, [&]
                    { return quit || (big ? big_turn() : !queue.empty() || created_turn() || whole_turn() || pack_turn()); });

          if (quit)
            return;

          // First what draws wait for, then the shaders the game just created, then optimising, then the rest of the pack
          if (!queue.empty())
          {
            job = std::move(queue.front());
            queue.pop_front();
            for_draw = true;

            if (queue.empty())
              burst = false;
          }
          else if (whole_turn())
          {
            job = std::move(whole.front());
            whole.pop_front();
          }
          else if (created_turn())
          {
            shader = created.front();
            created.pop_front();
          }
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

#if defined(__ANDROID__)
        // What a draw waits for: normal; the rest well behind the game, the pack last of all
        if (const int want = for_draw ? 0 : job || shader.first ? 10
                                                                : 19;
            want != nice)
        {
          sst::android::RaiseCurrentThreadPriority(want, "pipeline");
          nice = want;
        }
#endif

        if (!job)
        {
          if (shader.first)
            device.PrepareShader(shader.first, shader.second, true);
          else
            PreparePackShader();

          continue;
        }

        Build(*job);

        if (outstanding && for_draw)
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
    // Shaders compiled on their own, ahead of the draws (sst_native_shader_halves)
    bool halves = false;
    std::deque<std::shared_ptr<Job>> whole;
    std::deque<std::pair<gfx::ShaderCode, bool>> created;
    std::vector<std::pair<gfx::ShaderCode, bool>> pack;
    size_t pack_next = 0, pack_done = 0, pack_failed = 0;
    std::string pack_mark;
    std::filesystem::path pack_mark_path;
    std::chrono::steady_clock::time_point pack_t0{}, halves_saved{};
    std::mutex halves_save_mutex;
    std::atomic<bool> quiet{true};
    bool burst = false;
    std::vector<std::thread> workers;
    bool quit = false;
    std::mutex built_mutex;
    uint32_t built = 0;
    double built_ms = 0, built_max = 0;
    std::atomic<bool> saving{false};
    size_t saved_bytes = 0;
  };
}
// Android: the phone, its big CPU cores, thread priorities and the Java activity's services

#include <map>
#include <cerrno>
#include <cstring>
#include "platform/android_app.h"
#include "platform/android_profile.h"

#include "platform/cvars.h"
#include "platform/paths.h"
#include <rex/logging/log_category.h>

#include <SDL3/SDL_system.h>

#include <android/api-level.h>
#include <dirent.h>
#include <dlfcn.h>
#include <jni.h>
#include <sched.h>
#include <sys/resource.h>
#include <sys/system_properties.h>
#include <unistd.h>

#include <algorithm>
#include <bit>
#include <atomic>
#include <cstdio>
#include <ctime>
#include <mutex>
#include <format>
#include <thread>
#include <string_view>
#include <unordered_map>
#include <vector>

SST_CVAR(bool, android_free_threads, true, "Android: no thread is tied to a core (the hot ones only get a higher priority; shader and pipeline compiling stays off the big cores)");
SST_CVAR(int32_t, android_helpers_little, -1, "Android: helper threads (morph / memexport workers, vertex decoding, pipeline and shader workers, the GPU progress thread) stay off the big cores so the game's and the render thread have them; -1 = when the phone has 2 big cores or fewer, 0 = never, 1 = always");
SST_CVAR(bool, android_perf_hint, true, "Android 13+: tell the system's power manager (ADPF performance hints) how long each game frame's work took against 1/60 s, so it raises the CPU clocks when frames run long");
SST_CVAR(int32_t, android_own_core, -1, "Android: the render thread and the game's rendering thread each get a big core of their own, so a wake-up of one never lands on the other's core and takes turns with it; -1 = when the phone has 2 or more big cores, 0 = never (both on all big cores), 1 = always");
SST_CVAR(bool, android_big_cores, true, "Android: the game's rendering thread and the render thread stay on the phone's big CPU cores (Snapdragon 845: cpu4-7); false leaves them to the scheduler");

namespace sst::android
{
  namespace
  {
    void RegisterHotThread();             // (below, with the ADPF session)
    std::atomic<uint64_t> g_hot_cores{0}; // the cores the hot threads were pinned to
    std::atomic<int32_t> g_ui_tid{0};     // SDL_main's thread (the UI / event loop)

    // A CPU's top clock in kHz, 0 if unknown
    uint64_t MaxFreq(unsigned cpu)
    {
      uint64_t khz = 0;

      if (FILE *f = std::fopen(std::format("/sys/devices/system/cpu/cpu{}/cpufreq/cpuinfo_max_freq", cpu).c_str(), "r"))
      {
        unsigned long long v = 0;

        if (std::fscanf(f, "%llu", &v) == 1)
          khz = v;

        std::fclose(f);
      }

      return khz;
    }

    std::string CoreList(uint64_t mask)
    {
      std::string out;

      for (unsigned i = 0; i < 64; ++i)
      {
        if (mask & (1ull << i))
          out += std::format("{}{}", out.empty() ? "" : ",", i);
      }

      return out;
    }
  }

  std::string Property(const char *name)
  {
    char value[PROP_VALUE_MAX] = {};
    return __system_property_get(name, value) > 0 ? std::string(value) : std::string();
  }

  int ApiLevel()
  {
    return android_get_device_api_level();
  }

  std::filesystem::path NativeLibraryDir()
  {
    Dl_info info{};

    if (dladdr(reinterpret_cast<const void *>(&NativeLibraryDir), &info) != 0 && info.dli_fname)
      return std::filesystem::path(info.dli_fname).parent_path();

    return {};
  }

  std::filesystem::path InternalDir()
  {
    const char *p = SDL_GetAndroidInternalStoragePath();
    return p ? std::filesystem::path(p) : std::filesystem::path();
  }

  uint64_t BigCores()
  {
    static const uint64_t mask = []
    {
      const unsigned n = std::min(64u, std::max(1u, std::thread::hardware_concurrency()));
      std::vector<uint64_t> freq(n);
      uint64_t lowest = ~0ull, highest = 0;

      for (unsigned i = 0; i < n; ++i)
      {
        freq[i] = MaxFreq(i);

        if (freq[i])
        {
          lowest = std::min(lowest, freq[i]);
          highest = std::max(highest, freq[i]);
        }
      }

      uint64_t m = 0;

      if (highest && highest > lowest)
      {
        for (unsigned i = 0; i < n; ++i)
        {
          if (freq[i] > lowest)
            m |= 1ull << i;
        }
      }

      return m;
    }();

    return mask;
  }

  void LogDevice()
  {
    g_ui_tid.store(int32_t(gettid()));
    const std::string model = Property("ro.product.model"), maker = Property("ro.product.manufacturer");
    std::string soc = Property("ro.soc.model");

    if (soc.empty())
      soc = Property("ro.board.platform");

    REXLOG_INFO("[sst-android] {} {} ({}), Android {} (API {}), {} CPUs (big cores: {})", maker, model, soc, Property("ro.build.version.release"), ApiLevel(), std::thread::hardware_concurrency(),
                BigCores() ? CoreList(BigCores()) : std::string("none told apart"));
    REXLOG_INFO("[sst-android] app folder {} (game data in assets/), internal {}, libraries {}", sst::paths::DataDir().string(), InternalDir().string(), NativeLibraryDir().string());
  }

  void RaiseCurrentThreadPriority(int nice, const char *what)
  {
    if (setpriority(PRIO_PROCESS, 0, std::clamp(nice, -20, 19)) != 0)
      REXLOG_INFO("[sst-android] {} thread: priority {} refused", what, nice);
  }

  void BoostCurrentThread(const char *what)
  {
    RaiseCurrentThreadPriority(-4, what);
    RegisterHotThread();
    profile::StartThread(what);
    const uint64_t big = BigCores();

    if (sst::cvars::android_free_threads.Get())
    {
      REXLOG_INFO("[sst-android] {} thread: not tied to a core (sst_android_free_threads)", what);
      return;
    }

    if (!big || !sst::cvars::android_big_cores.Get())
      return;

    // One big core each: the render thread the highest, the game's rendering thread the next (both wake each other every batch; sharing a core they'd take turns)
    uint64_t mask = big;
    const int own = sst::cvars::android_own_core.Get();

    if (own != 0 && std::popcount(big) >= 2)
    {
      const unsigned top = 63u - unsigned(std::countl_zero(big));
      const uint64_t rest = big & ~(1ull << top);
      const unsigned next = 63u - unsigned(std::countl_zero(rest));
      mask = std::strcmp(what, "render") == 0 ? (1ull << top) : (1ull << next);
    }

    cpu_set_t set;
    CPU_ZERO(&set);

    for (unsigned i = 0; i < 64; ++i)
    {
      if (mask & (1ull << i))
        CPU_SET(i, &set);
    }

    const bool ok = sched_setaffinity(0, sizeof(set), &set) == 0;

    if (ok)
      g_hot_cores.fetch_or(mask);

    REXLOG_INFO("[sst-android] {} thread on {} ({}){}", what, mask == big ? "the big cores" : "a big core of its own", CoreList(mask), ok ? "" : ": refused");
  }

  namespace
  {
    // ADPF (Android 13+, libandroid.so): looked up at run time, as the app also runs on Android 10-12
    struct Hints
    {
      using GetManager = void *(*)();
      using CreateSession = void *(*)(void *, const int32_t *, size_t, int64_t);
      using Report = int (*)(void *, int64_t);
      GetManager get_manager = nullptr;
      CreateSession create_session = nullptr;
      Report report = nullptr;
      void *session = nullptr;
      bool tried = false;
    };

    std::mutex g_hot_mutex;
    std::vector<int32_t> g_hot_tids; // the game's rendering thread and the render thread
    Hints g_hints;

    constexpr int64_t kFrameNs = 16'666'667;

    // The calling thread's CPU time (it runs, not waits), ns
    int64_t ThreadCpuNs()
    {
      timespec ts{};
      clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
      return int64_t(ts.tv_sec) * 1'000'000'000 + ts.tv_nsec;
    }

    int64_t WallNs()
    {
      timespec ts{};
      clock_gettime(CLOCK_MONOTONIC, &ts);
      return int64_t(ts.tv_sec) * 1'000'000'000 + ts.tv_nsec;
    }

    // The session with every hot thread registered so far (made again when one more registers); null without ADPF
    void *HintSession()
    {
      if (!sst::cvars::android_perf_hint.Get())
        return nullptr;

      std::lock_guard lock(g_hot_mutex);

      if (!g_hints.tried)
      {
        g_hints.tried = true;

        if (ApiLevel() >= 33)
          if (void *lib = dlopen("libandroid.so", RTLD_NOW | RTLD_LOCAL))
          {
            g_hints.get_manager = reinterpret_cast<Hints::GetManager>(dlsym(lib, "APerformanceHint_getManager"));
            g_hints.create_session = reinterpret_cast<Hints::CreateSession>(dlsym(lib, "APerformanceHint_createSession"));
            g_hints.report = reinterpret_cast<Hints::Report>(dlsym(lib, "APerformanceHint_reportActualWorkDuration"));
          }

        if (!g_hints.get_manager || !g_hints.create_session || !g_hints.report)
          REXLOG_INFO("[sst-android] performance hints (ADPF) not available (Android {} / API {})", Property("ro.build.version.release"), ApiLevel());
      }

      if (!g_hints.session && g_hints.report && !g_hot_tids.empty())
      {
        if (void *manager = g_hints.get_manager())
          g_hints.session = g_hints.create_session(manager, g_hot_tids.data(), g_hot_tids.size(), kFrameNs);

        REXLOG_INFO("[sst-android] performance hint session for {} thread(s), target 16.67 ms: {}", g_hot_tids.size(), g_hints.session ? "made" : "refused");
      }

      return g_hints.session;
    }

    void RegisterHotThread()
    {
      std::lock_guard lock(g_hot_mutex);
      g_hot_tids.push_back(int32_t(gettid()));
      g_hints.session = nullptr; // (made again with every thread: sessions can't add threads before Android 14)
    }

    // Per-thread frame accounting: CPU time vs wall time since the thread's last frame
    struct FrameClock
    {
      int64_t cpu0 = 0, wall0 = 0;
      double cpu_ms = 0, wall_ms = 0;
      uint32_t frames = 0;

      // Returns this frame's CPU ns (0 on the first call)
      int64_t Tick()
      {
        const int64_t cpu = ThreadCpuNs(), wall = WallNs();
        int64_t cpu_d = 0;

        if (wall0)
        {
          cpu_d = cpu - cpu0;
          cpu_ms += double(cpu_d) / 1e6;
          wall_ms += double(wall - wall0) / 1e6;
          ++frames;
        }

        cpu0 = cpu;
        wall0 = wall;
        return cpu_d;
      }
    };

    FrameClock g_game_clock;
    std::atomic<double> g_render_cpu_ms{0}, g_render_wall_ms{0};
    std::atomic<uint32_t> g_render_frames{0};
  }

  void ApplyThreadPlan(int plan)
  {
    struct Own
    {
      int nice = 0;
      cpu_set_t cores;
      int applied = 0;
    };

    static std::mutex s_mutex;
    static std::map<int32_t, Own> s_threads;
    static int s_logged = -1;
    std::lock_guard lock(s_mutex);
    std::vector<int32_t> hot;
    {
      std::lock_guard hot_lock(g_hot_mutex);
      hot = g_hot_tids;
    }

    const uint64_t big = BigCores();
    const unsigned n = std::min(64u, std::max(1u, std::thread::hardware_concurrency()));
    DIR *dir = opendir("/proc/self/task");

    if (!dir)
      return;

    int raised = 0, lowered = 0, moved = 0, refused = 0;
    std::map<int32_t, Own> seen;

    while (const dirent *e = readdir(dir))
    {
      const int32_t tid = std::atoi(e->d_name);

      if (tid <= 0)
        continue;

      Own own;

      if (const auto it = s_threads.find(tid); it != s_threads.end())
        own = it->second;
      else
      {
        errno = 0;
        own.nice = getpriority(PRIO_PROCESS, id_t(tid));

        if (errno || sched_getaffinity(tid, sizeof(own.cores), &own.cores) != 0)
          continue; // (gone)

        // Made by a hot thread under plan 1 or 2: its priority inherited
        if (own.nice == -10)
          own.nice = -4;
      }

      const bool is_hot = std::find(hot.begin(), hot.end(), tid) != hot.end();

      // As it set itself up: nothing touched under plan 0 all along
      if (plan != own.applied || plan != 0)
      {
        // -4: only the hot threads set it, the rest have it from the thread that made them. Below that: the vblank, the audio
        const bool critical = !is_hot && own.nice < -4;
        const int want = plan == 0 || critical ? own.nice : is_hot       ? -10
                                                        : own.nice == -4 ? 0
                                                                         : own.nice;
        const int now = getpriority(PRIO_PROCESS, id_t(tid));

        // The pipeline threads change their own as they go
        if (now != want && (is_hot || own.nice == -4))
        {
          if (setpriority(PRIO_PROCESS, id_t(tid), want) != 0)
            ++refused;
          else
            ++(want < now ? raised : lowered);
        }

        cpu_set_t cores = own.cores;

        if (plan == 2 && !is_hot && !critical && big)
        {
          CPU_ZERO(&cores);

          for (unsigned i = 0; i < n; ++i)
            if (!(big >> i & 1) && CPU_ISSET(i, &own.cores))
              CPU_SET(i, &cores);

          if (!CPU_COUNT(&cores))
            cores = own.cores;
        }

        cpu_set_t current;

        if (sched_getaffinity(tid, sizeof(current), &current) == 0 && !CPU_EQUAL(&current, &cores))
        {
          if (sched_setaffinity(tid, sizeof(cores), &cores) != 0)
            ++refused;
          else
            ++moved;
        }

        own.applied = plan;
      }

      seen.emplace(tid, own);
    }

    closedir(dir);
    s_threads = std::move(seen);

    if (!(s_logged >= 0 && (s_logged >> plan & 1)) || refused)
    {
      s_logged = (s_logged < 0 ? 0 : s_logged) | 1 << plan;
      static int s_lines = 0;

      if (s_lines++ < 12)
        REXLOG_INFO("[sst-android] thread plan {}: {} threads, {} raised, {} lowered, {} given other cores, {} refused", plan, s_threads.size(), raised, lowered, moved, refused);
    }
  }

  void AnyCoreThread()
  {
    const unsigned n = std::min(64u, std::max(1u, std::thread::hardware_concurrency()));
    cpu_set_t set;
    CPU_ZERO(&set);

    for (unsigned i = 0; i < n; ++i)
      CPU_SET(i, &set);

    sched_setaffinity(0, sizeof(set), &set);
    setpriority(PRIO_PROCESS, 0, 6);
  }

  void HelperThread(const char *what)
  {
    const uint64_t big = BigCores();
    const int32_t mode = sst::cvars::android_helpers_little.Get();
    const unsigned n = std::min(64u, std::max(1u, std::thread::hardware_concurrency()));
    const uint64_t all = n >= 64 ? ~0ull : (1ull << n) - 1;

    // Long compiles, which nothing in the frame waits for, still leave the big cores alone
    const bool compiles = std::strcmp(what, "pipeline") == 0 || std::strcmp(what, "shader") == 0;

    if (!compiles && sst::cvars::android_free_threads.Get())
      return;

    if (!big || mode == 0 || (mode < 0 && std::popcount(big) > 2) || !(all & ~big))
      return;

    cpu_set_t set;
    CPU_ZERO(&set);

    for (unsigned i = 0; i < n; ++i)
    {
      if (!(big & (1ull << i)))
        CPU_SET(i, &set);
    }

    const bool ok = sched_setaffinity(0, sizeof(set), &set) == 0;

    static std::mutex logged_mutex;
    static std::vector<std::string> logged;
    std::lock_guard lock(logged_mutex);

    if (std::find(logged.begin(), logged.end(), what) == logged.end())
    {
      logged.emplace_back(what);
      REXLOG_INFO("[sst-android] {} threads off the big cores (on {}){}", what, CoreList(all & ~big), ok ? "" : ": refused");
    }
  }

  namespace
  {
    // Every thread of the process: its CPU time since the last census (top ones logged), and threads confined to the hot threads' cores (they inherited the pin from the thread that made them, e.g. the game's own threads made by its rendering thread) moved to the other cores
    void ThreadCensus(double frames)
    {
      std::vector<int32_t> hot;

      {
        std::lock_guard lock(g_hot_mutex);
        hot = g_hot_tids;
      }

      const uint64_t hot_cores = g_hot_cores.load();
      const long ncpu = std::clamp<long>(sysconf(_SC_NPROCESSORS_CONF), 1, 64);
      const uint64_t all = ncpu >= 64 ? ~0ull : (1ull << ncpu) - 1;
      const uint64_t others = all & ~hot_cores;
      const double tick_ms = 1000.0 / std::max(1L, sysconf(_SC_CLK_TCK));
      static std::unordered_map<int, uint64_t> prev;
      std::unordered_map<int, uint64_t> now;
      struct Row
      {
        double ms;
        std::string name;
        int tid, cpu;
        bool hot;
      };
      std::vector<Row> rows;
      std::string moved;
      unsigned moved_count = 0;

      DIR *dir = opendir("/proc/self/task");

      if (!dir)
        return;

      while (dirent *e = readdir(dir))
      {
        const int tid = std::atoi(e->d_name);

        if (tid <= 0)
          continue;

        std::string stat;

        if (FILE *f = std::fopen(std::format("/proc/self/task/{}/stat", tid).c_str(), "r"))
        {
          char buf[1024];
          const size_t n = std::fread(buf, 1, sizeof(buf) - 1, f);
          std::fclose(f);
          stat.assign(buf, n);
        }

        const size_t open = stat.find('('), close = stat.rfind(')');

        if (open == std::string::npos || close == std::string::npos || close < open)
          continue;

        const std::string name = stat.substr(open + 1, close - open - 1);

        // Fields after the name, from field 3 (state): utime is field 14, stime 15, processor 39
        std::vector<std::string_view> fields;
        std::string_view rest(stat.c_str() + close + 2);

        while (!rest.empty())
        {
          const size_t sp = rest.find(' ');
          fields.push_back(rest.substr(0, sp));
          rest = sp == std::string_view::npos ? std::string_view() : rest.substr(sp + 1);
        }

        if (fields.size() < 37)
          continue;

        const uint64_t ticks = std::strtoull(std::string(fields[11]).c_str(), nullptr, 10) + std::strtoull(std::string(fields[12]).c_str(), nullptr, 10);
        const int cpu = std::atoi(std::string(fields[36]).c_str());
        now[tid] = ticks;
        const auto it = prev.find(tid);
        const bool is_hot = std::find(hot.begin(), hot.end(), tid) != hot.end();
        rows.push_back({double(ticks - (it != prev.end() ? it->second : ticks)) * tick_ms / std::max(1.0, frames), name, tid, cpu, is_hot});

        if (!is_hot && hot_cores && others)
        {
          cpu_set_t set;
          CPU_ZERO(&set);

          if (sched_getaffinity(tid, sizeof(set), &set) == 0)
          {
            uint64_t mask = 0;

            for (unsigned i = 0; i < 64; ++i)
            {
              if (CPU_ISSET(i, &set))
                mask |= 1ull << i;
            }

            // The UI loop's thread too: it pumps SDL's events and can land on a hot core
            const bool ui = tid == g_ui_tid.load() && (mask & hot_cores) != 0;

            if (mask && ((mask & ~hot_cores) == 0 || ui))
            {
              CPU_ZERO(&set);

              for (unsigned i = 0; i < 64; ++i)
              {
                if (others & (1ull << i))
                  CPU_SET(i, &set);
              }

              if (sched_setaffinity(tid, sizeof(set), &set) == 0)
              {
                ++moved_count;

                if (moved.size() < 400)
                  moved += std::format("{}{}({})", moved.empty() ? "" : ", ", name, tid);
              }
            }
          }
        }
      }

      closedir(dir);
      prev = std::move(now);

      if (moved_count)
        REXLOG_INFO("[sst-android] {} thread(s) were confined to the hot threads' cores ({}), made by them: moved to {}: {}", moved_count, CoreList(hot_cores), CoreList(others), moved);

      std::sort(rows.begin(), rows.end(), [](const Row &a, const Row &b)
                { return a.ms > b.ms; });
      std::string top;

      for (size_t i = 0; i < rows.size() && i < 10 && rows[i].ms >= 0.05; ++i)
        top += std::format("{}{}({}{}) {:.2f} ms on cpu{}", i ? "; " : "", rows[i].name, rows[i].tid, rows[i].hot ? ", hot" : "", rows[i].ms, rows[i].cpu);

      if (!top.empty())
        REXLOG_INFO("[sst-android] busiest threads (CPU per game frame, the core they last ran on): {}", top);

      profile::Report();
    }
  }

  namespace
  {
    // The clocks the hot cores and the GPU ran at, sampled about once a second: a warm phone, or one saving power, lowers them long before the thermal state says so
    struct Clocks
    {
      struct Row
      {
        std::string label, now_path, cap_path;
        double scale = 1, sum = 0;
        long low = 0, cap_low = 0, top = 0;
        unsigned count = 0;
      };

      std::vector<Row> rows;
      bool ready = false;

      static long Read(const std::string &path)
      {
        long v = -1;

        if (FILE *f = path.empty() ? nullptr : std::fopen(path.c_str(), "r"))
        {
          if (std::fscanf(f, "%ld", &v) != 1)
            v = -1;

          std::fclose(f);
        }

        return v;
      }

      void Init()
      {
        ready = true;
        const uint64_t big = BigCores();
        const unsigned n = std::min(64u, std::max(1u, std::thread::hardware_concurrency()));
        auto cpu = [&](unsigned i, const char *what)
        {
          const std::string dir = std::format("/sys/devices/system/cpu/cpu{}/cpufreq/", i);
          Row r;
          r.label = std::format("{} (cpu{})", what, i);
          r.now_path = dir + "scaling_cur_freq";
          r.cap_path = dir + "scaling_max_freq";
          r.scale = 1e-3;
          r.top = Read(dir + "cpuinfo_max_freq");

          if (Read(r.now_path) > 0)
            rows.push_back(r);
        };

        cpu(big ? unsigned(63 - std::countl_zero(big)) : n - 1, "big cores");

        if (big && !(big & 1))
          cpu(0, "small cores");

        for (const char *path : {"/sys/class/kgsl/kgsl-3d0/gpuclk", "/sys/class/kgsl/kgsl-3d0/devfreq/cur_freq"})
        {
          if (Read(path) > 0)
          {
            Row r;
            r.label = "GPU";
            r.now_path = path;
            r.cap_path = "/sys/class/kgsl/kgsl-3d0/devfreq/max_freq";
            r.scale = 1e-6;
            r.top = Read("/sys/class/kgsl/kgsl-3d0/max_gpuclk");
            rows.push_back(r);
            break;
          }
        }

        if (rows.empty())
          REXLOG_INFO("[sst-android] clocks: this device doesn't let apps read them");
      }

      void Sample()
      {
        if (!ready)
          Init();

        for (Row &r : rows)
        {
          const long now = Read(r.now_path), cap = Read(r.cap_path);

          if (now <= 0)
            continue;

          r.sum += double(now);
          r.low = r.count ? std::min(r.low, now) : now;

          if (cap > 0)
            r.cap_low = r.cap_low ? std::min(r.cap_low, cap) : cap;

          ++r.count;
        }
      }

      void Log()
      {
        std::string text;

        for (Row &r : rows)
        {
          if (!r.count)
            continue;

          text += std::format("{}{} {:.0f} MHz avg, {:.0f} lowest", text.empty() ? "" : "; ", r.label, r.sum / r.count * r.scale, double(r.low) * r.scale);

          if (r.top > 0)
            text += std::format(" of {:.0f}", double(r.top) * r.scale);

          if (r.cap_low > 0 && r.top > 0 && r.cap_low < r.top)
            text += std::format(" (the system allowed {:.0f})", double(r.cap_low) * r.scale);

          r.sum = 0;
          r.count = 0;
          r.low = r.cap_low = 0;
        }

        // Thermal headroom (Android 12+): 1.0 is where the system starts to throttle hard
        using Acquire = void *(*)();
        using Headroom = float (*)(void *, int);
        static void *lib = dlopen("libandroid.so", RTLD_NOW);
        static auto acquire = lib ? reinterpret_cast<Acquire>(dlsym(lib, "AThermal_acquireManager")) : nullptr;
        static auto headroom = lib ? reinterpret_cast<Headroom>(dlsym(lib, "AThermal_getThermalHeadroom")) : nullptr;
        static void *manager = acquire && headroom ? acquire() : nullptr;

        if (manager)
        {
          if (const float h = headroom(manager, 0); h == h && h > 0) // (NaN: not supported)
            text += std::format("{}heat {:.2f} of 1.00", text.empty() ? "" : "; ", h);
        }

        if (!text.empty())
          REXLOG_INFO("[sst-android] clocks: {}", text);
      }
    };

    Clocks g_clocks; // The game's rendering thread only
  }

  void GameFrameDone()
  {
    static unsigned clock_frames = 0;

    if (++clock_frames % 60 == 0)
      g_clocks.Sample();

    const int64_t cpu_ns = g_game_clock.Tick();

    if (cpu_ns > 0)
      if (void *session = HintSession())
        g_hints.report(session, std::clamp<int64_t>(cpu_ns, 1, 1'000'000'000));

    // (an early census too: threads the game made from its pinned rendering thread are let go 2 s in, not 10)
    static unsigned early = 0;

    if (early < 120 && ++early == 120)
      ThreadCensus(120);

    if (g_game_clock.frames >= 600)
    {
      const double f = g_game_clock.frames, rf = std::max(1u, g_render_frames.exchange(0));
      const double rc = g_render_cpu_ms.exchange(0) / rf, rw = g_render_wall_ms.exchange(0) / rf;
      REXLOG_INFO("[sst-android] thread load per frame: game thread {:.2f} ms on a CPU of {:.2f} ms ({:.0f}%), render thread {:.2f} ms of {:.2f} ms ({:.0f}%) - the rest waiting, or ready but not running",
                  g_game_clock.cpu_ms / f, g_game_clock.wall_ms / f, 100.0 * g_game_clock.cpu_ms / std::max(1e-6, g_game_clock.wall_ms), rc, rw, 100.0 * rc / std::max(1e-6, rw));
      ThreadCensus(f);
      g_clocks.Log();
      g_game_clock.cpu_ms = g_game_clock.wall_ms = 0;
      g_game_clock.frames = 0;
    }
  }

  void RenderFrameDone()
  {
    thread_local FrameClock clock;
    clock.Tick();

    if (clock.frames)
    {
      g_render_cpu_ms.fetch_add(clock.cpu_ms);
      g_render_wall_ms.fetch_add(clock.wall_ms);
      g_render_frames.fetch_add(clock.frames);
      clock.cpu_ms = clock.wall_ms = 0;
      clock.frames = 0;
    }
  }

  bool Restart()
  {
    // SSTActivity.restartApp(): a helper activity in a process of its own opens the game once this process has ended
    JNIEnv *env = static_cast<JNIEnv *>(SDL_GetAndroidJNIEnv());
    jobject activity = static_cast<jobject>(SDL_GetAndroidActivity());

    if (!env || !activity)
      return false;

    bool ok = false;
    jclass cls = env->GetObjectClass(activity);
    jmethodID restart = cls ? env->GetMethodID(cls, "restartApp", "()Z") : nullptr;

    if (restart)
      ok = env->CallBooleanMethod(activity, restart) == JNI_TRUE;

    if (env->ExceptionCheck())
    {
      env->ExceptionClear();
      ok = false;
    }

    if (cls)
      env->DeleteLocalRef(cls);

    env->DeleteLocalRef(activity);
    return ok;
  }
}
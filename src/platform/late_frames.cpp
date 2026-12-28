// Why a frame came late (late_frames.h)

#include "platform/late_frames.h"

#include "platform/android_app.h"
#include "platform/cvars.h"
#include <rex/logging/log_category.h>

#include <fcntl.h>
#include <sched.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <format>
#include <mutex>
#include <string>
#include <thread>

SST_CVAR(bool, android_late_frames, true, "Android: when a frame misses a display refresh, log what the game's and the render thread did in the frames before it (running, ready without a core, waiting for what)");

SST_CVAR(bool, android_plan_test, false, "Android: in matches, try the ways to share the cores in turn (sst_android_thread_plan), 300 frames each, and log how each did. false = only sst_android_thread_plan");
SST_CVAR(int32_t, android_thread_plan, 2, "Android, in matches: how the other threads share the cores with the game's and the render thread: 0 as before, 1 those two far ahead in priority, 2 also everything else kept off the big cores");

namespace sst::android::late
{
  namespace
  {
    using Clock = std::chrono::steady_clock;

    struct Frame
    {
      double wall = 0, cpu = 0, ready = 0; // ms
      Waits w;
      int core = -1;
      bool counted = false;
    };

    constexpr unsigned kRing = 8;
    // A late swap is of the frame the game ended one or two frames ago: these last ones count as the late ones
    constexpr unsigned kLook = 3;

    struct Sum
    {
      double wall = 0, cpu = 0, ready = 0;
      Waits w;
      unsigned n = 0;

      void Add(const Frame &f)
      {
        wall += f.wall;
        cpu += f.cpu;
        ready += f.ready;
        w.renderer += f.w.renderer;
        w.idle += f.w.idle;
        w.gpu += f.w.gpu;
        w.morphs += f.w.morphs;
        w.gpu_ms += f.w.gpu_ms;
        w.draws += f.w.draws;
        ++n;
      }
    };

    struct Track
    {
      Frame ring[kRing];
      unsigned long long frames = 0;
      Sum late, normal;
    };

    std::mutex g_mutex;
    Track g_game, g_render;
    unsigned g_swaps = 0, g_late = 0, g_logged = 0;

    // The plans tried in turn: frames of matches only, and not the first ones after a change
    constexpr int kPlans = 3;
    constexpr unsigned kPlanFrames = 300, kSettle = 30, kMatchDraws = 200;

    struct PlanSum
    {
      Sum game, render;
      unsigned swaps = 0, late = 0;
    };

    PlanSum g_plans[kPlans];
    int g_plan = 0;
    unsigned g_plan_swaps = 0, g_idle_swaps = 0, g_match_draws = 0, g_out_of_match = 1000;

    bool PlanCounts() { return g_match_draws >= kMatchDraws && g_plan_swaps >= kSettle; }

    void Apply(int plan)
    {
      std::thread([plan]
                  { ApplyThreadPlan(plan); })
          .detach();
    }

    // Per thread: the clocks at the last call
    struct Meter
    {
      Clock::time_point at{};
      double cpu = 0, ready = 0;
      int fd = -2;

      ~Meter()
      {
        if (fd >= 0)
          close(fd);
      }
    };

    Frame Measure(const Waits &w)
    {
      static thread_local Meter m;
      const auto now = Clock::now();
      timespec ts = {};
      clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
      const double cpu = double(ts.tv_sec) * 1e3 + double(ts.tv_nsec) * 1e-6;
      double ready = 0;

      if (m.fd == -2)
        m.fd = open("/proc/thread-self/schedstat", O_RDONLY | O_CLOEXEC);

      // "<ran ns> <ready but waiting for a core ns> <times run>"
      if (char text[96]; m.fd >= 0)
      {
        if (const ssize_t n = pread(m.fd, text, sizeof(text) - 1, 0); n > 0)
        {
          text[n] = 0;
          char *end = nullptr;
          std::strtoull(text, &end, 10);
          ready = double(std::strtoull(end, nullptr, 10)) * 1e-6;
        }
      }

      Frame f;
      f.w = w;
      f.core = sched_getcpu();

      if (m.at.time_since_epoch().count())
      {
        f.wall = std::chrono::duration<double, std::milli>(now - m.at).count();
        f.cpu = cpu - m.cpu;
        f.ready = ready - m.ready;
      }

      m.at = now;
      m.cpu = cpu;
      m.ready = ready;
      return f;
    }

    void Note(Track &t, const Frame &f)
    {
      std::lock_guard lock(g_mutex);
      Frame &slot = t.ring[t.frames++ % kRing];

      // Falls out of the ring without having been late
      if (t.frames > kRing && !slot.counted)
        t.normal.Add(slot);

      slot = f;

      if (&t == &g_render)
        g_match_draws = f.w.draws;

      if (PlanCounts())
        (&t == &g_render ? g_plans[g_plan].render : g_plans[g_plan].game).Add(f);
    }

    std::string Text(const Frame &f, bool game)
    {
      if (game)
        return std::format("{:.1f} = ran {:.1f}, no core {:.1f}, for the renderer {:.1f}, other {:.1f} (cpu{})", f.wall, f.cpu, f.ready, f.w.renderer, f.wall - f.cpu - f.ready - f.w.renderer, f.core);

      return std::format("{:.1f} = ran {:.1f}, no core {:.1f}, idle {:.1f}, GPU {:.1f}, morphs {:.1f}, other {:.1f} ({} draws, GPU frame {:.1f}, cpu{})", f.wall, f.cpu, f.ready, f.w.idle, f.w.gpu, f.w.morphs,
                         f.wall - f.cpu - f.ready - f.w.idle - f.w.gpu - f.w.morphs, f.w.draws, f.w.gpu_ms, f.core);
    }

    std::string Text(const Sum &s, bool game)
    {
      if (!s.n)
        return "none";

      const double n = s.n;
      Frame f;
      f.wall = s.wall / n;
      f.cpu = s.cpu / n;
      f.ready = s.ready / n;
      f.w = {s.w.renderer / n, s.w.idle / n, s.w.gpu / n, s.w.morphs / n, s.w.gpu_ms / n, unsigned(s.w.draws / n)};
      return Text(f, game);
    }
  }

  void GameFrame(const Waits &w)
  {
    if (sst::cvars::android_late_frames.Get())
      Note(g_game, Measure(w));
  }

  void RenderFrame(const Waits &w)
  {
    if (sst::cvars::android_late_frames.Get())
      Note(g_render, Measure(w));
  }

  void Swap(unsigned long long refreshes)
  {
    if (!sst::cvars::android_late_frames.Get())
      return;

    std::string line, summary;
    {
      std::lock_guard lock(g_mutex);
      ++g_swaps;

      if (PlanCounts())
      {
        ++g_plans[g_plan].swaps;
        g_plans[g_plan].late += refreshes >= 2;
      }

      if (const bool test = sst::cvars::android_plan_test.Get(); test && g_match_draws >= kMatchDraws)
      {
        if (++g_plan_swaps >= kSettle + kPlanFrames)
        {
          g_plan = (g_plan + 1) % kPlans;
          g_plan_swaps = 0;
          Apply(g_plan);
        }
      }
      else if (!test)
      {
        // Menus and loading: as each thread set itself up
        g_out_of_match = g_match_draws >= kMatchDraws ? 0 : std::min(g_out_of_match + 1, 1000u);
        const int plan = g_out_of_match < 60 ? std::clamp(sst::cvars::android_thread_plan.Get(), 0, kPlans - 1) : 0;
        ++g_plan_swaps;

        // Again every 10 s, for threads made since
        if (plan != g_plan || (plan && ++g_idle_swaps >= 600))
        {
          if (plan != g_plan)
            g_plan_swaps = 0;

          g_plan = plan;
          g_idle_swaps = 0;
          Apply(plan);
        }
      }

      if (refreshes >= 2)
      {
        ++g_late;
        const bool log = g_logged < 10;

        for (Track *t : {&g_game, &g_render})
        {
          const bool game = t == &g_game;

          for (unsigned i = 0; i < kLook && i < t->frames; ++i)
          {
            Frame &f = t->ring[(t->frames - 1 - i) % kRing];

            if (!f.counted)
              t->late.Add(f);

            f.counted = true;

            if (log)
              line += std::format("{}{}", i ? "; " : game ? " | game: "
                                                          : " | render: ",
                                  Text(f, game));
          }
        }

        if (log)
        {
          ++g_logged;
          line = std::format("[sst-late] a swap {} refreshes after the last. Last frames, newest first, ms{}", refreshes, line);
        }
      }

      if (g_swaps >= 600)
      {
        summary = std::format("[sst-late] {} of {} swaps late. Average frame, ms: game around a late one ({}): {}; otherwise: {} | render around a late one ({}): {}; otherwise: {}", g_late, g_swaps, g_game.late.n, Text(g_game.late, true),
                              Text(g_game.normal, true), g_render.late.n, Text(g_render.late, false), Text(g_render.normal, false));

        for (int p = 0; p < kPlans; ++p)
        {
          if (const PlanSum &s = g_plans[p]; s.swaps)
            summary += std::format("\n[sst-late] thread plan {} so far, matches only: {} swaps, {:.1f}% late, {:.2f} fps | game: {} | render: {}", p, s.swaps, 100.0 * s.late / s.swaps, s.render.wall > 0 ? 1000.0 * s.render.n / s.render.wall : 0.0, Text(s.game, true), Text(s.render, false));
        }

        g_game.late = g_game.normal = g_render.late = g_render.normal = Sum{};
        g_swaps = g_late = g_logged = 0;
      }
    }

    if (!line.empty())
      REXLOG_INFO("{}", line);

    if (!summary.empty())
      REXLOG_INFO("{}", summary);
  }
}
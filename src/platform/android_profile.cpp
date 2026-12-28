// Sampling profiler for performance-critical threads.

#include "platform/android_profile.h"

#include "platform/cvars.h"
#include <rex/logging/log_category.h>

#include <link.h>
#include <signal.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <format>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

SST_CVAR(bool, android_profile, true, "Android: note every 7 ms of CPU time where the game's and the render thread are, and log the counts by function (a few microseconds per second of play). For finding what to speed up");

namespace sst::android::profile
{
  namespace
  {
    constexpr uint32_t kSamples = 8192;
    constexpr int kThreads = 4;

    struct Thread
    {
      char name[24] = {};
      std::atomic<uint32_t> written{0};
      uint32_t read = 0;
      std::atomic<uintptr_t> pc[kSamples] = {}, lr[kSamples] = {};
    };

    Thread *g_threads[kThreads] = {};
    int g_count = 0;
    std::mutex g_mutex;

    // Signal-safe sampling without allocations or locks.
    void OnSample(int, siginfo_t *info, void *context)
    {
      const int saved = errno;

      if (auto *t = static_cast<Thread *>(info->si_value.sival_ptr); t && info->si_code == SI_TIMER)
      {
        const auto *uc = static_cast<const ucontext_t *>(context);
        const uint32_t i = t->written.load(std::memory_order_relaxed);
        t->pc[i % kSamples].store(uintptr_t(uc->uc_mcontext.pc), std::memory_order_relaxed);
        t->lr[i % kSamples].store(uintptr_t(uc->uc_mcontext.regs[30]), std::memory_order_relaxed);
        t->written.store(i + 1, std::memory_order_release);
      }

      errno = saved;
    }

    struct Module
    {
      std::string name;
      uintptr_t base = 0, begin = 0, end = 0;
      const uint8_t *frames = nullptr; // .eh_frame_hdr function table
      size_t frames_size = 0;
    };

    int AddModule(dl_phdr_info *info, size_t, void *out)
    {
      Module m;
      const std::string_view path(info->dlpi_name ? info->dlpi_name : "");
      m.name = std::string(path.substr(path.rfind('/') + 1));
      m.base = info->dlpi_addr;

      if (m.name.starts_with("lib"))
        m.name.erase(0, 3);

      if (m.name.ends_with(".so"))
        m.name.resize(m.name.size() - 3);

      for (int i = 0; i < info->dlpi_phnum; ++i)
      {
        const auto &p = info->dlpi_phdr[i];

        if (p.p_type == PT_LOAD && (p.p_flags & PF_X))
        {
          const uintptr_t b = m.base + p.p_vaddr, e = b + p.p_memsz;
          m.begin = m.begin ? std::min(m.begin, b) : b;
          m.end = std::max(m.end, e);
        }
        else if (p.p_type == PT_GNU_EH_FRAME)
        {
          m.frames = reinterpret_cast<const uint8_t *>(m.base + p.p_vaddr);
          m.frames_size = p.p_memsz;
        }
      }

      if (m.end)
        static_cast<std::vector<Module> *>(out)->push_back(std::move(m));

      return 0;
    }

    // Resolve an address to its module and function offset.
    std::string Where(const std::vector<Module> &modules, uintptr_t at)
    {
      for (const Module &m : modules)
      {
        if (at < m.begin || at >= m.end)
          continue;

        uintptr_t start = at & ~uintptr_t(63);

        // Validate the frame header and table encoding.
        if (m.frames && m.frames_size >= 12 && m.frames[0] == 1 && (m.frames[1] & 0x0F) == 0x0B && m.frames[2] == 0x03 && m.frames[3] == 0x3B)
        {
          uint32_t count = 0;
          std::memcpy(&count, m.frames + 8, 4);
          count = uint32_t(std::min<size_t>(count, (m.frames_size - 12) / 8));
          uint32_t lo = 0, hi = count;

          while (lo < hi)
          {
            const uint32_t mid = (lo + hi) / 2;
            int32_t rel;
            std::memcpy(&rel, m.frames + 12 + size_t(mid) * 8, 4);

            if (reinterpret_cast<uintptr_t>(m.frames) + intptr_t(rel) <= at)
              lo = mid + 1;
            else
              hi = mid;
          }

          if (lo)
          {
            int32_t rel;
            std::memcpy(&rel, m.frames + 12 + size_t(lo - 1) * 8, 4);
            start = reinterpret_cast<uintptr_t>(m.frames) + intptr_t(rel);
          }
        }

        return std::format("{}+{:X}", m.name, start - m.base);
      }

      return "?";
    }
  }

  void StartThread(const char *what)
  {
    if (!sst::cvars::android_profile.Get())
      return;

    std::lock_guard lock(g_mutex);

    if (g_count >= kThreads)
      return;

    if (!g_count)
    {
      struct sigaction action = {};
      action.sa_sigaction = OnSample;
      action.sa_flags = SA_SIGINFO | SA_RESTART | SA_ONSTACK;
      sigemptyset(&action.sa_mask);

      if (sigaction(SIGPROF, &action, nullptr) != 0)
        return;
    }

    auto *t = new Thread; // Keep alive for delayed signals
    std::strncpy(t->name, what, sizeof(t->name) - 1);

    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGPROF);
    pthread_sigmask(SIG_UNBLOCK, &set, nullptr);

    sigevent event = {};
    event.sigev_notify = SIGEV_THREAD_ID;
    event.sigev_signo = SIGPROF;
    event.sigev_value.sival_ptr = t;
    event.sigev_notify_thread_id = gettid();
    timer_t timer;
    itimerspec every = {};
    every.it_interval.tv_nsec = every.it_value.tv_nsec = 7'000'000;

    if (timer_create(CLOCK_THREAD_CPUTIME_ID, &event, &timer) != 0 || timer_settime(timer, 0, &every, nullptr) != 0)
    {
      REXLOG_INFO("[sst-prof] {} thread: no profile timer ({})", what, std::strerror(errno));
      delete t;
      return;
    }

    g_threads[g_count++] = t;
    REXLOG_INFO("[sst-prof] {} thread: where its CPU time goes, sampled every 7 ms of it (sst_android_profile)", what);
  }

  void Report()
  {
    std::lock_guard lock(g_mutex);

    if (!g_count)
      return;

    std::vector<Module> modules;
    dl_iterate_phdr(AddModule, &modules);

    for (int n = 0; n < g_count; ++n)
    {
      Thread &t = *g_threads[n];
      const uint32_t end = t.written.load(std::memory_order_acquire);
      const uint32_t begin = end - t.read > kSamples ? end - kSamples : t.read;
      t.read = end;
      std::map<std::string, uint32_t> by_function;
      std::map<uintptr_t, std::string> known;

      const auto where = [&](uintptr_t at) -> const std::string &
      {
        auto [it, added] = known.try_emplace(at);

        if (added)
          it->second = Where(modules, at);

        return it->second;
      };

      for (uint32_t i = begin; i != end; ++i)
      {
        std::string f = where(t.pc[i % kSamples].load(std::memory_order_relaxed));

        // Include callers for external library functions.
        if (!f.starts_with("main+"))
          f += "<" + where(t.lr[i % kSamples].load(std::memory_order_relaxed));

        ++by_function[f];
      }

      std::vector<std::pair<uint32_t, std::string>> rows;

      for (auto &[f, count] : by_function)
        rows.emplace_back(count, f);

      std::sort(rows.begin(), rows.end(), [](const auto &a, const auto &b)
                { return a.first > b.first; });
      std::string out;

      for (size_t i = 0; i < rows.size() && i < 70; ++i)
        out += std::format(" {} {};", rows[i].second, rows[i].first);

      if (!out.empty())
        REXLOG_INFO("[sst-prof] {} thread, {} samples in {} functions:{}", static_cast<const char *>(t.name), end - begin, rows.size(), out);
    }
  }
}
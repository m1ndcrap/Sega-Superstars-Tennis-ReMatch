#include "debug/thread_dump.h"

#include <rex/logging/log_category.h>

#if defined(__APPLE__)
#include <mach/mach.h>
#include <mach/thread_info.h>
#include <pthread.h>
#include <sched.h>

#include <dlfcn.h>
#include <mach-o/dyld.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#endif

namespace sst::debug
{
  void DumpThreads(const char *reason)
  {
#if defined(__APPLE__)
    thread_act_array_t threads = nullptr;
    mach_msg_type_number_t count = 0;

    if (task_threads(mach_task_self(), &threads, &count) != KERN_SUCCESS)
    {
      REXLOG_WARN("[sst-threads] {}: task_threads failed", reason);
      return;
    }

    REXLOG_INFO("[sst-threads] ---- {}: {} threads (state: 1 running, 2 stopped, 3 waiting, 4 uninterruptible, 5 halted) ----", reason, count);

    for (mach_msg_type_number_t i = 0; i < count; ++i)
    {
      thread_basic_info_data_t bi{};
      mach_msg_type_number_t n = THREAD_BASIC_INFO_COUNT;
      const bool basic = thread_info(threads[i], THREAD_BASIC_INFO, thread_info_t(&bi), &n) == KERN_SUCCESS;

      char name[64] = {};
      int policy = -1;
      sched_param sp{};

      if (pthread_t pt = pthread_from_mach_thread_np(threads[i]))
      {
        pthread_getname_np(pt, name, sizeof(name));
        pthread_getschedparam(pt, &policy, &sp);
      }

      int cur_pri = -1, base_pri = -1;
#if defined(THREAD_EXTENDED_INFO)
      thread_extended_info_data_t ei{};
      mach_msg_type_number_t en = THREAD_EXTENDED_INFO_COUNT;

      if (thread_info(threads[i], THREAD_EXTENDED_INFO, thread_info_t(&ei), &en) == KERN_SUCCESS)
      {
        cur_pri = ei.pth_curpri;
        base_pri = ei.pth_priority;

        if (!name[0])
          std::strncpy(name, ei.pth_name, sizeof(name) - 1);
      }
#endif

      if (basic)
      {
        const double cpu_s = bi.user_time.seconds + bi.user_time.microseconds / 1e6 + bi.system_time.seconds + bi.system_time.microseconds / 1e6;
        REXLOG_INFO("[sst-threads] {:3} '{}': policy {} ({}), sched pri {}, base {} now {}, state {}{}, cpu {:.1f}%, {:.2f} s", i, name[0] ? name : "?", policy, policy == SCHED_FIFO ? "FIFO" : policy == SCHED_RR  ? "RR"
                                                                                                                                                                                             : policy == SCHED_OTHER ? "other"
                                                                                                                                                                                                                     : "?",
                    sp.sched_priority, base_pri, cur_pri, bi.run_state, (bi.flags & TH_FLAGS_IDLE) ? " idle" : "", bi.cpu_usage / 10.0, cpu_s);
      }

      mach_port_deallocate(mach_task_self(), threads[i]);
    }

    vm_deallocate(mach_task_self(), vm_address_t(threads), count * sizeof(thread_act_t));
    REXLOG_INFO("[sst-threads] ---- end ----");
#else
    (void)reason;
#endif
  }
}

#if defined(__APPLE__)
namespace
{
  constexpr int kMaxFrames = 14;

  struct Stack
  {
    uintptr_t pc[kMaxFrames];
    int count = 0;
  };

  // Read a suspended thread's registers and frame chain without allocating (heap lock risk)
  bool ReadStack(thread_act_t t, uintptr_t lo, uintptr_t hi, Stack &out)
  {
    out.count = 0;
    uintptr_t pc = 0, lr = 0, fp = 0;
#if defined(__arm64__) || defined(__aarch64__)
    arm_thread_state64_t st{};
    mach_msg_type_number_t n = ARM_THREAD_STATE64_COUNT;

    if (thread_get_state(t, ARM_THREAD_STATE64, thread_state_t(&st), &n) != KERN_SUCCESS)
      return false;

    pc = uintptr_t(arm_thread_state64_get_pc(st));
    lr = uintptr_t(arm_thread_state64_get_lr(st));
    fp = uintptr_t(arm_thread_state64_get_fp(st));
#elif defined(__x86_64__)
    x86_thread_state64_t st{};
    mach_msg_type_number_t n = x86_THREAD_STATE64_COUNT;

    if (thread_get_state(t, x86_THREAD_STATE64, thread_state_t(&st), &n) != KERN_SUCCESS)
      return false;

    pc = uintptr_t(st.__rip);
    fp = uintptr_t(st.__rbp);
#else
    return false;
#endif
    out.pc[out.count++] = pc;

    if (lr && out.count < kMaxFrames)
      out.pc[out.count++] = lr; // Caller may appear twice if LR was not saved

    for (int i = 0; i < 64 && out.count < kMaxFrames; ++i)
    {
      if (!fp || (fp & 7) || fp < lo || fp + 16 > hi)
        break;

      const uintptr_t next = reinterpret_cast<const uintptr_t *>(fp)[0];
      uintptr_t ret = reinterpret_cast<const uintptr_t *>(fp)[1];
#if defined(__arm64__) || defined(__aarch64__)
      ret &= 0x00007FFFFFFFFFFFull; // Strip pointer authentication bits
#endif

      if (!ret)
        break;

      out.pc[out.count++] = ret;

      if (next <= fp)
        break;

      fp = next;
    }

    return true;
  }

  std::string Symbol(uintptr_t addr)
  {
    Dl_info info{};

    if (dladdr(reinterpret_cast<const void *>(addr), &info) && info.dli_sname)
    {
      std::string name = info.dli_sname;

      if (name.rfind("__imp__", 0) == 0)
        name = name.substr(7);

      return name;
    }

    if (info.dli_fbase)
    {
      const char *file = info.dli_fname ? std::strrchr(info.dli_fname, '/') : nullptr;
      char buf[96];
      std::snprintf(buf, sizeof(buf), "%s+0x%lx", file ? file + 1 : "?", static_cast<unsigned long>(addr - uintptr_t(info.dli_fbase)));
      return buf;
    }

    char buf[32];
    std::snprintf(buf, sizeof(buf), "0x%lx", static_cast<unsigned long>(addr));
    return buf;
  }
}
#endif

namespace sst::debug
{
  void SampleThreads(const char *reason, int rounds, int interval_ms)
  {
#if defined(__APPLE__)
    thread_act_array_t threads = nullptr;
    mach_msg_type_number_t count = 0;

    if (task_threads(mach_task_self(), &threads, &count) != KERN_SUCCESS)
      return;

    const thread_act_t self = mach_thread_self();

    struct Info
    {
      std::string name;
      uintptr_t lo = 0, hi = 0;
      std::vector<Stack> samples;
    };

    std::vector<Info> info(count);

    for (mach_msg_type_number_t i = 0; i < count; ++i)
    {
      if (pthread_t pt = pthread_from_mach_thread_np(threads[i]))
      {
        char name[64] = {};
        pthread_getname_np(pt, name, sizeof(name));
        info[i].name = name[0] ? name : "?";
        const uintptr_t top = uintptr_t(pthread_get_stackaddr_np(pt));
        info[i].hi = top;
        info[i].lo = top - pthread_get_stacksize_np(pt);
      }
      else
        info[i].name = "?";

      info[i].samples.reserve(size_t(std::max(rounds, 1)));
    }

    for (int r = 0; r < std::max(rounds, 1); ++r)
    {
      for (mach_msg_type_number_t i = 0; i < count; ++i)
      {
        if (threads[i] == self || !info[i].hi)
          continue;

        Stack s;

        if (thread_suspend(threads[i]) != KERN_SUCCESS)
          continue;

        const bool ok = ReadStack(threads[i], info[i].lo, info[i].hi, s);
        thread_resume(threads[i]);

        if (ok)
          info[i].samples.push_back(s);
      }

      if (r + 1 < rounds)
        std::this_thread::sleep_for(std::chrono::milliseconds(interval_ms));
    }

    const struct mach_header *exe = _dyld_get_image_header(0);
    REXLOG_INFO("[sst-threads] ==== stacks, {}: {} threads x {} samples, {} ms apart (exe at {:p}, slide {:x}) ====", reason, count, rounds, interval_ms, static_cast<const void *>(exe), static_cast<unsigned long>(_dyld_get_image_vmaddr_slide(0)));

    for (mach_msg_type_number_t i = 0; i < count; ++i)
    {
      Info &t = info[i];

      if (t.samples.empty())
        continue;

      // Group stacks by symbol and sort by frequency
      std::map<std::string, int> stacks;

      for (const Stack &s : t.samples)
      {
        std::string key;

        for (int f = 0; f < s.count; ++f)
        {
          if (f)
            key += " < ";

          key += Symbol(s.pc[f]);
        }

        ++stacks[key];
      }

      std::vector<std::pair<int, std::string>> sorted;

      for (auto &[k, n] : stacks)
        sorted.push_back({n, k});

      std::sort(sorted.begin(), sorted.end(), [](const auto &a, const auto &b)
                { return a.first > b.first; });

      for (size_t k = 0; k < sorted.size() && k < 3; ++k)
        REXLOG_INFO("[sst-threads] {:3} '{}' {}/{}: {}", i, t.name, sorted[k].first, t.samples.size(), sorted[k].second);
    }

    for (mach_msg_type_number_t i = 0; i < count; ++i)
      mach_port_deallocate(mach_task_self(), threads[i]);

    mach_port_deallocate(mach_task_self(), self);
    vm_deallocate(mach_task_self(), vm_address_t(threads), count * sizeof(thread_act_t));
    REXLOG_INFO("[sst-threads] ==== end ====");
#else
    (void)reason;
    (void)rounds;
    (void)interval_ms;
#endif
  }
}

namespace sst::debug
{
  void SampleThreadsAsync(const char *reason, int rounds, int interval_ms)
  {
#if defined(__APPLE__)
    std::thread([reason, rounds, interval_ms]
                { SampleThreads(reason, rounds, interval_ms); })
        .detach();
#else
    (void)reason;
    (void)rounds;
    (void)interval_ms;
#endif
  }
}

namespace sst::debug
{
  void StartCpuReports(int period_s)
  {
#if defined(__APPLE__)
    static std::once_flag once;
    std::call_once(once, [period_s]
                   { std::thread([period_s]
                                 {
        pthread_setname_np("sst cpu report");
        std::map<uint64_t, double> last; // Thread ID -> total CPU seconds
        auto t_last = std::chrono::steady_clock::now();

        for (int report = 1;; ++report)
        {
          std::this_thread::sleep_for(std::chrono::seconds(period_s));
          const auto t_now = std::chrono::steady_clock::now();
          const double wall = std::chrono::duration<double>(t_now - t_last).count();
          t_last = t_now;

          thread_act_array_t threads = nullptr;
          mach_msg_type_number_t count = 0;

          if (task_threads(mach_task_self(), &threads, &count) != KERN_SUCCESS)
            continue;

          struct Row
          {
            std::string name;
            double pct;
          };
          std::vector<Row> rows;
          std::map<uint64_t, double> now_map;
          double total = 0;

          for (mach_msg_type_number_t i = 0; i < count; ++i)
          {
            thread_basic_info_data_t bi{};
            mach_msg_type_number_t n = THREAD_BASIC_INFO_COUNT;
            thread_identifier_info_data_t ii{};
            mach_msg_type_number_t in = THREAD_IDENTIFIER_INFO_COUNT;

            if (thread_info(threads[i], THREAD_BASIC_INFO, thread_info_t(&bi), &n) == KERN_SUCCESS && thread_info(threads[i], THREAD_IDENTIFIER_INFO, thread_info_t(&ii), &in) == KERN_SUCCESS)
            {
              const double cpu = bi.user_time.seconds + bi.user_time.microseconds / 1e6 + bi.system_time.seconds + bi.system_time.microseconds / 1e6;
              now_map[ii.thread_id] = cpu;
              const auto it = last.find(ii.thread_id);
              const double used = it == last.end() ? 0.0 : cpu - it->second;

              if (it != last.end() && used > 0)
              {
                char name[64] = {};

                if (pthread_t pt = pthread_from_mach_thread_np(threads[i]))
                  pthread_getname_np(pt, name, sizeof(name));

#if defined(THREAD_EXTENDED_INFO)
                if (!name[0])
                {
                  thread_extended_info_data_t ei{};
                  mach_msg_type_number_t en = THREAD_EXTENDED_INFO_COUNT;

                  if (thread_info(threads[i], THREAD_EXTENDED_INFO, thread_info_t(&ei), &en) == KERN_SUCCESS)
                    std::strncpy(name, ei.pth_name, sizeof(name) - 1);
                }
#endif
                rows.push_back({name[0] ? name : "?", 100.0 * used / wall});
                total += 100.0 * used / wall;
              }
            }

            mach_port_deallocate(mach_task_self(), threads[i]);
          }

          vm_deallocate(mach_task_self(), vm_address_t(threads), count * sizeof(thread_act_t));
          const bool first = last.empty();
          last = std::move(now_map);

          if (first)
            continue;

          std::sort(rows.begin(), rows.end(), [](const Row &a, const Row &b) { return a.pct > b.pct; });
          std::string line;

          for (size_t i = 0; i < rows.size() && i < 10; ++i)
          {
            char buf[96];
            std::snprintf(buf, sizeof(buf), "%s'%s' %.0f%%", i ? ", " : "", rows[i].name.c_str(), rows[i].pct);
            line += buf;
          }

          REXLOG_INFO("[sst-cpu] last {:.0f} s: {:.0f}% of a core in all ({} threads busy): {}", wall, total, rows.size(), line);

          if (report % 4 == 0)
            SampleThreadsAsync("CPU report", 25, 40);
        } })
                         .detach(); });
#else
    (void)period_s;
#endif
  }
}
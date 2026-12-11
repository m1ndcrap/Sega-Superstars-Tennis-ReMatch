#include "perf/thread_cpu.h"

#if defined(__APPLE__)
#include <mach/mach.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <mutex>
#include <unordered_map>
#include <vector>

#include <format>
#include <rex/logging/log_category.h>
#include <thread>

#include "debug/crash_log.h"

#include <atomic>
#include <cstdint>

// WAIT_REG_MEM counters (sdk/src/gpu/xenos/command_processor.cpp)
extern std::atomic<uint64_t> sst_wait_reg_mem_stats[20];
#endif

namespace sst::perf
{
#if defined(__APPLE__)
  namespace
  {
    // Top 3 threads from the last CPU summary
    std::mutex g_top_mutex;
    std::vector<std::pair<uint64_t, std::string>> g_top;

    // Sample running threads every 2 ms for 5 s each minute; log hot functions and callers.
    void SamplerMain()
    {
      for (;;)
      {
        std::this_thread::sleep_for(std::chrono::seconds(55));
        std::vector<std::pair<uint64_t, std::string>> targets;

        {
          std::lock_guard lock(g_top_mutex);
          targets = g_top;
        }

        if (targets.empty())
          continue;

        // Thread ports by ID
        thread_act_array_t threads = nullptr;
        mach_msg_type_number_t count = 0;

        if (task_threads(mach_task_self(), &threads, &count) != KERN_SUCCESS)
          continue;

        struct Target
        {
          uint64_t id;
          std::string name;
          thread_act_t port = MACH_PORT_NULL;
          uint32_t taken = 0, running = 0;
          std::unordered_map<uintptr_t, uint32_t> pcs, callers; // Leaf PC / return address, symbolized after sampling
          std::vector<std::array<uintptr_t, 8>> stacks;         // PC, LR and up to 6 caller frames
        };

        std::vector<Target> ts;

        for (const auto &[id, name] : targets)
          ts.push_back({id, name});

        for (mach_msg_type_number_t i = 0; i < count; ++i)
        {
          thread_identifier_info_data_t ident = {};
          mach_msg_type_number_t n1 = THREAD_IDENTIFIER_INFO_COUNT;
          bool kept = false;

          if (thread_info(threads[i], THREAD_IDENTIFIER_INFO, reinterpret_cast<thread_info_t>(&ident), &n1) == KERN_SUCCESS)
          {
            for (Target &t : ts)
            {
              if (t.id == ident.thread_id && t.port == MACH_PORT_NULL)
              {
                t.port = threads[i];
                kept = true;
              }
            }
          }

          if (!kept)
            mach_port_deallocate(mach_task_self(), threads[i]);
        }

        vm_deallocate(mach_task_self(), vm_address_t(threads), vm_size_t(count) * sizeof(thread_act_t));

        const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(5);

        while (std::chrono::steady_clock::now() < end)
        {
          for (Target &t : ts)
          {
            if (t.port == MACH_PORT_NULL)
              continue;

            ++t.taken;
            thread_basic_info_data_t bi = {};
            mach_msg_type_number_t nb = THREAD_BASIC_INFO_COUNT;

            if (thread_info(t.port, THREAD_BASIC_INFO, reinterpret_cast<thread_info_t>(&bi), &nb) != KERN_SUCCESS || bi.run_state != TH_STATE_RUNNING)
              continue;

            if (thread_suspend(t.port) != KERN_SUCCESS)
              continue;

            arm_thread_state64_t st = {};
            mach_msg_type_number_t ns = ARM_THREAD_STATE64_COUNT;
            const bool ok = thread_get_state(t.port, ARM_THREAD_STATE64, reinterpret_cast<thread_state_t>(&st), &ns) == KERN_SUCCESS;
            std::array<uintptr_t, 8> stack = {};

            if (ok)
            {
              stack[0] = uintptr_t(arm_thread_state64_get_pc(st));
              stack[1] = uintptr_t(arm_thread_state64_get_lr(st));

              // Frame record: [fp] caller FP, [fp + 8] return address. Use vm_read_overwrite to avoid faults.
              uintptr_t fp = uintptr_t(arm_thread_state64_get_fp(st));

              for (int f = 2; f < 8 && fp && (fp & 15) == 0; ++f)
              {
                uintptr_t rec[2] = {};
                vm_size_t got = 0;

                if (vm_read_overwrite(mach_task_self(), vm_address_t(fp), sizeof(rec), vm_address_t(rec), &got) != KERN_SUCCESS || got != sizeof(rec))
                  break;

                stack[f] = rec[1];

                if (rec[0] <= fp)
                  break;

                fp = rec[0];
              }
            }

            thread_resume(t.port);

            if (!ok)
              continue;

            ++t.running;
            ++t.pcs[stack[0]];
            ++t.callers[stack[1]];

            if (t.stacks.size() < 4096)
              t.stacks.push_back(stack);
          }

          std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }

        for (Target &t : ts)
        {
          if (t.port != MACH_PORT_NULL)
            mach_port_deallocate(mach_task_self(), t.port);

          if (!t.running)
            continue;

          // Group samples by function and return address
          std::unordered_map<std::string, uint32_t> by_fn;

          for (const auto &[pc, n] : t.pcs)
          {
            std::string fn = sst::debug::FunctionName(pc);
            by_fn[fn.empty() ? std::format("0x{:X}", pc) : fn] += n;
          }

          std::vector<std::pair<std::string, uint32_t>> v(by_fn.begin(), by_fn.end());
          std::sort(v.begin(), v.end(), [](const auto &a, const auto &b)
                    { return a.second > b.second; });

          std::unordered_map<std::string, uint32_t> by_caller;

          for (const auto &[lr, n] : t.callers)
          {
            std::string fn = sst::debug::FunctionName(lr);
            by_caller[fn.empty() ? std::format("0x{:X}", lr) : fn] += n;
          }

          std::vector<std::pair<std::string, uint32_t>> c(by_caller.begin(), by_caller.end());
          std::sort(c.begin(), c.end(), [](const auto &a, const auto &b)
                    { return a.second > b.second; });

          // Attribute samples to the nearest sub_, sst::, rex:: or MVK function; otherwise use the system leaf.
          std::unordered_map<uintptr_t, std::string> names;
          auto name_of = [&](uintptr_t a) -> const std::string &
          {
            auto it = names.find(a);

            if (it == names.end())
              it = names.emplace(a, sst::debug::FunctionName(a)).first;

            return it->second;
          };

          std::unordered_map<std::string, uint32_t> owned;

          for (const auto &stack : t.stacks)
          {
            std::string who;

            for (uintptr_t a : stack)
            {
              if (!a)
                continue;

              const std::string &n = name_of(a);

              if (n.rfind("sub_", 0) == 0 || n.rfind("sst::", 0) == 0 || n.rfind("rex::", 0) == 0 || n.rfind("MVK", 0) == 0)
              {
                who = n;
                break;
              }
            }

            if (who.empty())
            {
              const std::string &leaf = name_of(stack[0]);
              who = "system: " + (leaf.empty() ? std::string("?") : leaf);
            }

            ++owned[who];
          }

          std::vector<std::pair<std::string, uint32_t>> o(owned.begin(), owned.end());
          std::sort(o.begin(), o.end(), [](const auto &a, const auto &b)
                    { return a.second > b.second; });

          std::string out = std::format("[sst-cpu] samples of thread {}{}: {} taken, {} while running; charged to our nearest function:", t.id, t.name.empty() ? std::string() : " (" + t.name + ")", t.taken, t.running);

          for (size_t i = 0; i < o.size() && i < 16; ++i)
            out += std::format(" {} {:.1f}%,", o[i].first, 100.0 * o[i].second / double(t.stacks.size()));

          out.back() = ';';
          out += " leaf:";

          for (size_t i = 0; i < v.size() && i < 16; ++i)
            out += std::format(" {} {:.1f}%,", v[i].first, 100.0 * v[i].second / t.running);

          out.back() = ';';
          out += " returning to:";

          for (size_t i = 0; i < c.size() && i < 10; ++i)
            out += std::format(" {} {:.1f}%,", c[i].first, 100.0 * c[i].second / t.running);

          out.pop_back();
          REXLOG_INFO("{}", out);
        }
      }
    }
  }

  std::string ThreadCpuSummary()
  {
    using clock = std::chrono::steady_clock;
    static std::mutex s_mutex;
    static std::unordered_map<uint64_t, uint64_t> s_last; // Thread ID -> previous CPU time (ns)
    static clock::time_point s_when{};
    std::lock_guard lock(s_mutex);

    thread_act_array_t threads = nullptr;
    mach_msg_type_number_t count = 0;

    if (task_threads(mach_task_self(), &threads, &count) != KERN_SUCCESS)
      return {};

    struct Row
    {
      uint64_t id, ns;
      std::string name;
    };

    std::vector<Row> rows;
    std::unordered_map<uint64_t, uint64_t> now_ns;
    uint64_t total = 0;

    for (mach_msg_type_number_t i = 0; i < count; ++i)
    {
      thread_identifier_info_data_t ident = {};
      mach_msg_type_number_t n1 = THREAD_IDENTIFIER_INFO_COUNT;
      thread_extended_info_data_t ext = {};
      mach_msg_type_number_t n2 = THREAD_EXTENDED_INFO_COUNT;

      if (thread_info(threads[i], THREAD_IDENTIFIER_INFO, reinterpret_cast<thread_info_t>(&ident), &n1) == KERN_SUCCESS && thread_info(threads[i], THREAD_EXTENDED_INFO, reinterpret_cast<thread_info_t>(&ext), &n2) == KERN_SUCCESS)
      {
        const uint64_t ns = ext.pth_user_time + ext.pth_system_time;
        now_ns[ident.thread_id] = ns;
        const auto it = s_last.find(ident.thread_id);
        const uint64_t delta = it != s_last.end() && ns >= it->second ? ns - it->second : (s_when.time_since_epoch().count() ? ns : 0);

        if (delta)
        {
          ext.pth_name[sizeof(ext.pth_name) - 1] = 0;
          rows.push_back({ident.thread_id, delta, ext.pth_name});
          total += delta;
        }
      }

      mach_port_deallocate(mach_task_self(), threads[i]);
    }

    vm_deallocate(mach_task_self(), vm_address_t(threads), vm_size_t(count) * sizeof(thread_act_t));

    const auto now = clock::now();
    const bool first = !s_when.time_since_epoch().count();
    const double elapsed_ns = double(std::chrono::duration_cast<std::chrono::nanoseconds>(now - s_when).count());
    s_last = std::move(now_ns);
    s_when = now;

    if (first || elapsed_ns <= 0)
      return {};

    std::sort(rows.begin(), rows.end(), [](const Row &a, const Row &b)
              { return a.ns > b.ns; });

    {
      std::lock_guard tl(g_top_mutex);
      g_top.clear();

      for (size_t i = 0; i < rows.size() && i < 3; ++i)
        g_top.push_back({rows[i].id, rows[i].name});

      static bool s_sampler = false;

      if (!s_sampler)
      {
        s_sampler = true;
        std::thread(SamplerMain).detach();
      }
    }

    std::string out = std::format("CPU over the last {:.0f} s: {:.0f}% of a core in all ({} threads); busiest (thread id as in the log's [t...]):", elapsed_ns / 1e9, 100.0 * double(total) / elapsed_ns, count);

    for (size_t i = 0; i < rows.size() && i < 14; ++i)
      out += std::format(" {}{} {:.1f}%,", rows[i].id, rows[i].name.empty() ? std::string() : " (" + rows[i].name + ")", 100.0 * double(rows[i].ns) / elapsed_ns);

    out.pop_back();

    // GPU Commands: WAIT_REG_MEM packet, sleep and timing statistics
    if (sst_wait_reg_mem_stats[0].load(std::memory_order_relaxed))
    {
      static uint64_t s_prev[20] = {};
      uint64_t v[20] = {};

      for (int i : {0, 1, 2, 3, 4, 10, 11, 12, 13, 14, 15, 16})
      {
        const uint64_t now = sst_wait_reg_mem_stats[i].load(std::memory_order_relaxed);
        v[i] = now - s_prev[i];
        s_prev[i] = now;
      }

      const uint64_t last = sst_wait_reg_mem_stats[5].load(std::memory_order_relaxed), refmask = sst_wait_reg_mem_stats[6].load(std::memory_order_relaxed), info = sst_wait_reg_mem_stats[7].load(std::memory_order_relaxed);
      const double secs = elapsed_ns / 1e9;
      out += std::format("; GPU command waits (WAIT_REG_MEM): {:.0f} a second, {:.0f} of them waiting ({:.1f} ms a second in all), {:.0f} sleeps + {:.0f} yields a second; last that waited: {} {:08X} (ref {:08X} mask {:08X}, function {}, wait {:#x}); most waited-on {:08X} (vote {})", v[0] / secs, v[1] / secs, v[4] / 1000.0 / secs, v[2] / secs, v[3] / secs, (last >> 32) ? "memory" : "register", uint32_t(last), uint32_t(refmask), uint32_t(refmask >> 32), uint32_t(info) & 7, uint32_t(info >> 32), uint32_t(sst_wait_reg_mem_stats[8].load(std::memory_order_relaxed)), sst_wait_reg_mem_stats[9].load(std::memory_order_relaxed));

      // Count wakes and matched waits by kick (ring write or GPU interrupt) or timeout.
      out += std::format("; sleeps ended by a kick {:.0f} ({:.0f} of them the write pointer's) / by the timeout {:.0f} a second ({:.0f} with the 16 ms backstop); waits matched after a kick {:.0f} ({:.0f} the write pointer's) / after a timeout {:.0f} a second", v[10] / secs, v[15] / secs, v[11] / secs, v[14] / secs, v[12] / secs, v[16] / secs, v[13] / secs);
    }

    return out;
  }
#else
  std::string ThreadCpuSummary()
  {
    return {};
  }
#endif
}
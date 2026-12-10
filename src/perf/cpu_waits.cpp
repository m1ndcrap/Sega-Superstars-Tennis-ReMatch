// Reduce CPU usage during busy waits.
// GPU fence wait (sub_823109E0 / sub_8230DFE8): spin briefly, then sleep until GPU progress or timeout.
// Without a GPU progress callback, use a fixed sleep interval.

#include "perf/cpu_waits.h"

#include "platform/cvars.h"
#include <rex/kernel/object/kernel_thread.h>
#include <rex/logging/log_category.h>
#include <rex/ppc/context.h>
#include <rex/ppc/recompiled_code.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <cstring>
#include <cstdint>
#include <algorithm>
#include <thread>

SST_CVAR(bool, gpu_wait_sleep, true, "CPU: when the game waits for the GPU (D3D fence), sleep briefly between checks instead of spinning a core (heat / battery)");
SST_CVAR(int32_t, gpu_wait_sleep_us, 100, "CPU: how long each sleep in a GPU wait lasts (microseconds; without the SDK's fence callback)");

// Wake on GPU progress instead of polling
SST_CVAR(int32_t, gpu_wait_timeout_us, 2000, "CPU: a GPU wait sleeps until the command processor writes a fence, or this long at most (microseconds)");

namespace
{
  // Spin for about 1 us before sleeping
  constexpr int kSpinCalls = 16;

  std::atomic<uint64_t> g_waits{0}, g_sleeps{0}, g_woken{0}, g_timeouts{0};

  // GPU progress counter and waiter state
  std::atomic<uint64_t> g_epoch{0};
  std::atomic<int> g_waiters{0};
  std::mutex g_mutex;
  std::condition_variable g_cv;
  std::atomic<bool> g_callback{false};
}

// GPU progress callback registered by native.cpp
void sst::perf::OnGpuProgress()
{
  g_epoch.fetch_add(1);

  if (g_waiters.load())
  {
    std::lock_guard lock(g_mutex);
    g_cv.notify_all();
  }
}

void sst::perf::SetGpuProgressConnected(bool connected)
{
  g_callback.store(connected);
}

extern "C" void __imp__sub_8230DFE8(PPCContext &__restrict, uint8_t *);

extern "C" REX_FUNC(sub_8230DFE8)
{
  using clock = std::chrono::steady_clock;

  // Calls within 2 ms count as one wait
  thread_local clock::time_point t_last{};
  thread_local int t_calls = 0;
  thread_local uint64_t t_epoch = 0; // Last GPU progress count

  // Allow guest thread shutdown while waiting on an unwritten GPU fence.
  rex::kernel::KernelThread::CheckStop();

  const auto now = clock::now();

  if (now - t_last > std::chrono::milliseconds(2))
  {
    t_calls = 0;
    g_waits.fetch_add(1, std::memory_order_relaxed);
  }

  if (sst::cvars::gpu_wait_sleep.Get() && ++t_calls > kSpinCalls)
  {
    if (g_callback.load(std::memory_order_relaxed))
    {
      // Wait if the GPU has not progressed
      if (g_epoch.load() == t_epoch)
      {
        g_waiters.fetch_add(1);
        bool progressed;

        {
          std::unique_lock lock(g_mutex);
          progressed = g_cv.wait_for(lock, std::chrono::microseconds(std::max(sst::cvars::gpu_wait_timeout_us.Get(), 50)), [&]
                                     { return g_epoch.load() != t_epoch; });
        }

        g_waiters.fetch_sub(1);
        (progressed ? g_woken : g_timeouts).fetch_add(1, std::memory_order_relaxed);
      }
    }
    else
    {
      std::this_thread::sleep_for(std::chrono::microseconds(sst::cvars::gpu_wait_sleep_us.Get()));
    }

    g_sleeps.fetch_add(1, std::memory_order_relaxed);
  }

  t_epoch = g_epoch.load();
  __imp__sub_8230DFE8(ctx, base);
  t_last = clock::now();

  static std::atomic<int64_t> s_report{0};
  const int64_t sec = std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch()).count();

  if (int64_t r = s_report.load(std::memory_order_relaxed); sec - r >= 60 && s_report.compare_exchange_strong(r, sec))
  {
    if (r)
    {
      if (g_callback.load(std::memory_order_relaxed))
        REXLOG_INFO("[sst-cpu] GPU waits in the last minute: {}, {} sleeps until the GPU wrote a fence ({} woken by it, {} after {} us)", g_waits.exchange(0), g_sleeps.exchange(0), g_woken.exchange(0), g_timeouts.exchange(0), sst::cvars::gpu_wait_timeout_us.Get());
      else
        REXLOG_INFO("[sst-cpu] GPU waits in the last minute: {}, {} sleeps of {} us instead of spinning", g_waits.exchange(0), g_sleeps.exchange(0), sst::cvars::gpu_wait_sleep_us.Get());
    }
  }
}

// XAudio2 pass barrier fix (sub_82518018): count arrivals using free bytes instead of relying on hardware thread IDs.
SST_CVAR(bool, xaudio_barrier_fix, true, "Audio: XAudio2's per-pass barrier counts arrivals instead of trusting each thread's hardware-thread number, yields while waiting and is released after 200 ms without progress (run 141: the sound stopped and two threads spun for good)");

extern "C" void __imp__sub_82518018(PPCContext &__restrict, uint8_t *);

extern "C" REX_FUNC(sub_82518018)
{
  if (!sst::cvars::xaudio_barrier_fix.Get())
  {
    __imp__sub_82518018(ctx, base);
    return;
  }

  const auto load32 = [&](uint32_t a)
  {
    uint32_t v;
    std::memcpy(&v, base + a, 4);
    return __builtin_bswap32(v);
  };

  const uint32_t self = ctx.r3.u32, slot = ctx.r4.u32;

  if (!load32(self + 304))
    return;

  // Build the big-endian participant mask from flags at +328 through +308
  const auto top = [&](uint32_t off)
  { return load32(self + off) ? int64_t(uint64_t(0xFF00000000000000ull) & (uint64_t(1) << 56)) : int64_t(0); };
  int64_t acc = top(328);

  for (const uint32_t off : {324u, 320u, 316u, 312u, 308u})
    acc = top(off) | (acc >> 8);

  const int64_t expected = acc;

  const uint8_t cpu = *(base + ctx.r13.u32 + 268);
  uint8_t *raw = base + slot;

  if ((slot & 7) != 0 || cpu > 7)
  {
    __imp__sub_82518018(ctx, base);
    return;
  }

  std::atomic_ref<uint64_t> word(*reinterpret_cast<uint64_t *>(raw)); // Big-endian guest memory
  const uint64_t want = uint64_t(expected);

  // Claim own byte if available, otherwise the first expected free byte
  uint64_t cur = __builtin_bswap64(word.load(std::memory_order_acquire));
  static std::atomic<int> s_odd{0};

  uint64_t mine = 0; // Claimed byte; clearing it ends the pass

  for (;;)
  {
    const uint64_t own = uint64_t(1) << (56 - 8 * cpu);
    mine = 0;

    if ((want & own) && !(cur & own))
    {
      mine = own;
    }
    else
    {
      const uint64_t free = want & ~cur;

      if (!free)
        break; // All participants arrived

      for (int b = 0; b < 8; ++b)
      {
        const uint64_t bit = uint64_t(1) << (56 - 8 * b);

        if (free & bit)
        {
          mine = bit;
          break;
        }
      }

      if (s_odd.fetch_add(1, std::memory_order_relaxed) < 8)
        REXLOG_WARN("[sst-audio] XAudio2 pass barrier: a thread on hardware thread {} found its byte {} (barrier {:016X}, expected {:016X}); counted in a free one", cpu, (want & own) ? "already taken" : "not expected", cur, want);
    }

    uint64_t expected_raw = __builtin_bswap64(cur);

    if (word.compare_exchange_weak(expected_raw, __builtin_bswap64(cur | mine), std::memory_order_acq_rel))
    {
      cur |= mine;
      break;
    }

    cur = __builtin_bswap64(expected_raw);
  }

  if (cur == 0)
    return;

  if (cur == want)
  {
    word.store(0, std::memory_order_release);
    return;
  }

  // Spin, then yield until our byte clears or the barrier stalls for 200 ms
  using clock = std::chrono::steady_clock;
  constexpr auto kBarrierTimeout = std::chrono::milliseconds(200);
  auto last_change = clock::now();
  uint64_t seen = cur;

  for (uint32_t n = 0;; ++n)
  {
    const uint64_t v = __builtin_bswap64(word.load(std::memory_order_acquire));

    if (v == 0 || (mine && !(v & mine)))
      return;

    if (v == want)
    {
      word.store(0, std::memory_order_release);
      return;
    }

    if (v != seen)
    {
      seen = v;
      last_change = clock::now();
    }

    if (n > 256)
    {
      std::this_thread::yield();

      if ((n & 63) == 0 && clock::now() - last_change > kBarrierTimeout)
      {
        static std::atomic<int> s_timeouts{0};

        if (s_timeouts.fetch_add(1, std::memory_order_relaxed) < 8)
          REXLOG_WARN("[sst-audio] XAudio2 pass barrier stuck 200 ms (barrier {:016X}, expected {:016X}, this thread on hardware thread {}): released", v, want, cpu);

        word.store(0, std::memory_order_release);
        return;
      }
    }
  }
}
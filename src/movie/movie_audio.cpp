// CRI movie audio uses a fixed 48 kHz voice (sub_822E6FE8) without resampling; the rate setter is a stub (vtable 0x8201238C slot 5).
// Set the frequency ratio to rate / 48000 (sub_82517A30) to fix playback speed.

#include "debug/thread_dump.h"

#include "platform/cvars.h"
#include <rex/logging/log_category.h>
#include <rex/ppc/context.h>
#include <rex/ppc/recompiled_code.h>
#include "platform/guest_space.h"

#include <bit>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <atomic>
#include <algorithm>
#include <mutex>
#include <thread>
#include <unordered_map>

#if defined(__APPLE__)
#include <pthread.h>
#include <pthread/qos.h>
#endif

SST_CVAR_DECLARE(bool, movie_log);
SST_CVAR(bool, movie_audio_rate, true, "Play movie sound at the movie's own sampling rate (the boot SEGA movie is 44.1 kHz; the game played it at 48 kHz, too high)");
SST_CVAR(int32_t, movie_voice_settle_ms, 200, "Movie sound: wait this long after a movie's sound engine is destroyed (a skipped movie), before the game goes on (0 = don't)");
SST_CVAR(bool, movie_audio_restart, true, "Movie sound: restart the voice if it stops playing mid-movie (iOS: the intro froze when it did)");
SST_CVAR(bool, movie_audio_keep_playing, true, "Movie sound: when the movie voice runs short of data for an audio frame, keep it playing (XAudio2 stops such a voice: the intro's sound stalled, the cause of the stutter / restarts)");
#if defined(__APPLE__)
SST_CVAR(bool, audio_render_pacing, true, "Audio: space the game's audio frames (256 samples, 5.3 ms) out in time instead of rendering several back to back when the audio device asks for a large chunk (iOS: movie sound underruns)");
#else
SST_CVAR(bool, audio_render_pacing, false, "Audio: space the game's audio frames (256 samples, 5.3 ms) out in time instead of rendering several back to back when the audio device asks for a large chunk (iOS: movie sound underruns)");
#endif
SST_CVAR(bool, movie_xaudio_trace, false, "Movie sound diagnostics: log which XAudio2 call changes the movie voice's state (the intro stall's cause)");
SST_CVAR(int32_t, movie_audio_watchdog_ms, 50, "Movie sound: if the voice's buffer-done event hasn't come for this long, feed the voice anyway (a missed wake-up stops the movie's sound and, with it, the picture). 0 = wait forever like the game");

namespace
{
  constexpr uint32_t kVoiceRate = 48000; // Fixed movie voice rate (sub_822E6FE8)

  inline uint8_t *GuestPtr(uint8_t *base, uint32_t addr)
  {
    return base + addr + rex::memory::detail::PhysicalHostOffset(addr);
  }

  inline uint32_t Load32(uint8_t *base, uint32_t addr)
  {
    uint32_t v;
    std::memcpy(&v, GuestPtr(base, addr), 4);
    return std::byteswap(v);
  }

  bool Plausible(uint32_t addr)
  {
    return addr >= 0x10000000u && addr <= 0xFFFFF000u; // Physical allocations: 0xE0000000-0xFFFFFFFF
  }

  std::mutex g_mutex;
  std::unordered_map<uint32_t, double> g_ratio; // Sound engine -> frequency ratio

  // Track movie voice calls for iOS stall diagnostics
  std::atomic<uint32_t> g_movie_voice{0};
  std::atomic<int> g_voice_logs{0};

  // Trace XAudio2 state changes (game voice +76, state +0xAC: 0x01 playing, 0x02-0x20 wants data) in xaudio_trace.inc, innermost first.
  std::atomic<uint32_t> g_trace_voice{0};
  std::atomic<uint32_t> g_movie_inner{0}; // Inner XAudio2 voice for underrun handling
  std::atomic<int> g_underruns{0};
  std::atomic<int> g_trace_logs{0};
  std::atomic<int> g_trace_dumps{0};
  std::chrono::steady_clock::time_point g_trace_started;
}

extern "C" void __imp__sub_822E6410(PPCContext &__restrict, uint8_t *);
extern "C" void __imp__sub_822E6C68(PPCContext &__restrict, uint8_t *);
extern "C" void __imp__sub_822E6BA0(PPCContext &__restrict, uint8_t *);
extern "C" void sub_82517A30(PPCContext &__restrict, uint8_t *); // Set frequency ratio (r3 voice, f1 ratio)
extern "C" void sub_82517EA0(PPCContext &__restrict, uint8_t *); // WaitForMultipleObjectsEx (r3 count, r4 handles, r5 wait all, r6 timeout ms/-1, r7 alertable)
extern "C" void sub_82517690(PPCContext &__restrict, uint8_t *); // Get voice state (r3 voice, r4 state; byte 0 bit 0x20 wants data)
extern "C" void sub_82517800(PPCContext &__restrict, uint8_t *); // Start voice (r3 voice, r4 flags)
extern "C" void sub_82517848(PPCContext &__restrict, uint8_t *); // Stop voice (r3 voice, r4 flags)
extern "C" void sub_822E6D08(PPCContext &__restrict, uint8_t *); // Feed 128 samples if started and requesting data

namespace
{
  // XAudio source voice at engine +28
  void ApplyRatio(PPCContext &ctx, uint8_t *base, uint32_t engine, double ratio)
  {
    const uint32_t voice = Load32(base, engine + 28);

    if (!Plausible(voice))
      return;

    PPCContext c = ctx;
    c.r3.u64 = voice;
    c.f1.f64 = ratio;
    sub_82517A30(c, base);

    if (int32_t(c.r3.u32) < 0)
      REXLOG_WARN("[sst-movie] audio: setting frequency ratio {:.5f} failed ({:08X})", ratio, c.r3.u32);
  }
}

// CriSmpMvSoundLoc::Create (r3 this, r5 channels, r6 rate); engine at this +8.
extern "C" REX_FUNC(sub_822E6410)
{
  const uint32_t self = ctx.r3.u32, channels = ctx.r5.u32, rate = ctx.r6.u32;
  __imp__sub_822E6410(ctx, base);

  const uint32_t engine = Plausible(self) ? Load32(base, self + 8) : 0;

  if (!Plausible(engine))
    return;

  g_movie_voice.store(Load32(base, engine + 28), std::memory_order_relaxed);
  g_voice_logs.store(0, std::memory_order_relaxed);

  if (const uint32_t game_voice = Load32(base, engine + 28); Plausible(game_voice))
  {
    g_movie_inner.store(Plausible(Load32(base, game_voice + 76)) ? Load32(base, game_voice + 76) : 0, std::memory_order_release);
    g_underruns.store(0, std::memory_order_relaxed);
  }

  if (const uint32_t game_voice = Load32(base, engine + 28); Plausible(game_voice) && sst::cvars::movie_xaudio_trace.Get())
  {
    const uint32_t inner = Load32(base, game_voice + 76);

    if (Plausible(inner))
    {
      g_trace_logs.store(0, std::memory_order_relaxed);
      g_trace_dumps.store(0, std::memory_order_relaxed);
      g_trace_started = std::chrono::steady_clock::now();
      g_trace_voice.store(inner, std::memory_order_release);
      REXLOG_INFO("[sst-movie] xaudio trace: watching XAudio2 voice {:08X} (state {:02X})", inner, *GuestPtr(base, inner + 0xAC));
    }
  }

  REXLOG_INFO("[sst-movie] audio: engine {:08X}, voice {:08X}", engine, Load32(base, engine + 28));

  // Reset the pooled voice ratio to 1 for 48 kHz or invalid rates, or when rate correction is disabled.
  if (!sst::cvars::movie_audio_rate.Get() || rate < 8000 || rate > 96000 || rate == kVoiceRate)
  {
    if (sst::cvars::movie_log.Get())
      REXLOG_INFO("[sst-movie] audio: {} ch, {} Hz", channels, rate);

    if (sst::cvars::movie_audio_rate.Get())
    {
      std::lock_guard<std::mutex> lock(g_mutex);
      g_ratio[engine] = 1.0;
    }

    PPCContext c = ctx;
    ApplyRatio(c, base, engine, 1.0);
    return;
  }

  const double ratio = double(rate) / kVoiceRate;

  {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_ratio[engine] = ratio;
  }

  REXLOG_INFO("[sst-movie] audio: {} ch, {} Hz -> frequency ratio {:.5f} on the 48000 Hz voice", channels, rate, ratio);
  PPCContext c = ctx;
  ApplyRatio(c, base, engine, ratio);
}

// Start sound engine (r3 engine), setting voice volume
extern "C" REX_FUNC(sub_822E6C68)
{
  const uint32_t engine = ctx.r3.u32;

  double ratio = 0;

  {
    std::lock_guard<std::mutex> lock(g_mutex);
    auto it = g_ratio.find(engine);

    if (it != g_ratio.end())
      ratio = it->second;
  }

  // Set ratio before playback
  if (ratio > 0)
  {
    PPCContext c = ctx;
    ApplyRatio(c, base, engine, ratio);
  }

  __imp__sub_822E6C68(ctx, base);

  // Reapply ratio in case start resets it
  if (ratio > 0)
  {
    PPCContext c = ctx;
    ApplyRatio(c, base, engine, ratio);
  }
}

// Destroy sound engine (r3 engine); reset the pooled voice ratio to 1.
extern "C" REX_FUNC(sub_822E6BA0)
{
  bool had = false;

  {
    std::lock_guard<std::mutex> lock(g_mutex);
    had = g_ratio.erase(ctx.r3.u32) != 0;
  }

  if (had && Plausible(ctx.r3.u32))
  {
    PPCContext c = ctx;
    ApplyRatio(c, base, ctx.r3.u32, 1.0);
  }

  g_trace_voice.store(0, std::memory_order_release); // Voice returns to pool
  g_movie_inner.store(0, std::memory_order_release);
  __imp__sub_822E6BA0(ctx, base);

  // Let the destroyed voice settle before reuse to prevent stalls after skipping.
  if (const int ms = sst::cvars::movie_voice_settle_ms.Get(); ms > 0)
    std::this_thread::sleep_for(std::chrono::milliseconds(std::min(ms, 1000)));
}

// Feeding thread (r3 engine): wait on quit (+0x180044) or buffer done (+0x180048), then feed twice; retry on timeout.
namespace
{
  // Dump game voice, inner XAudio2 voice (+76), and vtables for stall diagnostics.
  void DumpWords(uint8_t *base, const char *what, uint32_t addr, uint32_t bytes)
  {
    if (!Plausible(addr))
      return;

    for (uint32_t off = 0; off < bytes; off += 32)
    {
      uint32_t w[8];

      for (int i = 0; i < 8; ++i)
        w[i] = Load32(base, addr + off + 4 * i);

      REXLOG_INFO("[sst-movie]   {} {:08X}+{:03X}: {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X} {:08X}", what, addr, off, w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
    }
  }

  void DumpVoice(uint8_t *base, uint32_t engine, const char *when)
  {
    const uint32_t voice = Plausible(engine) ? Load32(base, engine + 28) : 0;

    if (!Plausible(voice))
      return;

    const uint32_t inner = Load32(base, voice + 76);
    REXLOG_INFO("[sst-movie] voice dump ({}): engine {:08X}, voice {:08X} (vtable {:08X}), XAudio2 voice {:08X} (vtable {:08X})", when, engine, voice, Load32(base, voice), inner, Plausible(inner) ? Load32(base, inner) : 0);
    DumpWords(base, "voice", voice, 0x100);
    DumpWords(base, "voice vtable", Load32(base, voice), 0x80);
    DumpWords(base, "xa2 voice", inner, 0x300);

    if (Plausible(inner))
      DumpWords(base, "xa2 vtable", Load32(base, inner), 0xA0);
  }
}

extern "C" REX_FUNC(sub_822E6F68)
{
  const uint32_t engine = ctx.r3.u32;
  const uint32_t handles = engine + 0x180044;
  const int32_t timeout = sst::cvars::movie_audio_watchdog_ms.Get();
  uint32_t recoveries = 0;

#if defined(__APPLE__)
  // Raise feeder priority to prevent late buffer refills on iOS.
  pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#endif

  auto wait = [&]() -> uint32_t
  {
    PPCContext c = ctx;
    c.r3.u64 = 2;
    c.r4.u64 = handles;
    c.r5.u64 = 0;
    c.r6.s64 = timeout > 0 ? timeout : -1;
    c.r7.u64 = 0;
    sub_82517EA0(c, base);
    return c.r3.u32;
  };

  // Feed two 128-sample buffers per wake-up; extra feeds add stale audio.
  auto feed = [&]()
  {
    for (int i = 0; i < 2; ++i)
    {
      PPCContext c = ctx;
      c.r3.u64 = engine;
      sub_822E6D08(c, base);
    }
  };

  uint32_t events = 0, last_events = 0, last_ring = 0, last_flags = 0xFFFFFFFF;
  constexpr int kMaxRestarts = 30;
  int quiet = 0, restarts = 0;
  int voice_dumps = 0;
  auto last_status = std::chrono::steady_clock::now();
  const auto started = last_status;

  for (;;)
  {
    const uint32_t r = wait();

    if (r == 0)
      break;

    if (r == 1)
      ++events;

    // Log events, ring index (+0x180040), and voice state every second for the first 20 s.
    if (const auto now = std::chrono::steady_clock::now(); now - last_status >= std::chrono::seconds(1) && now - started < std::chrono::seconds(20) && Plausible(engine))
    {
      last_status = now;
      uint32_t st0 = 0;
      const uint32_t voice = Load32(base, engine + 28);

      if (Plausible(voice) && ctx.r1.u32 > 0x1000)
      {
        PPCContext c = ctx;
        const uint32_t buf = ctx.r1.u32 - 0x200;
        std::memset(GuestPtr(base, buf), 0, 16);
        c.r1.u64 = ctx.r1.u32 - 0x400;
        c.r3.u64 = voice;
        c.r4.u64 = buf;
        sub_82517690(c, base);
        st0 = Load32(base, buf);
      }

      const uint32_t ring = Load32(base, engine + 0x180040);
      REXLOG_INFO("[sst-movie] audio: {:.0f} s: {} buffer-done events in the last second, ring {} -> {}, started {}, voice state {:08X}{}", std::chrono::duration<double>(now - started).count(), events - last_events, last_ring, ring, Load32(base, engine + 8), st0, st0 != last_flags ? " (changed)" : "");
      const double secs = std::chrono::duration<double>(now - started).count();

      if (secs > 1.5 && secs < 2.5)
        DumpVoice(base, engine, "playing, 2 s");

      if (st0 != last_flags && secs > 2.5 && voice_dumps < 3)
      {
        ++voice_dumps;
        DumpVoice(base, engine, "state changed");
      }

      last_events = events;
      last_ring = ring;
      last_flags = st0;
    }

    // Handle timeouts only while the engine is started (+8).
    if (r != 1)
    {
      if (!Plausible(engine) || Load32(base, engine + 8) == 0)
        continue;

      if (++recoveries <= 20 || recoveries % 100 == 0)
      {
        // Read voice state into the guest stack below this frame.
        uint32_t st[4] = {};
        const uint32_t voice = Load32(base, engine + 28);

        if (Plausible(voice) && ctx.r1.u32 > 0x1000)
        {
          PPCContext c = ctx;
          const uint32_t buf = ctx.r1.u32 - 0x200;
          std::memset(GuestPtr(base, buf), 0, 16);
          c.r1.u64 = ctx.r1.u32 - 0x400;
          c.r3.u64 = voice;
          c.r4.u64 = buf;
          sub_82517690(c, base);

          for (int i = 0; i < 4; ++i)
            st[i] = Load32(base, buf + 4 * i);
        }

        REXLOG_INFO("[sst-movie] audio: no buffer-done event for {} ms (wait result {:08X}): feeding the voice again (x{}); voice state {:08X} {:08X} {:08X} {:08X}", timeout, r, recoveries, st[0], st[1], st[2], st[3]);
      }

      // Recover stalled voices after three missed wakes (150 ms by default). Stall: +0xA8 freezes, +0xC0 becomes 0x80, +0xD4 clears from 0x100.
      if (++quiet >= 3 && restarts < kMaxRestarts && sst::cvars::movie_audio_restart.Get())
      {
        const uint32_t voice = Load32(base, engine + 28);
        const uint32_t inner = Plausible(voice) ? Load32(base, voice + 76) : 0;

        // Restart only if the playing bit (0x01) is clear.
        const bool stopped = Plausible(inner) && !(*GuestPtr(base, inner + 0xAC) & 0x01);

        if (!stopped)
          quiet = 0;
        else if (Plausible(voice))
        {
          ++restarts;
          quiet = 0;
          PPCContext c = ctx;
          c.r3.u64 = voice;
          c.r4.u64 = 0;
          sub_82517848(c, base);
          c = ctx;
          c.r3.u64 = voice;
          c.r4.u64 = 0;
          sub_82517800(c, base);
          REXLOG_INFO("[sst-movie] audio: the voice stopped playing: restarted it (x{}, stop -> {:08X})", restarts, c.r3.u32);
        }
      }
    }
    else
      quiet = 0;

    feed();
  }

  REXLOG_INFO("[sst-movie] audio: feeding thread done ({} watchdog feeds, {} frames the voice ran short)", recoveries, g_underruns.load(std::memory_order_relaxed));

  ctx.r3.u64 = 0;
}

// Log movie voice start, stop, volume, frequency and callers.
extern "C" void __imp__sub_82517800(PPCContext &__restrict, uint8_t *);
extern "C" void __imp__sub_82517848(PPCContext &__restrict, uint8_t *);
extern "C" void __imp__sub_825179B8(PPCContext &__restrict, uint8_t *);
extern "C" void __imp__sub_82517A30(PPCContext &__restrict, uint8_t *);

namespace
{
  void LogVoiceCall(PPCContext &ctx, const char *what, const std::string &arg)
  {
    const uint32_t voice = g_movie_voice.load(std::memory_order_relaxed);

    if (!voice || ctx.r3.u32 != voice || g_voice_logs.fetch_add(1, std::memory_order_relaxed) >= 60)
      return;

    REXLOG_INFO("[sst-movie] voice {:08X}: {}({}) from {:08X}", voice, what, arg, uint32_t(ctx.lr));
  }
}

extern "C" REX_FUNC(sub_82517800)
{
  LogVoiceCall(ctx, "start", std::format("{:08X}", ctx.r4.u32));
  __imp__sub_82517800(ctx, base);
}

extern "C" REX_FUNC(sub_82517848)
{
  LogVoiceCall(ctx, "stop", std::format("{:08X}", ctx.r4.u32));
  __imp__sub_82517848(ctx, base);
}

extern "C" REX_FUNC(sub_825179B8)
{
  LogVoiceCall(ctx, "volume", std::format("{:.3f}", ctx.f1.f64));
  __imp__sub_825179B8(ctx, base);
}

extern "C" REX_FUNC(sub_82517A30)
{
  LogVoiceCall(ctx, "frequency ratio", std::format("{:.5f}", ctx.f1.f64));
  __imp__sub_82517A30(ctx, base);
}

// Shared XAudio2 trace wrapper (g_trace_voice)
namespace
{
  void XaTraceChange(uint32_t fn, uint32_t r3, uint32_t r4, uint32_t r5, uint32_t lr, uint8_t before, uint8_t after, uint8_t *base, uint32_t voice)
  {
    const double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - g_trace_started).count();

    if (t > 120.0)
    {
      g_trace_voice.store(0, std::memory_order_relaxed);
      return;
    }

    const int n = g_trace_logs.fetch_add(1, std::memory_order_relaxed);

    // Log first 300 changes, then stall transitions (set 0x04 or clear 0x01).
    const bool key = ((after & 0x04) && !(before & 0x04)) || (!(after & 0x01) && (before & 0x01));

    if (n >= 300 && !(key && n < 2000))
      return;

    REXLOG_INFO("[sst-movie] xaudio trace {:.3f} s: sub_{:08X}(r3 {:08X}, r4 {:08X}, r5 {:08X}) from {:08X}: state {:02X} -> {:02X}; +A8 {:08X} +AE {:04X} +B0 {:08X}", t, fn, r3, r4, r5, lr, before, after, Load32(base, voice + 0xA8), uint32_t(Load32(base, voice + 0xAC) & 0xFFFF), Load32(base, voice + 0xB0));

    if (key && g_trace_dumps.fetch_add(1, std::memory_order_relaxed) < 4)
      DumpWords(base, "xa2 voice at the change", voice, 0x300);
  }

  template <uint32_t Fn>
  inline void XaTrace(PPCContext &ctx, uint8_t *base, void (*original)(PPCContext &__restrict, uint8_t *))
  {
    const uint32_t voice = g_trace_voice.load(std::memory_order_relaxed);

    if (!voice)
    {
      original(ctx, base);
      return;
    }

    const uint8_t *state = GuestPtr(base, voice + 0xAC);
    const uint8_t before = *state;
    const uint32_t r3 = ctx.r3.u32, r4 = ctx.r4.u32, r5 = ctx.r5.u32, lr = uint32_t(ctx.lr);
    original(ctx, base);
    const uint8_t after = *state;

    if (after != before)
      XaTraceChange(Fn, r3, r4, r5, lr, before, after, base, voice);
  }
}

// Skip movie voice underrun Stop(play tails) calls from sub_8252AB10 (LR 0x8252B190, vtable +52, state 0x08). At voice +184, +24 is wanted and +28 written; continue with silence.
extern "C" void __imp__sub_8252A7B0(PPCContext &__restrict, uint8_t *);

extern "C" REX_FUNC(sub_8252A7B0)
{
  const uint32_t movie = g_movie_inner.load(std::memory_order_acquire);

  if (movie && ctx.r3.u32 == movie && uint32_t(ctx.lr) == 0x8252B190u && sst::cvars::movie_audio_keep_playing.Get())
  {
    const int n = g_underruns.fetch_add(1, std::memory_order_relaxed) + 1;

    if (n <= 20 || n % 50 == 0)
      REXLOG_INFO("[sst-movie] audio: the movie voice ran short ({} of {} frames written): kept it playing (x{})", Load32(base, movie + 184 + 28), Load32(base, movie + 184 + 24), n);

    ctx.r3.u64 = 0;
    return;
  }

  // Log underrun stops for other voices without suppressing them.
  if (uint32_t(ctx.lr) == 0x8252B190u)
  {
    static std::atomic<int> s_other{0};
    const uint32_t v = ctx.r3.u32;
    const int n = s_other.fetch_add(1, std::memory_order_relaxed) + 1;

    if (n <= 40 || n % 100 == 0)
      REXLOG_INFO("[sst-audio] voice {:08X} ran short ({} of {} frames written) and stopped itself (x{}), state {:02X}", v, Load32(base, v + 184 + 28), Load32(base, v + 184 + 24), n, *GuestPtr(base, v + 0xAC));
  }

  XaTrace<0x8252A7B0u>(ctx, base, __imp__sub_8252A7B0);
}

namespace
{
  // Audio watchdog: 5.33 ms callbacks; log stalls over 1 s, recoveries, and 10 s windows below 90% speed.
  std::atomic<int64_t> g_render_last_ms{0};
  std::atomic<uint32_t> g_render_count{0};

  int64_t NowMs()
  {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
  }

  void StartAudioWatcher()
  {
    static std::once_flag once;
    std::call_once(once, []
                   {
      sst::debug::StartCpuReports(30); // Per-thread CPU reports every 30 s
      std::thread([]
      {
        bool silent = false;
        int64_t window_start = NowMs();
        uint32_t window_count = g_render_count.load();

        for (;;)
        {
          std::this_thread::sleep_for(std::chrono::milliseconds(250));
          const int64_t now = NowMs(), last = g_render_last_ms.load(std::memory_order_relaxed);

          if (!silent && now - last > 1000)
          {
            silent = true;
            REXLOG_WARN("[sst-audio] the game's audio rendering has not run for {} ms", now - last);

            // Dump and sample stalled audio threads, at most twice per run.
            static int s_samples = 0;

            if (s_samples++ < 2)
            {
              sst::debug::DumpThreads("the game's audio stopped");
              sst::debug::SampleThreadsAsync("the game's audio stopped", 25, 40);
            }
          }
          else if (silent && now - last < 100)
          {
            silent = false;
            REXLOG_INFO("[sst-audio] the game's audio rendering is running again");
          }

          if (now - window_start >= 10000)
          {
            const uint32_t c = g_render_count.load();
            const double expected = double(now - window_start) * 48.0 / 256.0;

            if (double(c - window_count) < expected * 0.9)
              REXLOG_INFO("[sst-audio] {} audio frames rendered in the last {:.1f} s ({:.0f}% of real time)", c - window_count, double(now - window_start) / 1000.0, 100.0 * double(c - window_count) / expected);

            window_start = now;
            window_count = c;
          }
        }
      }).detach(); });
  }
}

// Pace 256-sample audio callbacks to avoid starving the movie feeder during burst rendering on iOS (90% of 5.33 ms).
extern "C" void __imp__sub_825221F0(PPCContext &__restrict, uint8_t *);

extern "C" REX_FUNC(sub_825221F0)
{
  g_render_last_ms.store(NowMs(), std::memory_order_relaxed);
  g_render_count.fetch_add(1, std::memory_order_relaxed);
  StartAudioWatcher();

  if (sst::cvars::audio_render_pacing.Get())
  {
    using clock = std::chrono::steady_clock;
    constexpr auto kMinGap = std::chrono::microseconds(4800); // 90% of 256 samples at 48 kHz

    // Use scheduled deadlines to catch up after late wakes; reset after gaps over two frames.
    static clock::time_point s_next{};
    static bool s_priority = false;

#if defined(__APPLE__)
    if (!s_priority)
    {
      s_priority = true;
      pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0); // Raise audio worker priority
    }
#endif

    const auto now = clock::now();

    if (s_next.time_since_epoch().count() == 0 || s_next < now - 2 * kMinGap)
      s_next = now;
    else if (now < s_next)
      std::this_thread::sleep_until(s_next);

    s_next += kMinGap;
  }

  XaTrace<0x825221F0u>(ctx, base, __imp__sub_825221F0);
}

#include "movie/xaudio_trace.inc"
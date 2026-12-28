// The render thread: runs the game thread's captured commands on the Renderer, at most a frame behind, and returns each frame's arena once they've run.

#include <typeinfo>
#include "gpu/native/capture_state.h"
#include "menu/video_settings.h"
#include "platform/late_frames.h"

#include "platform/cvars.h"
#include <rex/logging/log_category.h>

#include <algorithm>
#include <bit>
#include <chrono>
#include <exception>
#if defined(__ANDROID__)
#include "platform/android_app.h"
#endif
#if defined(__APPLE__)
#include <pthread.h>
#include <pthread/qos.h>
#endif

SST_CVAR_DECLARE(int32_t, native_log_every);

// default 0: on the efficiency cores a match frame took ~6 ms instead of ~1.7 and kept switching; 1 / 2 stay for testing
SST_CVAR(int32_t, render_qos, 0, "Render thread QoS (Apple): 0 user-interactive (performance cores), 1 on phones utility (efficiency cores, back to 0 if a frame needs more), 2 always utility");

namespace sst::native::capture
{
  uint8_t *Arena::Alloc(size_t size)
  {
    size = (size + 63) & ~size_t(63);

    while (current_ < chunks_.size())
    {
      Chunk &c = chunks_[current_];

      if (used_ + size <= c.size)
      {
        uint8_t *p = c.data.get() + used_;
        used_ += size;
        bytes_ += size;
        return p;
      }

      ++current_;
      used_ = 0;
    }

    const size_t chunk = std::max(size, size_t(8) << 20);
    chunks_.push_back({std::make_unique<uint8_t[]>(chunk + 64), chunk});
    current_ = chunks_.size() - 1;
    used_ = size;
    bytes_ += size;
    return chunks_.back().data.get();
  }

  namespace
  {
    // Brings the render thread's copy of the device block up to this command (every command, run or not, to stay in step with the game thread)
    void ApplyDevice(State &s, const Command &c)
    {
      if (!c.dev_addr)
        return;

      s.rt_dev_addr = c.dev_addr;
      const uint8_t *src = c.dev_delta;

      for (uint64_t m = c.dev_mask; m; m &= m - 1)
      {
        const uint32_t i = uint32_t(std::countr_zero(m));
        std::memcpy(s.rt_dev.get() + i * kDevChunk, src, ChunkSize(i));
        src += ChunkSize(i);
      }
    }

    void Run(State &s, const Command &c)
    {
      // The guest memory this command reads as it was when the game issued it
      GuestOverlay overlays[9];
      uint32_t count = 0;

      for (uint32_t i = 0; i < c.overlay_count; ++i)
        overlays[count++] = c.overlays[i];

      if (c.dev_addr && c.dev_addr == s.rt_dev_addr)
        overlays[count++] = {c.dev_addr + kDevSnapBegin, c.dev_addr + kDevSnapEnd, s.rt_dev.get()};

      SetGuestOverlays(overlays, count);
      const uint8_t *base = s.base;

      switch (c.kind)
      {
      case Command::kDraw:
        for (uint32_t i = 0; i < c.tex_count; ++i)
        {
          if (c.tex[i].data)
            s.renderer.AddTextureSnapshot(c.tex[i].begin, c.tex[i].end, c.tex[i].data);
          else
            s.renderer.AddTextureUnchanged(c.tex[i].begin >> 12, c.tex[i].hash);
        }

        s.renderer.SetDrawVertexCopies(c.verts, c.vert_count);
        s.renderer.Draw(base, c.draw);
        s.renderer.SetDrawVertexCopies(nullptr, 0);
        break;

      case Command::kClear:
        if (!s.renderer.SkippingFrame())
          s.renderer.Clear(base, c.device, c.flags, c.color, c.z, c.stencil);

        break;

      case Command::kResolve:
        if (!s.renderer.SkippingFrame())
          s.renderer.Resolve(base, c.resolve);

        break;

      case Command::kEvent:
        s.renderer.TraceEvent(base, c.device, std::string(reinterpret_cast<const char *>(c.data), c.size));
        break;

      case Command::kShader:
        // Object 0: a shader the game doesn't get, only saved for the next build: KeepGenericShader
        if (ShaderEntry *entry = s.shaders.Register(c.data, c.size); c.object)
        {
          s.shaders.BindObject(c.object, entry);
          s.renderer.PrepareShader(entry);
        }

        break;

      case Command::kSwap:
      {
        SetGuestOverlays(nullptr, 0);
        s.renderer.EndFrame();
        const uint64_t frame = s.renderer.frames();
        const int every = sst::cvars::native_log_every.Get();

        if (frame == 1 || (every > 0 && frame % uint64_t(every) == 0))
        {
          s.renderer.LogStats(frame);
          s.shaders.LogStats("so far");
        }

        break;
      }
      }

      SetGuestOverlays(nullptr, 0);
    }

    void RenderThreadMain(State *s)
    {
#if defined(__APPLE__)
      // macOS: the user-interactive QoS class keeps the render thread on the performance cores (a new thread starts at the default class)
      // sst_render_qos 1 (phones): start at the utility class (efficiency cores); back to user-interactive past 6 ms average over 120 frames or 8 frames over 14 ms
      const int qos_mode = std::clamp(sst::cvars::render_qos.Get(), 0, 2);
      bool efficient = qos_mode == 2 || (qos_mode == 1 && sst::menu::video::kPhone);
      pthread_set_qos_class_self_np(efficient ? QOS_CLASS_UTILITY : QOS_CLASS_USER_INTERACTIVE, 0);

      if (efficient)
        REXLOG_INFO("[sst-native] render thread: utility QoS (the efficiency cores; sst_render_qos {})", qos_mode);

      double frame_busy_ms = 0, window_busy_ms = 0;
      uint32_t window_frames = 0, slow_frames = 0;
#elif defined(__ANDROID__)
      // Android: the big cores and the display threads' priority, as the game's rendering thread
      sst::android::BoostCurrentThread("render");
#endif
      CommandQueue &q = s->queue;
      s->renderer.DeferWait();
      double idle_ms = 0, morphs_before = 0;
      uint64_t draws_before = 0;

      for (;;)
      {
        Batch batch;

        {
          std::unique_lock lock(q.mutex);

          if (!q.stop && q.batches.empty())
          {
            q.render_waiting = true;
            const auto idle_from = std::chrono::steady_clock::now();
            q.work_cv.wait(lock, [&]
                           { return q.stop || !q.batches.empty(); });
            q.render_waiting = false;
            idle_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - idle_from).count();
          }

          if (q.batches.empty())
            return; // stopping

          batch = std::move(q.batches.front());
          q.batches.pop_front();
        }

#if defined(__APPLE__)
        const auto busy_from = std::chrono::steady_clock::now();
#endif

        {
          std::lock_guard lock(s->mutex);
          const bool active = g_active.load(std::memory_order_acquire);

          for (const Command &c : batch.commands)
          {
            ApplyDevice(*s, c);

            if (active)
              Execute(*s, c);
          }
        }

#if defined(__ANDROID__)
        if (batch.arena) // a frame's last batch
          sst::android::RenderFrameDone();
#endif

#if defined(__APPLE__)
        frame_busy_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - busy_from).count();

        // Back to the efficiency cores once 600 frames, ~10 s, average under 3 ms busy
        if (batch.arena && qos_mode == 1 && sst::menu::video::kPhone)
        {
          window_busy_ms += frame_busy_ms;
          slow_frames += frame_busy_ms > 14.0;
          ++window_frames;

          if (efficient && (window_frames == 120 || slow_frames >= 8))
          {
            const double avg = window_busy_ms / window_frames;

            if (avg > 6.0 || slow_frames >= 8)
            {
              efficient = false;
              pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
              static int s_logged = 0;

              if (s_logged++ < 16)
                REXLOG_INFO("[sst-native] render thread: user-interactive QoS for now - {:.2f} ms busy a frame on average, {} frames over 14 ms", avg, slow_frames);
            }

            window_busy_ms = 0;
            window_frames = slow_frames = 0;
          }
          else if (!efficient && window_frames == 600)
          {
            const double avg = window_busy_ms / window_frames;

            if (avg < 3.0 && slow_frames == 0)
            {
              efficient = true;
              pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
              static int s_logged = 0;

              if (s_logged++ < 16)
                REXLOG_INFO("[sst-native] render thread: back to utility QoS - {:.2f} ms busy a frame on average over 600 frames", avg);
            }

            window_busy_ms = 0;
            window_frames = slow_frames = 0;
          }
        }

        if (batch.arena)
          frame_busy_ms = 0;
#endif

        if (batch.arena)
        {
          batch.arena->Reset();

          {
            std::lock_guard lock(q.mutex);
            q.free_arenas.push_back(batch.arena);
            q.frames_done = batch.frame;
            q.done_cv.notify_all();
          }

          // The game goes on; this thread first waits until the GPU is down to the frame just submitted
          std::lock_guard lock(s->mutex);

          if (g_active.load(std::memory_order_acquire) && s->renderer.WaitsAfter())
            s->renderer.WaitPreviousFrame();

          // The sums start again at each stats line
          const double morphs = s->renderer.morph_wait_ms();
          const uint64_t draws = s->renderer.draws();
          sst::android::late::RenderFrame({0, idle_ms, s->renderer.last_gpu_wait_ms(), morphs >= morphs_before ? morphs - morphs_before : morphs, s->renderer.last_gpu_frame_ms(), unsigned(draws >= draws_before ? draws - draws_before : draws)});
          idle_ms = 0;
          morphs_before = morphs;
          draws_before = draws;
        }
      }
    }
  }

  // A C++ exception escaping a command (bad_alloc / length_error from garbage guest data) would end the process without a crash report: log it, skip the command, carry on
  void Execute(State &s, const Command &c)
  {
    try
    {
      Run(s, c);
    }
    catch (const std::exception &e)
    {
      SetGuestOverlays(nullptr, 0);
      s.renderer.SetDrawVertexCopies(nullptr, 0);
      static std::atomic<uint32_t> logged{0};

      if (logged.fetch_add(1) < 20)
        REXLOG_ERROR("[sst-native] command {} failed and was skipped: {} [{}] (draw: prim {} indexed {} start {} count {} base vertex {} UP {:08X})", int(c.kind), e.what(), typeid(e).name(), c.draw.prim, c.draw.indexed, c.draw.start, c.draw.count, c.draw.base_vertex, c.draw.up_data);
    }
    catch (...)
    {
      SetGuestOverlays(nullptr, 0);
      s.renderer.SetDrawVertexCopies(nullptr, 0);
      REXLOG_ERROR("[sst-native] command {} failed with an unknown exception and was skipped", int(c.kind));
    }
  }

  void StartRenderThread(State &s)
  {
    s.threaded = true;
    s.device.snap_addr = s.rt_dev_addr = 0; // the first capture sends the whole device block
    s.renderer.SetThreaded(true);
    CommandQueue &q = s.queue;

    for (int i = 0; i < 3; ++i)
    {
      q.arenas.push_back(std::make_unique<Arena>());

      // A frame's copies take ~15-20 MB: allocated and touched up front so the game thread doesn't page-fault fresh chunks mid-match
      q.arenas.back()->Alloc(size_t(32) << 20);
      q.arenas.back()->Reset();
      q.free_arenas.push_back(q.arenas.back().get());
    }

    s.arena = q.free_arenas.back();
    q.free_arenas.pop_back();
    s.batch.commands.reserve(kBatchCommands);
    q.thread = std::thread(RenderThreadMain, &s);
  }

  void StopRenderThread(State &s)
  {
    CommandQueue &q = s.queue;

    if (!q.thread.joinable())
      return;

    {
      std::lock_guard lock(q.mutex);
      q.stop = true;
      q.batches.clear();
    }

    q.work_cv.notify_all();
    q.done_cv.notify_all();
    q.thread.join();
  }
}
// Native renderer: GPU timing and the perf log lines

#include "gpu/native/renderer_internal.h"
#include "gpu/native/draw_context.h"

#if defined(__APPLE__)
#include <TargetConditionals.h>
#if TARGET_OS_IPHONE
#include <objc/message.h>
#include <objc/runtime.h>
#define SST_DEVICE_STATUS 1
#endif
#endif

namespace sst::native
{
  using namespace renderer_detail;

#if defined(SST_DEVICE_STATUS)
  namespace
  {
    // iOS: thermal state (clocks drop from "serious"), Low Power Mode and battery level for the perf line
    std::string DeviceStatus()
    {
      using Msg = id (*)(id, SEL);
      const auto send = reinterpret_cast<Msg>(objc_msgSend);
      id info = send(reinterpret_cast<id>(objc_getClass("NSProcessInfo")), sel_registerName("processInfo"));

      if (!info)
        return {};

      const long thermal = reinterpret_cast<long (*)(id, SEL)>(objc_msgSend)(info, sel_registerName("thermalState"));
      const bool low_power = reinterpret_cast<BOOL (*)(id, SEL)>(objc_msgSend)(info, sel_registerName("isLowPowerModeEnabled"));
      static const char *const kThermal[] = {"nominal", "fair", "serious", "critical"};
      std::string out = std::format("; device: thermal {}, Low Power Mode {}", thermal >= 0 && thermal < 4 ? kThermal[thermal] : "?", low_power ? "ON" : "off");

      if (id device = send(reinterpret_cast<id>(objc_getClass("UIDevice")), sel_registerName("currentDevice")))
      {
        static bool s_monitoring = false;

        if (!s_monitoring)
        {
          s_monitoring = true;
          reinterpret_cast<void (*)(id, SEL, BOOL)>(objc_msgSend)(device, sel_registerName("setBatteryMonitoringEnabled:"), YES);
        }

        const float level = reinterpret_cast<float (*)(id, SEL)>(objc_msgSend)(device, sel_registerName("batteryLevel"));
        const long state = reinterpret_cast<long (*)(id, SEL)>(objc_msgSend)(device, sel_registerName("batteryState"));

        if (level >= 0)
          out += std::format(", battery {:.0f}%{}", level * 100.0f, state == 2 ? " (charging)" : state == 3 ? " (full)"
                                                                                                            : "");
      }

      return out;
    }
  }
#else
  static std::string DeviceStatus() { return {}; }
#endif

  void Renderer::ReadGpuTime(uint32_t slot)
  {
    if (!timestamps_ || !timestamp_pending_[slot])
      return;

    // Per pass: the time from each mark to the next goes to the mark's target
    if (pass_ts_ && pass_marks_[slot].size() >= 2)
    {
      const std::vector<PassMark> &marks = pass_marks_[slot];
      const size_t begin = 8 * size_t(slot) * kPassMarks, end = 8 * (size_t(slot) * kPassMarks + marks.size());

      if (const uint8_t *pm = pass_readback_->Map(begin, end))
      {
        const uint64_t *t = reinterpret_cast<const uint64_t *>(pm + begin);

        const bool by_draw = !draw_marks_[slot].empty();

        if (by_draw)
          ReadDrawCosts(slot, t);

        for (size_t i = 0; !by_draw && i + 1 < marks.size(); ++i)
        {
          if (t[i + 1] < t[i] || !timestamp_frequency_)
            continue;

          const PassMark &m = marks[i];
          const uint64_t key = (uint64_t(m.rt) << 32) | (uint64_t(m.w) << 18) | (uint64_t(m.h) << 4) | m.kind;
          PassCost &c = pass_costs_[key];
          c.ms += double(t[i + 1] - t[i]) * 1000.0 / double(timestamp_frequency_);
          ++c.passes;
        }

        pass_frames_ += by_draw ? 0 : 1;
        pass_readback_->Unmap();
      }
    }

    pass_marks_[slot].clear();
    draw_marks_[slot].clear();

    timestamp_pending_[slot] = false;
    const uint8_t *mapped = timestamp_readback_->Map(16 * size_t(slot), 16 * size_t(slot) + 16);

    if (!mapped)
      return;

    uint64_t t[2];
    std::memcpy(t, mapped + 16 * slot, 16);
    timestamp_readback_->Unmap();

    if (t[1] <= t[0] || !timestamp_frequency_)
      return;

    const double ms = double(t[1] - t[0]) * 1000.0 / double(timestamp_frequency_);
    last_gpu_frame_ms_ = ms;
    prof_.gpu_ms_sum += ms;
    prof_.gpu_ms_max = std::max(prof_.gpu_ms_max, ms);
    ++prof_.gpu_frames;
  }

  void Renderer::CreateTimestampQueries()
  {
    timestamp_frequency_ = gfx_->TimestampFrequency();

    if (!timestamp_frequency_)
      return;

    timestamps_ = gfx_->CreateTimestampPool(2 * kSlots);

    if (!timestamps_)
      return;

    timestamp_readback_ = gfx_->CreateBuffer(16 * kSlots, gfx::HeapType::kReadback, D3D12_RESOURCE_STATE_COPY_DEST);

    if (!timestamp_readback_)
      timestamps_.reset();

    // Per-pass timestamps
    pass_ts_ = gfx_->CreateTimestampPool(kPassMarks * kSlots);
    pass_readback_ = pass_ts_ ? gfx_->CreateBuffer(8 * uint64_t(kPassMarks) * kSlots, gfx::HeapType::kReadback, D3D12_RESOURCE_STATE_COPY_DEST) : nullptr;

    if (!pass_ts_ || !pass_readback_)
    {
      pass_ts_.reset();
      pass_readback_.reset();
    }

    if (pass_ts_ && sst::cvars::native_draw_sample.Get() > 0)
    {
      draw_samples_ = gfx_->CreateSampleCountPool(kPassMarks * kSlots);
      draw_samples_readback_ = draw_samples_ ? gfx_->CreateBuffer(8 * uint64_t(kPassMarks) * kSlots, gfx::HeapType::kReadback, D3D12_RESOURCE_STATE_COPY_DEST) : nullptr;

      if (!draw_samples_readback_)
        draw_samples_.reset();
    }
  }

  void Renderer::MarkPass(uint32_t rt, uint32_t w, uint32_t h, uint8_t kind)
  {
    // Every frame: the backend's per-encoder breakdown groups by it
    static constexpr const char *kLabels[7] = {"game targets", "3D scene", "shadow map", "frame start", "present", "3D scene copies (FXAA)", "touch controls / fps counter"};
    list_->PassLabel(kind, kind < 7 ? kLabels[kind] : "other");

    std::vector<PassMark> &marks = pass_marks_[frame_res_];

    if (!pass_ts_ || !pass_sample_frame_ || marks.size() >= kPassMarks - 1)
      return;

    list_->WriteTimestamp(*pass_ts_, frame_res_ * kPassMarks + uint32_t(marks.size()));
    marks.push_back({rt, uint16_t(std::min(w, 65535u)), uint16_t(std::min(h, 65535u)), kind});
  }

  // Before a 3D scene draw of a sampled frame; true: its pixels are being counted
  bool Renderer::MarkDraw(const DrawContext &d, uint32_t pixels)
  {
    std::vector<PassMark> &marks = pass_marks_[frame_res_];

    if (marks.size() >= kDrawMarkLimit)
    {
      // The rest of the scene as one entry, so it isn't added to the last draw
      if (marks.size() == kDrawMarkLimit)
      {
        list_->WriteTimestamp(*pass_ts_, frame_res_ * kPassMarks + uint32_t(marks.size()));
        marks.push_back({0, 0, 0, 7});
      }

      return false;
    }

    DrawMark m;
    m.mark = uint32_t(marks.size());
    m.sample = ~0u;
    m.ps = d.ps_entry ? d.ps_entry->hash : 0;
    m.model = ModelFileId(FirstStreamPhys(d));
    const uint32_t blend = d.key.blend & 0xFFFF;
    m.state = uint8_t((blend != 0x0001 ? 1 : 0) | (d.ps && d.ps->spec ? 2 : 0) | (d.key.depth_write ? 4 : 0) | (Skinned(d.vs_entry) ? 8 : 0) | (d.key.depth_enable ? 0 : 16));
    m.triangles = d.draw_count / 3;

    if (m.ps && !draw_constants_logged_.contains(m.ps))
    {
      std::array<float, 96> &c = draw_constants_[m.ps];

      for (uint32_t i = 0; i < c.size(); ++i)
        c[i] = std::bit_cast<float>(be32(d.base, d.dev + kDevPSConstants + i * 4));
    }

    list_->WriteTimestamp(*pass_ts_, frame_res_ * kPassMarks + m.mark);
    marks.push_back({0, 0, 0, 7});
    draw_marks_[frame_res_].push_back(m);
    draw_pixels_[frame_res_] = pixels;

    if (!draw_samples_ || draw_samples_used_[frame_res_] >= kPassMarks)
      return false;

    list_->CountNextDraw(*draw_samples_, frame_res_ * kPassMarks + draw_samples_used_[frame_res_]);
    return true;
  }

  void Renderer::ReadDrawCosts(uint32_t slot, const uint64_t *times)
  {
    const size_t begin = 8 * size_t(slot) * kPassMarks, used = draw_samples_used_[slot];
    const uint8_t *mapped = used && draw_samples_readback_ ? draw_samples_readback_->Map(begin, begin + 8 * used) : nullptr;
    const uint64_t *counts = mapped ? reinterpret_cast<const uint64_t *>(mapped + begin) : nullptr;
    const std::vector<DrawMark> &draws = draw_marks_[slot];

    for (size_t i = 0; i < draws.size(); ++i)
    {
      const DrawMark &m = draws[i];

      if (times[m.mark + 1] < times[m.mark] || !timestamp_frequency_)
        continue;

      DrawCost &c = draw_costs_[{m.ps, m.model, m.state}];
      c.ms += double(times[m.mark + 1] - times[m.mark]) * 1000.0 / double(timestamp_frequency_);
      c.order += double(i);
      c.triangles += m.triangles;
      ++c.draws;

      if (counts && m.sample < used)
        c.pixels += counts[m.sample];
    }

    if (mapped)
      draw_samples_readback_->Unmap();

    draw_screen_pixels_ += draw_pixels_[slot];
    ++draw_cost_frames_;
  }

  void Renderer::LogDrawCosts()
  {
    if (!draw_cost_frames_ || draw_costs_.empty())
      return;

    const double frames = double(draw_cost_frames_), screen = double(std::max<uint64_t>(draw_screen_pixels_, 1));
    using Row = std::pair<std::tuple<uint64_t, uint32_t, uint8_t>, DrawCost>;
    std::vector<Row> v(draw_costs_.begin(), draw_costs_.end());
    std::sort(v.begin(), v.end(), [](const Row &a, const Row &b)
              { return a.second.ms > b.second.ms; });
    DrawCost kinds[4]; // solid, alpha-tested, blended, no depth test

    for (const auto &[k, c] : v)
    {
      const uint8_t state = std::get<2>(k);
      DrawCost &t = kinds[state & 16 ? 3 : state & 1 ? 2
                                       : state & 2   ? 1
                                                     : 0];
      t.ms += c.ms;
      t.draws += c.draws;
      t.pixels += c.pixels;
    }

    std::string text;
    static constexpr const char *kKind[4] = {"solid", "alpha-tested", "blended", "without depth test"};

    for (int i = 0; i < 4; ++i)
    {
      if (kinds[i].draws)
        text += std::format("{}{} {:.2f} ms, {:.0f} draws, {:.2f} screens of pixels", text.empty() ? "" : "; ", kKind[i], kinds[i].ms / frames, double(kinds[i].draws) / frames, double(kinds[i].pixels) / screen);
    }

    REXLOG_INFO("[sst-native] perf: 3D scene's GPU time by draw ({} frames; \"screens\": pixels drawn / the picture's): {}", draw_cost_frames_, text);

    for (size_t i = 0; i < v.size() && i < 14; ++i)
    {
      const auto &[ps, model, state] = v[i].first;
      const DrawCost &c = v[i].second;
      const double n = double(std::max<uint64_t>(c.draws, 1));
      REXLOG_INFO("[sst-native]     {:.2f} ms, {:.2f} screens ({:.1f} ns a pixel), {:.1f} draws, {:.1f}k triangles, drawn about #{:.0f}: {}{}{}{}{}, ps {:016X}", c.ms / frames, double(c.pixels) / screen, c.pixels ? c.ms * 1e6 / double(c.pixels) : 0.0, double(c.draws) / frames,
                  double(c.triangles) / frames / 1000.0, c.order / n, model < model_names_.size() ? model_names_[model] : std::string("?"), state & 8 ? " (skinned)" : "", state & 1 ? ", blended" : "", state & 2 ? ", alpha-tested" : "",
                  state & 16 ? ", no depth test" : state & 4 ? ""
                                                             : ", no depth write",
                  ps);
    }

    // The dearest ones' constants, once each
    for (size_t i = 0; i < v.size() && i < 4; ++i)
    {
      const uint64_t ps = std::get<0>(v[i].first);
      const auto it = draw_constants_.find(ps);

      if (it == draw_constants_.end() || !draw_constants_logged_.insert(ps).second)
        continue;

      std::string values;

      for (uint32_t r = 0; r < it->second.size() / 4; ++r)
        values += std::format(" c{} {:.4g} {:.4g} {:.4g} {:.4g};", r, it->second[r * 4], it->second[r * 4 + 1], it->second[r * 4 + 2], it->second[r * 4 + 3]);

      REXLOG_INFO("[sst-native]     constants of ps {:016X}:{}", ps, values);
    }

    draw_constants_.clear();
    draw_costs_.clear();
    draw_cost_frames_ = draw_screen_pixels_ = 0;
  }

  Renderer::FrameSnapshot Renderer::TakeFrameSnapshot() const
  {
    FrameSnapshot f;
    std::copy(std::begin(prof_.ticks), std::end(prof_.ticks), f.ticks);
    f.draws = stats_.draws;
    f.memexport_run = stats_.memexport_run;
    f.memexport_waits = stats_.memexport_waits;
    f.memexport_wait_ms = stats_.memexport_wait_ms;
    f.pipelines_created = stats_.pipelines_created;
    f.pipeline_ms = stats_.pipeline_ms;

    if (textures_)
    {
      const TextureCache::Counters t = textures_->TotalCounters();
      f.tex_created = t.created;
      f.tex_uploads = t.uploads;
      f.tex_upload_bytes = t.upload_bytes;
      f.tex_hashed_bytes = t.hashed_bytes;
      f.tex_upload_ms = t.upload_ms;
      f.tex_hash_ms = t.hash_ms;
    }

    return f;
  }

  // At each frame end, a frame over --sst_native_slow_frame_ms is logged with its own breakdown (10 s averages hide one-offs). A total smaller than its snapshot (reset) counts from 0.
  void Renderer::CheckSlowFrame(uint64_t frame)
  {
    const FrameSnapshot now = TakeFrameSnapshot();
    const FrameSnapshot &was = frame_prev_;
    const int32_t threshold = sst::cvars::native_slow_frame_ms.Get();

    auto d = [](auto a, auto b)
    { return a >= b ? a - b : a; };

    if (threshold > 0 && ms_per_tick_ > 0)
    {
      double phase[kPhCount], renderer = 0;

      for (uint32_t i = 0; i < kPhCount; ++i)
      {
        phase[i] = double(d(now.ticks[i], was.ticks[i])) * ms_per_tick_;

        if (i != kPhFenceWait)
          renderer += phase[i];
      }

      if (renderer >= threshold && (slow_frames_logged_ < 60 || (slow_frames_logged_ % 20) == 0))
      {
        static constexpr const char *kNames[kPhCount] = {"other", "memexport", "shaders", "inputs", "indices", "pipelines", "vertices", "constants", "textures", "ui fit", "recording", "clears", "submit", "GPU wait"};
        uint32_t order[kPhCount];

        for (uint32_t i = 0; i < kPhCount; ++i)
          order[i] = i;

        std::sort(std::begin(order), std::end(order), [&](uint32_t a, uint32_t b)
                  { return phase[a] > phase[b]; });

        std::string top;

        for (uint32_t i = 0; i < 5 && phase[order[i]] >= 0.5; ++i)
          top += std::format("{}{} {:.1f}", i ? ", " : "", kNames[order[i]], phase[order[i]]);

        REXLOG_INFO("[sst-native] slow render frame {}: {:.1f} ms in the renderer ({}); {} draws; textures: {} created, {} uploads ({:.1f} MB, {:.1f} ms), {:.1f} MB hashed ({:.1f} ms); memexport: {} run, waited {} times ({:.1f} ms); pipelines: {} ready ({:.1f} ms)", frame, renderer, top,
                    d(now.draws, was.draws), d(now.tex_created, was.tex_created), d(now.tex_uploads, was.tex_uploads), double(d(now.tex_upload_bytes, was.tex_upload_bytes)) / (1 << 20), d(now.tex_upload_ms, was.tex_upload_ms), double(d(now.tex_hashed_bytes, was.tex_hashed_bytes)) / (1 << 20),
                    d(now.tex_hash_ms, was.tex_hash_ms), d(now.memexport_run, was.memexport_run), d(now.memexport_waits, was.memexport_waits), d(now.memexport_wait_ms, was.memexport_wait_ms), d(now.pipelines_created, was.pipelines_created), d(now.pipeline_ms, was.pipeline_ms));
      }

      if (renderer >= threshold)
        ++slow_frames_logged_;
    }

    frame_prev_ = now;
  }

  // Every sst_native_log_every frames: where the frame time went.
  void Renderer::LogProfile()
  {
    Profile &p = prof_;
    const auto now = std::chrono::steady_clock::now();
    const uint64_t tsc = Tick();

    if (p.period_start.time_since_epoch().count() && p.frames)
    {
      const double wall_ms = std::chrono::duration<double, std::milli>(now - p.period_start).count();
      const double ms_per_tick = wall_ms / double(std::max<uint64_t>(1, tsc - p.period_tsc));
      ms_per_tick_ = ms_per_tick;
      const double frames = double(p.frames);

      auto ms = [&](Phase ph)
      {
        return double(p.ticks[ph]) * ms_per_tick / frames;
      };

      double renderer = 0;

      for (uint32_t i = 0; i < kPhCount; ++i)
      {
        if (i != kPhFenceWait)
          renderer += ms(Phase(i));
      }

      const double frame = p.frame_ms_sum / frames;
      REXLOG_INFO("[sst-native] perf: {:.1f} fps, frame {:.2f} ms avg / {:.1f} max ({:.0f}% over 1/60 s, {:.0f}% over 1/30 s); GPU {:.2f} ms avg / {:.1f} max{}", 1000.0 / frame, frame, p.frame_ms_max, 100.0 * p.over_60 / frames, 100.0 * p.over_30 / frames, p.gpu_frames ? p.gpu_ms_sum / p.gpu_frames : 0.0, p.gpu_ms_max, DeviceStatus());

      LogDrawCosts();

      if (pass_frames_ && !pass_costs_.empty())
      {
        std::vector<std::pair<uint64_t, PassCost>> v(pass_costs_.begin(), pass_costs_.end());

        std::sort(v.begin(), v.end(), [](const auto &x, const auto &y)
                  { return x.second.ms > y.second.ms; });

        std::string text;
        static constexpr const char *kKinds[7] = {"", " 3D scene", " shadow map", " frame start", " present copy", " 3D scene copies (FXAA)", " touch controls / fps counter"};

        for (size_t i = 0; i < v.size() && i < 10; ++i)
        {
          const uint64_t k = v[i].first;
          const uint32_t kind = uint32_t(k & 15), w = uint32_t((k >> 18) & 0x3FFF), h = uint32_t((k >> 4) & 0x3FFF);
          text += std::format(" {}{:.2f} ms ({:.1f}/frame);", kind >= 3 && kind <= 6 ? std::string(kKinds[kind] + 1) + " " : std::format("{:08X} {}x{}{} ", uint32_t(k >> 32), w, h, kKinds[kind]), v[i].second.ms / double(pass_frames_), double(v[i].second.passes) / double(pass_frames_));
        }

        REXLOG_INFO("[sst-native] perf: GPU by pass (per frame):{}", text);
        pass_costs_.clear();
        pass_frames_ = 0;
      }

      REXLOG_INFO("[sst-native] perf: {} per frame: {:.2f} ms in the renderer, {:.2f} ms {}; renderer: memexport {:.2f}, shaders {:.2f}, inputs {:.2f}, indices {:.2f}, pipelines {:.2f}, vertices {:.2f}, constants {:.2f}, textures {:.2f}, ui fit {:.2f}, recording {:.2f}, other {:.2f}, clears {:.2f}, "
                  "submit {:.2f}; waits: GPU {:.2f}, morphs {:.2f}",
                  threaded_ ? "render thread" : "game thread", renderer, std::max(0.0, frame - renderer), threaded_ ? "idle (waiting for the game's next frame)" : "in the game (and its own D3D)", ms(kPhMemexport), ms(kPhShaders), ms(kPhInputs), ms(kPhIndices), ms(kPhPipeline), ms(kPhVertices), ms(kPhConstants), ms(kPhTextures), ms(kPhUiFit), ms(kPhRecord), ms(kPhOther), ms(kPhClear), ms(kPhSubmit), ms(kPhFenceWait), stats_.memexport_wait_ms / frames);

      uint64_t acquires, repeats, skips;
      {
        std::lock_guard lock(slot_mutex_);
        acquires = acquires_;
        repeats = acquire_repeats_;
        skips = acquire_skips_;
        acquires_ = acquire_repeats_ = acquire_skips_ = 0;
      }

      REXLOG_INFO("[sst-native] perf: frames handed to the display: {} ({} shown twice, {} never shown); frame intervals over 20 ms: {}", acquires, repeats, skips, p.over_20);
    }

    const Profile fresh;
    const auto last = p.last_frame;
    p = fresh;
    p.last_frame = last;
    p.period_start = now;
    p.period_tsc = tsc;
  }
}
// Native renderer: simplified model index buffers

#include "gpu/native/model_lod.h"

#include "meshoptimizer.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>
#include <string_view>
#include <unordered_map>

namespace sst::native::model_lod
{
  namespace
  {
    struct ViewHash
    {
      size_t operator()(std::string_view v) const { return std::hash<std::string_view>{}(v); }
    };
  }

  Result Build(const Job &job)
  {
    const auto t0 = std::chrono::steady_clock::now();
    Result r;
    r.key = job.key;
    const uint32_t n = job.vertex_count;
    const size_t index_count = job.indices.size() - job.indices.size() % 3;
    r.triangles_before = r.triangles_after = uint32_t(index_count / 3);

    if (!n || index_count < 3)
      return r;

    // Decode vertex inputs as the GPU does (16 bytes per element)
    const size_t element_count = job.elements.size();
    const size_t key_bytes = element_count * 16;
    std::vector<uint32_t> decoded(size_t(n) * element_count * 4, 0);
    const bool morph = job.shape_bytes && job.shapes.size() == size_t(n) * job.shape_bytes;

    for (uint32_t v = 0; v < n; ++v)
    {
      for (size_t e = 0; e < element_count; ++e)
      {
        const Element &el = job.elements[e];
        uint32_t *out = &decoded[(size_t(v) * element_count + e) * 4];

        if (el.stream < 0 || size_t(el.stream) >= job.streams.size() || (morph && el.stream == job.morph_stream))
          continue;

        const Stream &s = job.streams[el.stream];
        const size_t at = size_t(v) * s.stride;

        // DecodeElement may read 16 bytes; stream copies include extra padding
        if (at + el.fetch.offset + 16 > s.bytes.size())
          continue;

        DecodeElement(el.fetch, s.endian, s.bytes.data() + at, out);
      }
    }

    // Weld vertices with identical inputs to the first match
    std::vector<uint32_t> rep(n);

    {
      std::unordered_map<std::string_view, uint32_t, ViewHash> seen;
      seen.reserve(n * 2);
      const char *bytes = reinterpret_cast<const char *>(decoded.data());
      std::vector<char> joined;
      const size_t joined_bytes = key_bytes + job.shape_bytes;

      if (morph)
      {
        joined.resize(size_t(n) * joined_bytes);

        for (uint32_t v = 0; v < n; ++v)
        {
          std::memcpy(&joined[v * joined_bytes], bytes + size_t(v) * key_bytes, key_bytes);
          std::memcpy(&joined[v * joined_bytes + key_bytes], &job.shapes[size_t(v) * job.shape_bytes], job.shape_bytes);
        }

        // LOW: a corner may use a neighbour's tangent / binormal (usage 6 / 7) if it points nearly the same way. The models have one per triangle corner, so nothing would be shared otherwise
        std::vector<size_t> tangents;

        for (size_t e = 0; e < element_count && job.loose; ++e)
        {
          if (job.elements[e].usage == 6 || job.elements[e].usage == 7)
          {
            tangents.push_back(e);

            for (uint32_t v = 0; v < n; ++v)
              std::fill_n(&joined[v * joined_bytes + e * 16], 16, char(0));
          }
        }

        auto close = [&](uint32_t a, uint32_t b)
        {
          for (size_t e : tangents)
          {
            float p[4], q[4];
            std::memcpy(p, &decoded[(size_t(a) * element_count + e) * 4], 16);
            std::memcpy(q, &decoded[(size_t(b) * element_count + e) * 4], 16);
            const float dot = p[0] * q[0] + p[1] * q[1] + p[2] * q[2];
            const float pp = p[0] * p[0] + p[1] * p[1] + p[2] * p[2], qq = q[0] * q[0] + q[1] * q[1] + q[2] * q[2];

            if (p[3] != q[3] || (std::memcmp(p, q, 16) && !(dot > 0.0f && dot * dot >= 0.75f * pp * qq))) // (within 30 degrees)
              return false;
          }

          return true;
        };

        std::vector<uint32_t> next(n, ~0u); // other representatives with the same key

        for (uint32_t v = 0; v < n; ++v)
        {
          const auto [it, added] = seen.emplace(std::string_view(&joined[v * joined_bytes], joined_bytes), v);
          uint32_t r0 = it->second;

          while (!added && !close(r0, v) && next[r0] != ~0u)
            r0 = next[r0];

          if (!added && !close(r0, v))
          {
            next[r0] = v;
            r0 = v;
          }

          rep[v] = r0;
        }
      }

      for (uint32_t v = 0; v < n && !morph; ++v)
        rep[v] = seen.emplace(std::string_view(bytes + size_t(v) * key_bytes, key_bytes), v).first->second;
    }

    std::vector<uint32_t> indices(index_count);
    std::vector<uint8_t> used(n, 0);
    uint32_t before = 0, after = 0;

    for (size_t i = 0; i < index_count; ++i)
    {
      const uint32_t v = std::min(job.indices[i], n - 1);
      before += !used[v];
      used[v] = 1;
      indices[i] = rep[v];
    }

    std::fill(used.begin(), used.end(), 0);

    for (uint32_t v : indices)
    {
      after += !used[v];
      used[v] = 1;
    }

    r.vertices_before = before;
    r.vertices_after = after;
    bool changed = job.weld && after * 10 <= before * 9; // Require at least 10% fewer vertices

    if (!job.weld)
    {
      for (size_t i = 0; i < index_count; ++i)
        indices[i] = std::min(job.indices[i], n - 1);
    }

    // Simplify vertex positions while locking dominant bone boundaries
    if (job.simplify && job.position >= 0 && size_t(job.position) < element_count && index_count >= 3 * 32)
    {
      std::vector<float> positions(size_t(n) * 3);
      bool finite = true;

      for (uint32_t v = 0; v < n; ++v)
      {
        const uint32_t *p = &decoded[(size_t(v) * element_count + size_t(job.position)) * 4];

        for (int c = 0; c < 3; ++c)
        {
          const float f = std::bit_cast<float>(p[c]);
          finite = finite && std::isfinite(f);
          positions[size_t(v) * 3 + c] = f;
        }
      }

      // Unwritten morph output may collapse to one point
      if (finite)
      {
        float lo[3] = {positions[0], positions[1], positions[2]}, hi[3] = {lo[0], lo[1], lo[2]};

        for (uint32_t v = 1; v < n; ++v)
        {
          for (int c = 0; c < 3; ++c)
          {
            lo[c] = std::min(lo[c], positions[size_t(v) * 3 + c]);
            hi[c] = std::max(hi[c], positions[size_t(v) * 3 + c]);
          }
        }

        if (std::max({hi[0] - lo[0], hi[1] - lo[1], hi[2] - lo[2]}) < 1e-5f)
        {
          r.retry = job.snapshot;
          finite = false;
        }
      }

      if (finite)
      {
        // Dominant bone: highest blend weight (BLENDINDICES 2, BLENDWEIGHT 1)
        int bones = -1, weights = -1;

        for (size_t e = 0; e < element_count; ++e)
        {
          if (job.elements[e].usage == 2 && bones < 0)
            bones = int(e);
          else if (job.elements[e].usage == 1 && weights < 0)
            weights = int(e);
        }

        std::vector<uint8_t> lock;

        if (bones >= 0)
        {
          std::vector<uint32_t> dominant(n, 0);

          for (uint32_t v = 0; v < n; ++v)
          {
            const uint32_t *b = &decoded[(size_t(v) * element_count + size_t(bones)) * 4];
            int best = 0;

            if (weights >= 0)
            {
              const uint32_t *w = &decoded[(size_t(v) * element_count + size_t(weights)) * 4];

              for (int c = 1; c < 4; ++c)
              {
                if (std::bit_cast<float>(w[c]) > std::bit_cast<float>(w[best]))
                  best = c;
              }
            }

            dominant[v] = b[best];
          }

          lock.assign(n, 0);

          for (size_t t = 0; t + 2 < index_count; t += 3)
          {
            const uint32_t a = indices[t], b = indices[t + 1], c = indices[t + 2];

            if (dominant[a] != dominant[b] || dominant[b] != dominant[c])
              lock[a] = lock[b] = lock[c] = 1;
          }
        }

        // LOW character LOD: weld across tangent / binormal differences (usage 6 / 7)
        std::vector<uint32_t> topo = indices;

        if (job.loose)
        {
          std::vector<uint32_t> loose(n);
          std::unordered_map<std::string_view, uint32_t, ViewHash> seen;
          seen.reserve(n * 2);
          std::vector<uint32_t> masked(decoded);

          for (uint32_t v = 0; v < n; ++v)
          {
            for (size_t e = 0; e < element_count; ++e)
            {
              if (job.elements[e].usage == 6 || job.elements[e].usage == 7)
                std::fill_n(&masked[(size_t(v) * element_count + e) * 4], 4, 0u);
            }
          }

          const char *bytes = reinterpret_cast<const char *>(masked.data());

          for (uint32_t v = 0; v < n; ++v)
            loose[v] = seen.emplace(std::string_view(bytes + size_t(v) * key_bytes, key_bytes), v).first->second;

          for (size_t i = 0; i < topo.size(); ++i)
          {
            topo[i] = loose[topo[i]];

            if (!lock.empty() && lock[indices[i]])
              lock[topo[i]] = 1;
          }
        }

        // Compact used vertices to avoid locking wedges; weight the first TEXCOORD to preserve textures
        int uv = -1;

        for (size_t e = 0; e < element_count && job.uv_weight > 0.0f; ++e)
        {
          if (job.elements[e].usage == 5 && job.elements[e].stream >= 0)
          {
            uv = int(e);
            break;
          }
        }

        std::vector<uint32_t> compact_of(n, ~0u), original_of;
        std::vector<float> cpos, cuv;
        std::vector<uint8_t> clock;
        std::vector<uint32_t> cindices(index_count);

        for (size_t i = 0; i < index_count; ++i)
        {
          const uint32_t v = topo[i];

          if (compact_of[v] == ~0u)
          {
            compact_of[v] = uint32_t(original_of.size());
            original_of.push_back(v);
            cpos.insert(cpos.end(), {positions[size_t(v) * 3], positions[size_t(v) * 3 + 1], positions[size_t(v) * 3 + 2]});

            if (uv >= 0)
            {
              const uint32_t *t = &decoded[(size_t(v) * element_count + size_t(uv)) * 4];

              for (int c = 0; c < 2; ++c)
              {
                const float f = std::bit_cast<float>(t[c]);
                cuv.push_back(std::isfinite(f) ? f : 0.0f);
              }
            }

            if (!lock.empty())
              clock.push_back(lock[v]);
          }

          cindices[i] = compact_of[v];
        }

        std::vector<uint32_t> out(index_count);
        const size_t target = std::max<size_t>(3, size_t(double(index_count / 3) * std::clamp(job.ratio, 0.05f, 1.0f)) * 3);
        float error = 0;
        const float uv_weights[2] = {job.uv_weight, job.uv_weight};
        const bool with_uv = uv >= 0 && cuv.size() == original_of.size() * 2;
        const size_t got = meshopt_simplifyWithAttributes(out.data(), cindices.data(), index_count, cpos.data(), original_of.size(), 12, with_uv ? cuv.data() : nullptr, with_uv ? 8 : 0, with_uv ? uv_weights : nullptr, with_uv ? 2 : 0, clock.empty() ? nullptr : clock.data(), target, std::max(job.error, 0.0f), meshopt_SimplifyLockBorder, &error);

        if (got >= 3 && got * 10 <= index_count * 9)
        {
          out.resize(got);

          for (uint32_t &v : out)
            v = original_of[v];

          indices.swap(out);
          r.error = error;
          r.triangles_after = uint32_t(got / 3);
          changed = true;
          std::fill(used.begin(), used.end(), 0);
          r.vertices_after = 0;

          for (uint32_t v : indices)
          {
            r.vertices_after += !used[v];
            used[v] = 1;
          }
        }
      }
    }

    if (changed)
    {
      r.useful = true;
      r.indices.resize(indices.size());

      for (size_t i = 0; i < indices.size(); ++i)
        r.indices[i] = indices[i] + job.vmin;
    }

    r.ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    return r;
  }

  Builder::Builder() : thread_([this]
                               { Run(); }) {}

  Builder::~Builder()
  {
    {
      std::lock_guard lock(mutex_);
      quit_ = true;
    }

    cv_.notify_all();

    if (thread_.joinable())
      thread_.join();
  }

  void Builder::Submit(std::unique_ptr<Job> job)
  {
    {
      std::lock_guard lock(mutex_);
      jobs_.push_back(std::move(job));
    }

    cv_.notify_one();
  }

  void Builder::Take(std::vector<Result> &out)
  {
    std::lock_guard lock(mutex_);

    for (Result &r : done_)
      out.push_back(std::move(r));

    done_.clear();
  }

  size_t Builder::Queued()
  {
    std::lock_guard lock(mutex_);
    return jobs_.size();
  }

  void Builder::Run()
  {
    for (;;)
    {
      std::unique_ptr<Job> job;

      {
        std::unique_lock lock(mutex_);
        cv_.wait(lock, [&]
                 { return quit_ || !jobs_.empty(); });

        if (quit_)
          return;

        job = std::move(jobs_.front());
        jobs_.pop_front();
      }

      Result r = Build(*job);
      std::lock_guard lock(mutex_);
      done_.push_back(std::move(r));
    }
  }
}
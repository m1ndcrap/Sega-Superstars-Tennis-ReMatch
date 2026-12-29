// Optimized model index buffers (VIDEO > MODEL DETAIL).
//
// Both methods preserve the original Xbox 360 vertex buffers:
// - Weld (sst_native_weld): merge identical shader inputs without visual changes.
// - Simplify (LOW / MEDIUM): reduce triangles using meshoptimizer while preserving borders and bone boundaries.
//
// Runs on a worker thread using copied vertex data.
// Original indices are used until results are ready.

#pragma once

#include "gpu/native/vertex_format.h"

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace sst::native::model_lod
{
  struct Element
  {
    FetchElement fetch;
    int stream = -1; // Index into Job::streams
    uint8_t usage = 0xFF;
  };

  struct Stream
  {
    std::vector<uint8_t> bytes; // Guest vertices [vmin, vmax] + 16 padding bytes
    uint32_t stride = 0, endian = 0;
  };

  struct Job
  {
    uint64_t key = 0;
    bool weld = true, simplify = false;
    bool loose = false;                // Ignore tangent / binormal differences
    bool snapshot = false;             // Retry if morph output has no shape
    float ratio = 0.5f, error = 0.01f; // Target triangle ratio and relative error
    float uv_weight = 1.0f;            // UV error weight (0: positions only)
    std::vector<uint32_t> indices;     // Triangle list relative to vmin
    uint32_t vertex_count = 0, vmin = 0;
    std::vector<Element> elements;
    int position = -1; // POSITION element index

    // Compare all morph targets and other streams, excluding the blended output
    std::vector<uint8_t> shapes;
    uint32_t shape_bytes = 0;
    int morph_stream = -1;
    std::vector<Stream> streams;
  };

  struct Result
  {
    uint64_t key = 0;
    bool useful = false;                              // Use optimized indices
    bool retry = false;                               // Morph output not ready
    std::vector<uint32_t> indices;                    // Absolute triangle indices
    uint32_t vertices_before = 0, vertices_after = 0; // Unique referenced vertices
    uint32_t triangles_before = 0, triangles_after = 0;
    float error = 0;
    double ms = 0;
  };

  // Background LOD worker
  class Builder
  {
  public:
    Builder();
    ~Builder();

    void Submit(std::unique_ptr<Job> job);

    // Retrieve completed results
    void Take(std::vector<Result> &out);
    size_t Queued();

  private:
    void Run();

    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<std::unique_ptr<Job>> jobs_;
    std::vector<Result> done_;
    bool quit_ = false;
    std::thread thread_;
  };

  // Synchronous LOD build (for tests)
  Result Build(const Job &job);
}
// Desktop HLSL compute kernels (D3D12 / Vulkan).
// DXC compiles kernels in order on a worker thread, then creates backend pipelines.

#pragma once

#include "gpu/native/gfx/gfx.h"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

namespace sst::gfx
{
  class HlslKernels
  {
  public:
    // Create a backend pipeline on the worker thread (SPIR-V retains entry).
    // Returns null with an error on failure; pipeline lives until destruction.
    using MakePipeline = std::function<std::shared_ptr<void>(const std::vector<uint8_t> &code, const std::string &entry, std::string &error)>;

    HlslKernels(ShaderFormat format, std::string backend, MakePipeline make);
    ~HlslKernels();

    HlslKernels(const HlslKernels &) = delete;
    HlslKernels &operator=(const HlslKernels &) = delete;

    // Kernels baked on the build machine (shaders/spirv_kernels.pack since phones have no DXC) and where to save the ones missing from it for the next bake
    static void SetPrebuilt(std::unordered_map<uint64_t, std::vector<uint8_t>> kernels, std::filesystem::path harvest_dir);

    // A kernel's identity in the pack
    static uint64_t Key(std::string_view source, std::string_view entry);

    // Get the pipeline by source address and entry point.
    // Caller must keep source alive; returns null while compiling or on failure.
    void *Get(const std::string &source, std::string_view entry);

  private:
    struct Entry
    {
      std::atomic<int> state{1}; // 1: compiling, 2: ready, 3: failed
      std::shared_ptr<void> pipeline;
      std::string source, entry;
    };

    void Run();

    ShaderFormat format_;
    std::string backend_;
    MakePipeline make_;

    std::mutex mutex_;
    std::condition_variable wake_;
    std::unordered_map<const std::string *, std::vector<std::shared_ptr<Entry>>> entries_; // Keyed by source address, then entry
    std::deque<std::shared_ptr<Entry>> queue_;
    bool stop_ = false;
    std::thread worker_;
  };
}
// Compute kernels from HLSL for D3D12 / Vulkan

#include "gpu/native/gfx/hlsl_kernels.h"
#include "gpu/native/dxc.h"
#include <rex/logging/log_category.h>

#include <chrono>
#include <cstdio>
#include <format>

namespace sst::gfx
{
  HlslKernels::HlslKernels(ShaderFormat format, std::string backend, MakePipeline make) : format_(format), backend_(std::move(backend)), make_(std::move(make)) {}

  HlslKernels::~HlslKernels()
  {
    {
      std::lock_guard lock(mutex_);
      stop_ = true;
    }

    wake_.notify_all();

    if (worker_.joinable())
      worker_.join();
  }

  void *HlslKernels::Get(const std::string &source, std::string_view entry)
  {
    std::shared_ptr<Entry> e;

    {
      std::lock_guard lock(mutex_);
      std::vector<std::shared_ptr<Entry>> &list = entries_[&source];

      for (const auto &k : list)
      {
        if (k->entry == entry)
          e = k;
      }

      if (!e)
      {
        e = std::make_shared<Entry>();
        e->source = source;
        e->entry = std::string(entry);
        list.push_back(e);
        queue_.push_back(e);

        // One thread for every kernel; compiles never take more than a core from the game
        if (!worker_.joinable())
          worker_ = std::thread([this]
                                { Run(); });

        wake_.notify_one();
      }
    }

    return e->state.load(std::memory_order_acquire) == 2 ? e->pipeline.get() : nullptr;
  }

  namespace
  {
    std::mutex g_prebuilt_mutex;
    std::unordered_map<uint64_t, std::vector<uint8_t>> g_prebuilt;
    std::filesystem::path g_harvest_dir;
  }

  void HlslKernels::SetPrebuilt(std::unordered_map<uint64_t, std::vector<uint8_t>> kernels, std::filesystem::path harvest_dir)
  {
    std::lock_guard lock(g_prebuilt_mutex);
    g_prebuilt = std::move(kernels);
    g_harvest_dir = std::move(harvest_dir);
  }

  uint64_t HlslKernels::Key(std::string_view source, std::string_view entry)
  {
    uint64_t h = 0xCBF29CE484222325ull;

    const auto mix = [&](std::string_view text)
    {
      for (unsigned char c : text)
        h = (h ^ c) * 0x100000001B3ull;
    };

    mix(entry);
    h = (h ^ 0u) * 0x100000001B3ull;
    mix(source);
    return h;
  }

  void HlslKernels::Run()
  {
    sst::native::dxc::Ref<IDxcCompiler3> compiler;

    for (;;)
    {
      std::shared_ptr<Entry> e;

      {
        std::unique_lock lock(mutex_);
        wake_.wait(lock, [this]
                   { return stop_ || !queue_.empty(); });

        if (stop_)
          return;

        e = std::move(queue_.front());
        queue_.pop_front();
      }

      const auto t0 = std::chrono::steady_clock::now();

      // Baked on the build machine (since mobile devices do not have DXC)
      if (format_ == ShaderFormat::kSpirv)
      {
        const uint64_t key = Key(e->source, e->entry);
        std::vector<uint8_t> baked;
        std::filesystem::path harvest;

        {
          std::lock_guard lock(g_prebuilt_mutex);

          if (auto it = g_prebuilt.find(key); it != g_prebuilt.end())
            baked = it->second;

          harvest = g_harvest_dir;
        }

        if (!baked.empty())
        {
          std::string error;
          e->pipeline = make_(baked, e->entry, error);

          if (e->pipeline)
            REXLOG_INFO("[sst-native] {}: compute kernel {} ready (baked, {:016X})", backend_, e->entry, key);
          else
            REXLOG_ERROR("[sst-native] {}: baked compute kernel {} ({:016X}) failed: {}", backend_, e->entry, key, error.substr(0, 4000));

          e->source.clear();
          e->source.shrink_to_fit();
          e->state.store(e->pipeline ? 2 : 3, std::memory_order_release);
          continue;
        }

        // Save uncompiled kernel source for offline baking (sst_shader_bake --kernels).
        if (!compiler && !harvest.empty() && FAILED(sst::native::dxc::CreateInstance(format_, CLSID_DxcCompiler, __uuidof(IDxcCompiler3), compiler.put())))
        {
          std::error_code ec;
          std::filesystem::create_directories(harvest, ec);
          const auto file = harvest / std::format("{:016X}.hlsl", key);

          if (!std::filesystem::exists(file, ec))
            if (FILE *f = std::fopen(file.string().c_str(), "wb"))
            {
              const std::string head = std::format("// sst-kernel entry={}\n", e->entry);
              std::fwrite(head.data(), 1, head.size(), f);
              std::fwrite(e->source.data(), 1, e->source.size(), f);
              std::fclose(f);
            }

          REXLOG_WARN("[sst-native] {}: compute kernel {} ({:016X}) isn't in the kernel pack and there is no compiler here: saved to {} for the next build (copy it to the build machine's SST_KERNEL_HARVEST_DIR)", backend_, e->entry, key, file.string());
          e->state.store(3, std::memory_order_release);
          continue;
        }
      }

      if (!compiler && FAILED(sst::native::dxc::CreateInstance(format_, CLSID_DxcCompiler, __uuidof(IDxcCompiler3), compiler.put())))
      {
        REXLOG_ERROR("[sst-native] {}: compute kernel {} not compiled: {} not available", backend_, e->entry, sst::native::dxc::LibraryName(format_));
        e->state.store(3, std::memory_order_release);
        continue;
      }

      const std::wstring entry(e->entry.begin(), e->entry.end());
      const bool spirv = format_ == ShaderFormat::kSpirv;

      // (no fast math: the results are compared with the CPU's word for word)
      std::vector<const wchar_t *> args = {L"-E", entry.c_str(), L"-HV", L"2021", L"-O3"};

      if (spirv)
        args.insert(args.end(), {L"-T", L"cs_6_2", L"-spirv", L"-fspv-target-env=vulkan1.2"});
      else
        args.insert(args.end(), {L"-T", L"cs_6_0", L"-Gis"});

      std::vector<uint8_t> code;
      std::string error;

      if (sst::native::dxc::Compile(compiler.get(), e->source, args.data(), uint32_t(args.size()), code, &error))
        e->pipeline = make_(code, e->entry, error);

      const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();

      if (e->pipeline)
        REXLOG_INFO("[sst-native] {}: compute kernel {} ready ({:.0f} ms to compile)", backend_, e->entry, ms);
      else
        REXLOG_ERROR("[sst-native] {}: compute kernel {} failed: {}", backend_, e->entry, error.substr(0, 4000));

      e->source.clear();
      e->source.shrink_to_fit();
      e->state.store(e->pipeline ? 2 : 3, std::memory_order_release);
    }
  }
}
// native renderer: shader cache

#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include <sst_translate.h>

#include "gpu/native/gfx/gfx.h"
#include "gpu/native/shader_pack.h"

namespace sst::native
{

  struct Worker; // per compile thread (shader_cache.cpp)

  enum class ShaderStage : uint8_t
  {
    kVertex,
    kPixel
  };

  // Shader bytecode (DXIL or SPIR-V, ShaderCache::format): owned (compiled or read from disk) or a view into the embedded pack / another variant
  class DxilBlob
  {
  public:
    const uint8_t *data() const { return view_ ? view_ : owned_.data(); }
    size_t size() const { return view_ ? view_size_ : owned_.size(); }
    bool empty() const { return size() == 0; }

    template <class It>
    void assign(It first, It last)
    {
      view_ = nullptr;
      owned_.assign(first, last);
    }

    void resize(size_t n)
    {
      view_ = nullptr;
      owned_.resize(n);
    }

    uint8_t *writable() { return owned_.data(); } // after resize

    void clear()
    {
      view_ = nullptr;
      view_size_ = 0;
      owned_.clear();
    }

    void set_view(const uint8_t *p, size_t n)
    {
      owned_.clear();
      view_ = p;
      view_size_ = n;
    }

  private:
    std::vector<uint8_t> owned_;
    const uint8_t *view_ = nullptr;
    size_t view_size_ = 0;
  };

  struct ShaderVariant
  {
    enum class State : uint8_t
    {
      kQueued,
      kReady,
      kFailed
    };
    std::atomic<State> state{State::kQueued};
    DxilBlob dxil;                    // valid once kReady (DXIL or SPIR-V)
    uint32_t spec = 0;                // SPIR-V: the value of specialization constant 0 (DXIL compiles it in: always 0)
    std::atomic<bool> claimed{false}; // a worker took its job (a boosted variant has two queued jobs; the second is skipped)
    std::atomic<bool> boosted{false}; // re-queued at the front because a draw needs it
  };

  struct ShaderEntry
  {
    uint64_t hash = 0;
    ShaderStage stage = ShaderStage::kVertex;
    bool memexport = false;                             // not translatable yet (custom path later)
    std::vector<uint8_t> container;                     // big-endian, as the game passed it
    std::vector<sst::xenos::VertexInput> vertex_inputs; // VS only: semantics it reads
    uint32_t ucode_offset = 0;                          // VS only: microcode offset in the physical part
    std::atomic<uint32_t> spec_mask{0};                 // spec-constant bits the shader reads (after variant 0)
    std::atomic<bool> translated{false};                // spec_mask valid

    // The render thread's: what it worked out from the shader (-1 / null: not yet)
    mutable int32_t render_constant_bytes = -1, render_constant_chunks = -1;
    mutable const void *render_texture_usage = nullptr;

    std::mutex variants_mutex;
    std::unordered_map<uint32_t, std::unique_ptr<ShaderVariant>> variants; // by spec value
  };

  class ShaderCache
  {
  public:
    // SPIR-V: one module per shader shared by its variants (spec constant 0 picks one at pipeline creation); no embedded pack (it holds DXIL), compiled modules kept in <cache_dir>/spirv
    bool Initialize(gfx::ShaderFormat format, const std::filesystem::path &cache_dir);
    void Shutdown();

    // SHADER PRECISION: FAST in use (fixed at startup)
    bool fast() const { return fast_; }

    // Game thread
    ShaderEntry *Register(const uint8_t *container, uint32_t size);

    // Associates a guest shader object (Create*Shader's return value) with its entry
    void BindObject(uint32_t guest_object, ShaderEntry *entry);
    ShaderEntry *FindObject(uint32_t guest_object) const;

    // Changes with every BindObject
    uint32_t bind_version() const { return bind_version_.load(std::memory_order_acquire); }

    // Variant for 'spec' (masked to the bits the shader uses): from the embedded pack when baked, else queued. nullptr while not ready or failed. `urgent` moves it to the front of the compile queue
    const ShaderVariant *GetVariant(ShaderEntry *entry, uint32_t spec, bool urgent = false);

    // Logs a one-line summary of the work done so far
    void LogStats(const char *when) const;

    // False: this shader is not in the pack and can't be compiled here (phones have no compiler), so draws using it would be left out. Any thread
    bool CanDraw(const uint8_t *container, uint32_t size) const;

    // Every shader of the SPIR-V pack with the values of its specialization constant draws can ask for; true: a vertex shader
    std::vector<std::pair<gfx::ShaderCode, bool>> PackShaders() const;

    bool spirv() const { return format_ == gfx::ShaderFormat::kSpirv; }

    // Pixel shaders in the pack that can leave out their shine
    uint32_t PackFlatShaders() const;
    uint64_t PackId() const;

    // <exe>/cache (the containers / spirv folders' parent)
    std::filesystem::path cache_root() const { return containers_dir_.parent_path(); }
    bool Idle() const { return pending_.load() == 0; }

  private:
    struct Job
    {
      ShaderEntry *entry;
      uint32_t spec;
      ShaderVariant *variant;
      bool urgent;
    };

    void Enqueue(const Job &job);
    bool FromPack(ShaderEntry *entry, uint32_t spec, ShaderVariant *variant);

    void WorkerMain(unsigned index);
    void Build(Worker &worker, const Job &job);

    std::filesystem::path FilePath(uint64_t hash, uint32_t spec) const;

    gfx::ShaderFormat format_ = gfx::ShaderFormat::kDxil;
    std::filesystem::path cache_dir_;
    bool fast_ = false;                    // SHADER PRECISION: FAST (sst_fast_shaders at startup, and the exe has the fast pack)
    uint32_t version_ = 0;                 // disk cache version: pack::CacheVersion(fast_)
    bool no_compiler_ = false;             // DXC isn't there (phones): only shaders in the pack are drawn
    std::filesystem::path containers_dir_; // <exe>/cache/containers: shaders missing from the pack, for the next build to bake

    mutable std::shared_mutex entries_mutex_;
    std::unordered_map<uint64_t, std::unique_ptr<ShaderEntry>> entries_;
    std::unordered_map<uint32_t, ShaderEntry *> objects_;
    std::atomic<uint32_t> bind_version_{1};

    std::mutex queue_mutex_;
    std::condition_variable queue_cv_;
    std::deque<Job> queue_;  // shaders created by the game, in creation order
    std::deque<Job> urgent_; // variants a draw is waiting for (taken first)
    bool stopping_ = false;
    std::vector<std::thread> workers_;

    pack::View pack_;                   // the exe's embedded shader pack (empty if the build didn't bake one)
    std::vector<uint8_t> pack_storage_; // the pack unpacked (pack_ and the variants point into it)

    // Debug (--sst_shader_override=<folder>): <HASH>.hlsl replaces that shader's HLSL (first line may be "// dxc: <args>"); all.args adds DXC arguments to all. Overrides bypass the pack and disk cache
    struct Override
    {
      std::string source;             // replacement HLSL (empty = translate as usual)
      std::vector<std::wstring> args; // extra DXC arguments
    };

    std::filesystem::path override_dir_;
    std::unordered_map<uint64_t, Override> overrides_;
    std::vector<std::wstring> override_all_args_;
    bool override_all_ = false;

    const Override *FindOverride(uint64_t hash) const;

  public:
    struct Stats
    {
      std::atomic<uint32_t> registered{0}, memexport{0};
      std::atomic<uint32_t> from_pack{0}, from_disk{0}, compiled{0}, failed{0}, boosted{0};
      std::atomic<uint64_t> compile_us{0};
      std::atomic<bool> unsigned_warned{false};
    };

  private:
    Stats stats_;
    std::atomic<uint32_t> pending_{0};
  };
}
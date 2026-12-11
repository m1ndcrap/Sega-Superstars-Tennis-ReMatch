// Host SPIR-V to MSL conversion for iOS (msl_pack.h)
//   sst_msl_bake --out <msl.pack> [--pack <spirv*.pack>]... [--spv <module.spv>]... [--requests <msl_requests*.txt>]... [--pixel-defaults <spirv*.pack>]...
//
// --pack / --spv      Input SPIR-V packs or modules
// --requests          Recorded conversions: SPIR-V hash, flags, kept vertex outputs
// --pixel-defaults    Convert all pixel shaders with color / depth and all inputs
//
// Uses SpirvToMsl (metal_shaders.cpp) on all cores; host C++17 build with SPIRV-Cross

#include "gpu/native/gfx/metal/msl_pack.h"
#include "gpu/native/gfx/metal/metal_shaders.h"
#include "gpu/native/shader_pack.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace fs = std::filesystem;
namespace pack = sst::native::pack;
namespace metal = sst::gfx::metal;
namespace mslpack = sst::gfx::metal::mslpack;

namespace
{
  struct Module
  {
    const uint8_t *data = nullptr;
    size_t size = 0;
    int model = -1; // SPIR-V execution model (0 vertex, 4 fragment)
  };

  struct Job
  {
    uint64_t key = 0;
    const Module *module = nullptr;
    metal::MslRequest request;
  };

  struct Done
  {
    uint64_t key = 0;
    uint32_t spirv_size = 0;
    std::vector<uint8_t> packed;
    uint32_t raw_size = 0;
  };

  std::vector<uint8_t> ReadFile(const fs::path &path)
  {
    std::ifstream in(path, std::ios::binary);

    if (!in)
      return {};

    return std::vector<uint8_t>((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  }

  int ExecutionModel(const uint8_t *data, size_t size)
  {
    if (size < 20)
      return -1;

    std::vector<uint32_t> w(size / 4);
    std::memcpy(w.data(), data, w.size() * 4);

    if (w[0] != 0x07230203u)
      return -1;

    for (size_t i = 5; i < w.size();)
    {
      const uint32_t count = w[i] >> 16, op = w[i] & 0xFFFF;

      if (count == 0)
        break;

      if (op == 15 && i + 1 < w.size())
        return int(w[i + 1]);

      i += count;
    }

    return -1;
  }

  // Load raw or planar-compressed SPIR-V packs
  bool LoadPack(const fs::path &path, std::vector<std::vector<uint8_t>> &storage, std::vector<Module> &out)
  {
    std::vector<uint8_t> file = ReadFile(path);

    if (file.size() < sizeof(pack::CompressedHeader))
      return false;

    pack::CompressedHeader ch;
    std::memcpy(&ch, file.data(), sizeof(ch));

    if (ch.magic == pack::kCompressedMagic)
    {
      std::vector<uint8_t> raw;

      if (ch.algorithm != pack::kAlgorithmLzPlanar || !pack::DecompressPlanar(file.data() + sizeof(ch), file.size() - sizeof(ch), size_t(ch.raw_size), raw))
        return false;

      file.swap(raw);
    }

    pack::Header h;

    if (file.size() < sizeof(h))
      return false;

    std::memcpy(&h, file.data(), sizeof(h));

    if (h.magic != pack::kMagic || file.size() < sizeof(h) + size_t(h.count) * sizeof(pack::Entry))
      return false;

    storage.push_back(std::move(file));
    const std::vector<uint8_t> &data = storage.back();

    for (uint32_t i = 0; i < h.count; ++i)
    {
      pack::Entry e;
      std::memcpy(&e, data.data() + sizeof(h) + size_t(i) * sizeof(e), sizeof(e));

      if (!e.size || size_t(e.offset) + e.size > data.size())
        continue;

      Module m;
      m.data = data.data() + e.offset;
      m.size = e.size;
      m.model = ExecutionModel(m.data, m.size);
      out.push_back(m);
    }

    return true;
  }
}

int main(int argc, char **argv)
{
  fs::path out_path;
  std::vector<fs::path> packs, spvs, requests, pixel_defaults;

  for (int i = 1; i + 1 < argc; i += 2)
  {
    const std::string a = argv[i];

    if (a == "--out")
    {
      out_path = argv[i + 1];
    }
    else if (a == "--pack")
    {
      packs.emplace_back(argv[i + 1]);
    }
    else if (a == "--spv")
    {
      spvs.emplace_back(argv[i + 1]);
    }
    else if (a == "--requests")
    {
      requests.emplace_back(argv[i + 1]);
    }
    else if (a == "--pixel-defaults")
    {
      pixel_defaults.emplace_back(argv[i + 1]);
    }
    else
    {
      std::fprintf(stderr, "sst_msl_bake: unknown argument %s\n", a.c_str());
      return 2;
    }
  }

  if (out_path.empty())
  {
    std::fprintf(stderr, "usage: sst_msl_bake --out <msl.pack> [--pack <spirv.pack>]... [--spv <x.spv>]... [--requests <msl_requests.txt>]... [--pixel-defaults <spirv.pack>]...\n");
    return 2;
  }

  const auto start = std::chrono::steady_clock::now();
  const bool ios = metal::MslForIos();

  // Modules by hash
  std::vector<std::vector<uint8_t>> storage;
  std::unordered_map<uint64_t, Module> modules;
  std::vector<Job> jobs;
  std::unordered_map<uint64_t, size_t> job_of; // key -> jobs index

  auto add_job = [&](const Module &m, const metal::MslRequest &r)
  {
    const uint64_t hash = mslpack::SpirvHash(m.data, m.size);
    const auto it = modules.find(hash);

    if (it == modules.end())
      return;

    const uint64_t key = mslpack::Key(hash, mslpack::RequestFlags(r, ios), r.keep_outputs);

    if (job_of.emplace(key, jobs.size()).second)
      jobs.push_back({key, &it->second, r});
  };

  for (const fs::path &p : packs)
  {
    std::vector<Module> list;

    if (!LoadPack(p, storage, list))
    {
      std::fprintf(stderr, "sst_msl_bake: %s isn't a SPIR-V shader pack (skipped)\n", p.string().c_str());
      continue;
    }

    for (const Module &m : list)
      modules.emplace(mslpack::SpirvHash(m.data, m.size), m);

    std::printf("sst_msl_bake: %zu SPIR-V modules in %s\n", list.size(), p.string().c_str());
  }

  for (const fs::path &p : spvs)
  {
    storage.push_back(ReadFile(p));
    const std::vector<uint8_t> &d = storage.back();

    if (d.size() >= 20)
    {
      Module m{d.data(), d.size(), ExecutionModel(d.data(), d.size())};
      modules.emplace(mslpack::SpirvHash(m.data, m.size), m);
    }
  }

  // Recorded phone requests
  size_t request_lines = 0, request_missing = 0, request_other_target = 0;

  for (const fs::path &p : requests)
  {
    std::ifstream in(p);
    std::string line;

    while (std::getline(in, line))
    {
      unsigned long long hash = 0, keep = 0;
      unsigned flags = 0;

      if (std::sscanf(line.c_str(), "%llx %x %llx", &hash, &flags, &keep) != 3)
        continue;

      ++request_lines;

      if (bool(flags & 8) != ios)
      {
        ++request_other_target;
        continue;
      }

      const auto it = modules.find(hash);

      if (it == modules.end())
      {
        ++request_missing;
        continue;
      }

      metal::MslRequest r;
      r.vertex = flags & 1;
      r.color = flags & 2;
      r.depth = flags & 4;
      r.keep_outputs = keep;
      add_job(it->second, r);
    }
  }

  const size_t from_requests = jobs.size();

  // Convert pixel shaders with default options
  for (const fs::path &p : pixel_defaults)
  {
    std::vector<Module> list;

    if (!LoadPack(p, storage, list))
      continue;

    for (const Module &m : list)
    {
      if (m.model != 4)
        continue;

      metal::MslRequest r;
      r.vertex = false;
      r.color = true;
      r.depth = true;

      // Reuse modules already loaded by --pack
      if (!modules.count(mslpack::SpirvHash(m.data, m.size)))
        modules.emplace(mslpack::SpirvHash(m.data, m.size), m);

      add_job(m, r);
    }
  }

  std::printf("sst_msl_bake: %zu conversions (%zu from %zu recorded requests: %zu not in these packs, %zu for another target; %zu pixel shader defaults)\n", jobs.size(), from_requests, request_lines, request_missing, request_other_target, jobs.size() - from_requests);

  // Convert in parallel
  std::vector<Done> done(jobs.size());
  std::atomic<size_t> next{0}, failed{0};
  std::mutex log_mutex;
  const unsigned threads = std::max(1u, std::thread::hardware_concurrency());
  std::vector<std::thread> pool;

  for (unsigned t = 0; t < threads; ++t)
  {
    pool.emplace_back([&]
                      {
      for (size_t i; (i = next.fetch_add(1)) < jobs.size();)
      {
        const Job &j = jobs[i];
        const metal::MslResult r = metal::SpirvToMsl(j.module->data, j.module->size, j.request);

        if (r.source.empty())
        {
          failed.fetch_add(1);
          std::lock_guard lock(log_mutex);
          std::fprintf(stderr, "sst_msl_bake: a %s shader didn't convert: %s\n", j.request.vertex ? "vertex" : "pixel", r.error.c_str());
          continue;
        }

        std::vector<uint8_t> raw(r.entry.begin(), r.entry.end());
        raw.push_back(0);
        raw.insert(raw.end(), r.source.begin(), r.source.end());
        done[i].key = j.key;
        done[i].spirv_size = uint32_t(j.module->size);
        done[i].raw_size = uint32_t(raw.size());
        done[i].packed = pack::lz::Compress(raw.data(), raw.size());
      } });
  }

  for (std::thread &t : pool)
    t.join();

  // Sort pack entries by key
  std::vector<const Done *> kept;

  for (const Done &d : done)
  {
    if (!d.packed.empty())
      kept.push_back(&d);
  }

  std::sort(kept.begin(), kept.end(), [](const Done *a, const Done *b)
            { return a->key < b->key; });

  std::vector<mslpack::Entry> entries(kept.size());
  size_t offset = sizeof(mslpack::Header) + kept.size() * sizeof(mslpack::Entry);
  uint64_t raw_total = 0;

  for (size_t i = 0; i < kept.size(); ++i)
  {
    entries[i] = {kept[i]->key, uint32_t(offset), uint32_t(kept[i]->packed.size()), kept[i]->raw_size, kept[i]->spirv_size};
    offset += kept[i]->packed.size();
    raw_total += kept[i]->raw_size;
  }

  if (offset > 0xFFFFFFFFull)
  {
    std::fprintf(stderr, "sst_msl_bake: the pack would pass 4 GB\n");
    return 1;
  }

  const mslpack::Header header{mslpack::kMagic, mslpack::kFormat, metal::kMslConvertVersion, uint32_t(kept.size())};
  std::error_code ec;

  if (out_path.has_parent_path())
    fs::create_directories(out_path.parent_path(), ec);

  const fs::path tmp = out_path.string() + ".tmp";

  {
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char *>(&header), sizeof(header));
    out.write(reinterpret_cast<const char *>(entries.data()), std::streamsize(entries.size() * sizeof(mslpack::Entry)));

    for (const Done *d : kept)
      out.write(reinterpret_cast<const char *>(d->packed.data()), std::streamsize(d->packed.size()));

    if (!out)
    {
      std::fprintf(stderr, "sst_msl_bake: can't write %s\n", tmp.string().c_str());
      return 1;
    }
  }

  fs::rename(tmp, out_path, ec);

  if (ec)
  {
    std::fprintf(stderr, "sst_msl_bake: can't write %s: %s\n", out_path.string().c_str(), ec.message().c_str());
    return 1;
  }

  std::printf("sst_msl_bake: %zu shaders, %.1f MB of MSL in %.1f MB (%s) in %.1f s on %u threads%s\n", kept.size(), double(raw_total) / (1 << 20), double(offset) / (1 << 20), out_path.string().c_str(), std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(), threads, failed ? " - some failed (above): the app converts those itself" : "");
  return 0;
}
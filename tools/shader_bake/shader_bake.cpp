// sst_shader_bake - build-time shader compiler for sst_rematch. Finds every Xbox 360 shader container in the game's ShaderCache code-cache files (and, optionally, raw containers dumped with --sst_dump_shaders), translates each with the vendored XenosRecomp, compiles every
// spec-constant variant the renderer can request with DXC, and writes one pack (src/gpu/native/shader_pack.h) that CMake embeds in the exe. Players then never compile these shaders.
// --spirv: SPIR-V for the Vulkan renderer instead (one module per shader: the variant is a specialization constant), compressed with the portable planar LZ codec; CMake puts it next to the exe (shaders/spirv*.pack). Builds and runs on Windows and Linux.

#include <sst_translate.h>

#include "gpu/native/shader_pack.h"
#include "shader_slim.h"

#include <xxhash.h>

#include "gpu/native/dxc.h" // (dxcapi.h, windows.h on Windows, and dxc::Ref)

#if defined(_WIN32)
#include <compressapi.h>
#else
#include <dlfcn.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cstring>
#include <cwchar>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
namespace pack = sst::native::pack;
template <class T>
using Ref = sst::native::dxc::Ref<T>;

namespace
{
  std::vector<uint8_t> ReadFile(const fs::path &path)
  {
    std::ifstream in(path, std::ios::binary);
    std::vector<uint8_t> data;

    if (!in)
      return data;

    in.seekg(0, std::ios::end);
    data.resize(size_t(in.tellg()));
    in.seekg(0);
    in.read(reinterpret_cast<char *>(data.data()), std::streamsize(data.size()));
    return data;
  }

  std::string Lower(std::string s)
  {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c)
                   { return char(std::tolower(c)); });
    return s;
  }

  bool IsSigned(const uint8_t *dxil, size_t size)
  {
    if (size < 20)
      return false;

    for (size_t i = 4; i < 20; ++i)
      if (dxil[i])
        return true;

    return false;
  }

  // The containers anywhere in a file, with no length in front of them: the models (.cog in RESOURCE.PAC) and the game's program hold theirs that way. The header has to add up (checked against every shader known)
  uint32_t EmbeddedContainerSize(const uint8_t *p, size_t avail)
  {
    const uint32_t len = pack::ContainerSize(p, avail);

    if (!len)
      return 0;

    const uint32_t virt = pack::ReadBE32(p + 4), phys = pack::ReadBE32(p + 8), constants = pack::ReadBE32(p + 0x10), shader = pack::ReadBE32(p + 0x18);

    if (virt % 4 || phys % 4 || constants >= virt || pack::ReadBE32(p + 0x14) > virt || shader < 36 || shader % 4 || shader > virt - 8 || pack::ReadBE32(p + 0x1C) || pack::ReadBE32(p + 0x20))
      return 0;

    const uint64_t code = pack::ReadBE32(p + shader), bytes = pack::ReadBE32(p + shader + 4);

    if (!bytes || bytes % 12 || code + bytes > phys)
      return 0;

    // The constant table: { size, 28, creator, version, count, first entry, ... }, each entry 20 bytes and starting with where its name is
    if (constants < 36 || uint64_t(constants) + 32 > virt)
      return 0;

    const uint8_t *table = p + constants + 4;
    const uint64_t table_size = pack::ReadBE32(p + constants), count = pack::ReadBE32(table + 12), first = pack::ReadBE32(table + 16);

    if (table_size < 28 || constants + 4 + table_size > virt || pack::ReadBE32(table) != 28 || pack::ReadBE32(table + 4) >= table_size || pack::ReadBE32(table + 8) < 0xFFFE0000u || count > 256 || first + 20 * count > table_size)
      return 0;

    for (uint64_t i = 0; i < count; ++i)
    {
      const uint32_t name = pack::ReadBE32(table + first + 20 * i);

      if (!name || name >= table_size || table[name] < 32 || table[name] > 126)
        return 0;
    }

    return len;
  }

  // Calls fn(container, size) for each of them. The file is read in pieces (RESOURCE.PAC is large)
  template <class Fn>
  bool ForEachEmbedded(const uint8_t *data, size_t size, size_t &pos, bool last, Fn &&fn)
  {
    constexpr size_t kMaxContainer = 1u << 20;

    while (pos + 36 <= size)
    {
      const auto *at = static_cast<const uint8_t *>(std::memchr(data + pos, 0x10, size - pos - 35));

      if (!at)
      {
        pos = size - 35;
        break;
      }

      pos = size_t(at - data);

      if (at[1] != 0x2A || at[2] != 0x11)
      {
        ++pos;
        continue;
      }

      // Might go on past this piece
      if (!last && size - pos < kMaxContainer)
        return false;

      const uint32_t len = EmbeddedContainerSize(at, size - pos);

      if (len)
        fn(at, len);

      ++pos;
    }

    return true;
  }

  template <class Fn>
  bool ScanEmbedded(const fs::path &path, Fn &&fn, size_t piece = 64u << 20)
  {
    std::ifstream in(path, std::ios::binary);

    if (!in)
      return false;

    std::vector<uint8_t> buffer;
    size_t kept = 0;

    for (;;)
    {
      buffer.resize(kept + piece);
      in.read(reinterpret_cast<char *>(buffer.data() + kept), std::streamsize(piece));
      const size_t got = size_t(in.gcount()), size = kept + got;
      const bool last = got < piece;
      size_t pos = 0;
      ForEachEmbedded(buffer.data(), size, pos, last, fn);

      if (last)
        return in.eof();

      pos = std::min(pos, size);
      kept = size - pos;
      std::memmove(buffer.data(), buffer.data() + pos, kept);
    }
  }

  // AES-128 decryption, for the game's program (default.xex)
  class Aes128
  {
  public:
    explicit Aes128(const uint8_t *key)
    {
      uint8_t p = 1, q = 1;

      do
      {
        p = uint8_t(p ^ (p << 1) ^ (p & 0x80 ? 0x1B : 0));
        q ^= uint8_t(q << 1);
        q ^= uint8_t(q << 2);
        q ^= uint8_t(q << 4);

        if (q & 0x80)
          q ^= 0x09;

        const auto rot = [&](int n)
        { return uint8_t(q << n | q >> (8 - n)); };
        sbox_[p] = uint8_t(q ^ rot(1) ^ rot(2) ^ rot(3) ^ rot(4) ^ 0x63);
      } while (p != 1);

      sbox_[0] = 0x63;

      for (int i = 0; i < 256; ++i)
        inverse_[sbox_[i]] = uint8_t(i);

      for (int i = 0; i < 256; ++i)
        for (int m = 0; m < 4; ++m)
          mul_[m][i] = Mul(uint8_t(i), std::array<uint8_t, 4>{14, 11, 13, 9}[size_t(m)]);

      std::memcpy(round_, key, 16);
      uint8_t rcon = 1;

      for (int i = 16; i < 176; i += 4)
      {
        uint8_t t[4] = {round_[i - 4], round_[i - 3], round_[i - 2], round_[i - 1]};

        if (i % 16 == 0)
        {
          const uint8_t first = t[0];
          t[0] = uint8_t(sbox_[t[1]] ^ rcon), t[1] = sbox_[t[2]], t[2] = sbox_[t[3]], t[3] = sbox_[first];
          rcon = Mul(rcon, 2);
        }

        for (int k = 0; k < 4; ++k)
          round_[i + k] = uint8_t(round_[i - 16 + k] ^ t[k]);
      }
    }

    void Decrypt(const uint8_t *in, uint8_t *out) const
    {
      uint8_t s[16], t[16];

      for (int i = 0; i < 16; ++i)
        s[i] = uint8_t(in[i] ^ round_[160 + i]);

      for (int r = 9; r >= 0; --r)
      {
        for (int c = 0; c < 4; ++c)
          for (int k = 0; k < 4; ++k)
            t[((c + k) % 4) * 4 + k] = inverse_[s[c * 4 + k]];

        for (int i = 0; i < 16; ++i)
          t[i] ^= round_[r * 16 + i];

        for (int c = 0; c < 16; c += 4)
          for (int k = 0; k < 4; ++k)
            s[c + k] = r ? uint8_t(mul_[0][t[c + k]] ^ mul_[1][t[c + (k + 1) % 4]] ^ mul_[2][t[c + (k + 2) % 4]] ^ mul_[3][t[c + (k + 3) % 4]]) : t[c + k];
      }

      std::memcpy(out, s, 16);
    }

  private:
    static uint8_t Mul(uint8_t a, uint8_t b)
    {
      uint8_t r = 0;

      for (; b; b >>= 1, a = uint8_t(a << 1 ^ (a & 0x80 ? 0x1B : 0)))
        if (b & 1)
          r ^= a;

      return r;
    }

    uint8_t sbox_[256] = {}, inverse_[256] = {}, mul_[4][256] = {}, round_[176] = {};
  };

  // The program inside an XEX2 file (retail key, "basic" or no compression, as this game's), empty when it is something else
  std::vector<uint8_t> LoadXex(const fs::path &path)
  {
    const std::vector<uint8_t> file = ReadFile(path);
    std::vector<uint8_t> image;
    const auto be = [&](size_t at) -> uint32_t
    { return at + 4 <= file.size() ? pack::ReadBE32(file.data() + at) : 0; };

    if (file.size() < 0x18 || std::memcmp(file.data(), "XEX2", 4) != 0)
      return image;

    const size_t start = be(8), security = be(0x10);
    size_t format = 0;

    for (uint32_t i = 0, n = std::min(be(0x14), 256u); i < n; ++i)
      if (be(0x18 + i * 8) == 0x3FF)
        format = be(0x1C + i * 8);

    if (!format || format + 8 > file.size() || start >= file.size() || security + 0x160 > file.size())
      return image;

    const uint32_t size = be(format), kinds = be(format + 4);
    std::vector<uint8_t> body(file.begin() + std::ptrdiff_t(start), file.end());

    if (kinds >> 16) // encrypted: the file's key, itself encrypted with the console's, then CBC
    {
      static constexpr uint8_t kRetail[16] = {0x20, 0xB1, 0x85, 0xA5, 0x9D, 0x28, 0xFD, 0xC3, 0x40, 0x58, 0x3F, 0xBB, 0x08, 0x96, 0xBF, 0x91};
      uint8_t key[16], previous[16] = {}, next[16];
      Aes128(kRetail).Decrypt(file.data() + security + 0x150, key);
      const Aes128 aes(key);

      for (size_t at = 0; at + 16 <= body.size(); at += 16)
      {
        std::memcpy(next, &body[at], 16);
        aes.Decrypt(next, &body[at]);

        for (int i = 0; i < 16; ++i)
          body[at + size_t(i)] ^= previous[i];

        std::memcpy(previous, next, 16);
      }
    }

    if ((kinds & 0xFFFF) == 0)
      return body;

    if ((kinds & 0xFFFF) != 1 || size < 8)
      return image;

    size_t from = 0;

    for (uint32_t i = 0; i < (size - 8) / 8; ++i)
    {
      const size_t bytes = be(format + 8 + i * 8), zeros = be(format + 12 + i * 8);

      if (from + bytes > body.size() || image.size() + bytes + zeros > (64u << 20))
        return {};

      image.insert(image.end(), body.begin() + std::ptrdiff_t(from), body.begin() + std::ptrdiff_t(from + bytes));
      image.resize(image.size() + zeros);
      from += bytes;
    }

    return image;
  }

  struct Shader
  {
    uint64_t hash;
    std::vector<uint8_t> container;
  };

  struct Result
  {
    pack::Entry entry{};
    std::vector<uint8_t> dxil;
  };

  // Work cache file: { magic, source hash, size } + DXIL
  struct WorkHeader
  {
    uint32_t magic;
    uint32_t size;
    uint64_t source_hash;
  };

  constexpr uint32_t kWorkMagic = 0x4B575353; // "SSWK"

  struct Options
  {
    fs::path out, dxc, work, kernels; // --kernels: compute kernels saved by phones (containers/kernels/*.hlsl) -> spirv_kernels.pack
    std::vector<fs::path> game, dump;
    bool no_compress = false;
    bool fast = false;  // SHADER PRECISION: FAST pack (-DSST_FAST_MATH)
    bool spirv = false; // SPIR-V (Vulkan) instead of DXIL
  };

  bool ParseArgs(int argc, char **argv, Options &o)
  {
    for (int i = 1; i < argc; ++i)
    {
      const std::string a = argv[i];

      if (a == "--no-compress")
      {
        o.no_compress = true;
        continue;
      }

      if (a == "--fast")
      {
        o.fast = true;
        continue;
      }

      if (a == "--spirv")
      {
        o.spirv = true;
        continue;
      }

      if (i + 1 >= argc)
        return false;

      const fs::path v(argv[++i]);

      if (a == "--out")
        o.out = v;
      else if (a == "--dxc")
        o.dxc = v;
      else if (a == "--work")
        o.work = v;
      else if (a == "--game")
        o.game.push_back(v);
      else if (a == "--dump")
        o.dump.push_back(v);
      else if (a == "--kernels")
        o.kernels = v;
      else
        return false;
    }

    return !o.out.empty() && !o.dxc.empty();
  }
}

int main(int argc, char **argv)
{
  Options opt;

  if (!ParseArgs(argc, argv, opt))
  {
    std::fprintf(stderr, "usage: sst_shader_bake --out <pack> --dxc <dir> [--fast] [--spirv] [--work <dir>] [--game <dir>]... [--dump <dir>]...\n       sst_shader_bake --spirv --kernels <dir of *.hlsl> --out <spirv_kernels.pack> --dxc <dir>\n");
    return 2;
  }

  const auto t0 = std::chrono::steady_clock::now();

#if defined(_WIN32)
  // DXC: dxcompiler.dll loads dxil.dll (the signer) by name later, so its folder goes on the DLL search path
  const fs::path dxc_path = opt.dxc / "dxcompiler.dll";
  SetDllDirectoryW(opt.dxc.wstring().c_str());
  HMODULE dxc = LoadLibraryExW(dxc_path.wstring().c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
  auto create = dxc ? reinterpret_cast<DxcCreateInstanceProc>(reinterpret_cast<void *>(GetProcAddress(dxc, "DxcCreateInstance"))) : nullptr;
#else
#if defined(__APPLE__)
  const fs::path dxc_path = opt.dxc / "libdxcompiler.dylib";
#else
  const fs::path dxc_path = opt.dxc / "libdxcompiler.so";
#endif
  void *dxc = dlopen(dxc_path.string().c_str(), RTLD_NOW | RTLD_LOCAL);
  auto create = dxc ? reinterpret_cast<DxcCreateInstanceProc>(dlsym(dxc, "DxcCreateInstance")) : nullptr;

  if (!opt.spirv)
  {
    std::fprintf(stderr, "sst_shader_bake: DXIL packs are built on Windows only (use --spirv)\n");
    return 1;
  }
#endif

  if (!create)
  {
    std::fprintf(stderr, "sst_shader_bake: can't load %s\n", dxc_path.string().c_str());
    return 1;
  }

  // Compute kernels saved by phones (no DXC there): each file is "// sst-kernel entry=<name>" + the exact source, named by the runtime's key (HlslKernels::Key). Compiled with the runtime's arguments
  if (!opt.kernels.empty())
  {
    Ref<IDxcCompiler3> compiler;

    if (FAILED(create(CLSID_DxcCompiler, __uuidof(IDxcCompiler3), compiler.put())))
    {
      std::fprintf(stderr, "sst_shader_bake: no DXC compiler\n");
      return 1;
    }

    std::vector<std::pair<uint64_t, std::vector<uint8_t>>> out;
    uint32_t failed = 0;
    std::error_code ec;

    for (const auto &f : fs::directory_iterator(opt.kernels, ec))
    {
      if (f.path().extension() != ".hlsl")
        continue;

      std::ifstream in(f.path(), std::ios::binary);
      std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
      const std::string tag = "// sst-kernel entry=";
      const size_t eol = text.find('\n');

      if (text.rfind(tag, 0) != 0 || eol == std::string::npos)
        continue;

      const std::string entry = text.substr(tag.size(), eol - tag.size());
      const std::string source = text.substr(eol + 1);
      const uint64_t key = std::strtoull(f.path().stem().string().c_str(), nullptr, 16);
      const std::wstring went(entry.begin(), entry.end());
      std::vector<LPCWSTR> args = {L"-E", went.c_str(), L"-HV", L"2021", L"-O3", L"-T", L"cs_6_2", L"-spirv", L"-fspv-target-env=vulkan1.2"};
      DxcBuffer buffer = {source.data(), source.size(), DXC_CP_UTF8};
      Ref<IDxcResult> result;
      HRESULT status = E_FAIL;
      Ref<IDxcBlob> object;

      if (SUCCEEDED(compiler->Compile(&buffer, args.data(), UINT32(args.size()), nullptr, __uuidof(IDxcResult), result.put())) && SUCCEEDED(result->GetStatus(&status)) && SUCCEEDED(status) && SUCCEEDED(result->GetOutput(DXC_OUT_OBJECT, __uuidof(IDxcBlob), object.put(), nullptr)) && object && object->GetBufferSize())
      {
        const auto *b = static_cast<const uint8_t *>(object->GetBufferPointer());
        out.emplace_back(key, std::vector<uint8_t>(b, b + object->GetBufferSize()));
      }
      else
      {
        ++failed;
        std::fprintf(stderr, "sst_shader_bake: kernel %s (%s) failed to compile\n", f.path().filename().string().c_str(), entry.c_str());
      }
    }

    std::sort(out.begin(), out.end(), [](const auto &a, const auto &b)
              { return a.first < b.first; });
    fs::create_directories(opt.out.parent_path(), ec);
    std::ofstream o(opt.out, std::ios::binary);
    const uint32_t count = uint32_t(out.size());
    o.write("SSTKRN01", 8);
    o.write(reinterpret_cast<const char *>(&count), 4);

    for (const auto &[key, code] : out)
    {
      const uint32_t bytes = uint32_t(code.size());
      o.write(reinterpret_cast<const char *>(&key), 8);
      o.write(reinterpret_cast<const char *>(&bytes), 4);
      o.write(reinterpret_cast<const char *>(code.data()), std::streamsize(bytes));
    }

    std::printf("sst_shader_bake: %u compute kernels (%u failed) -> %s\n", count, failed, opt.out.string().c_str());
    return o ? 0 : 1;
  }

  // Collect unique containers
  std::map<uint64_t, Shader> shaders;
  uint32_t files = 0, found = 0, memexport = 0;

  // Where each was found first: the game's ShaderCache, its models (RESOURCE.PAC), its program, or only among the saved ones
  enum Source
  {
    kCache,
    kModels,
    kProgram,
    kSaved
  };

  uint32_t fresh[4] = {};
  std::vector<uint64_t> only_saved;

  const auto add = [&](const uint8_t *c, uint32_t len, Source from)
  {
    ++found;

    if (pack::ReadBE32(c) & 0x10)
    { // memory-export vertex shader: run on the CPU, never translated
      ++memexport;
      return;
    }

    const uint64_t hash = XXH3_64bits(c, len);

    if (shaders.try_emplace(hash, Shader{hash, std::vector<uint8_t>(c, c + len)}).second)
    {
      ++fresh[from];

      if (from == kSaved)
        only_saved.push_back(hash);
    }
  };

  const auto scan = [&](const fs::path &root, bool game)
  {
    std::error_code ec;

    if (!fs::exists(root, ec))
    {
      std::fprintf(stderr, "sst_shader_bake: warning: %s doesn't exist\n", root.string().c_str());
      return;
    }

    std::vector<fs::path> caches, archives, programs;

    for (auto it = fs::recursive_directory_iterator(root, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec))
    {
      if (!it->is_regular_file(ec))
        continue;

      const std::string name = Lower(it->path().filename().string()), extension = Lower(it->path().extension().string());

      if (extension == ".bin" && (!game || name.find("code_cache") != std::string::npos))
        caches.push_back(it->path());
      else if (game && (extension == ".pac" || extension == ".cog"))
        archives.push_back(it->path());
      else if (game && name == "default.xex")
        programs.push_back(it->path());
    }

    for (const auto &p : caches)
    {
      const auto data = ReadFile(p);
      ++files;
      pack::ForEachContainer(data.data(), data.size(), [&](const uint8_t *c, uint32_t len)
                             { add(c, len, game ? kCache : kSaved); });
    }

    for (const auto &p : archives)
    {
      ++files;

      if (!ScanEmbedded(p, [&](const uint8_t *c, uint32_t len)
                        { add(c, len, kModels); }))
        std::fprintf(stderr, "sst_shader_bake: warning: %s could not be read to the end\n", p.string().c_str());
    }

    for (const auto &p : programs)
    {
      const auto image = LoadXex(p);
      size_t pos = 0;
      ++files;

      if (image.empty())
        std::fprintf(stderr, "sst_shader_bake: warning: %s is not a program this tool can open\n", p.string().c_str());
      else
        ForEachEmbedded(image.data(), image.size(), pos, true, [&](const uint8_t *c, uint32_t len)
                        { add(c, len, kProgram); });
    }

    if (game && archives.empty())
      std::fprintf(stderr, "sst_shader_bake: warning: no RESOURCE.PAC under %s: the models' shaders are missing\n", root.string().c_str());
  };

  for (const auto &g : opt.game)
    scan(g, true);

  for (const auto &d : opt.dump)
    scan(d, false);

  if (shaders.empty())
  {
    std::fprintf(stderr, "sst_shader_bake: no shader containers found (looked for *code_cache*.bin, RESOURCE.PAC and default.xex under the game folder)\n");
    return 1;
  }

  std::printf("sst_shader_bake: from the game's files: %u shaders in the ShaderCache, %u more in the models, %u more in the program; %u more saved while playing\n", fresh[kCache], fresh[kModels], fresh[kProgram], fresh[kSaved]);
  std::printf("sst_shader_bake: %zu unique shaders (%u containers in %u files, %u memory-export skipped)\n", shaders.size(), found, files, memexport);

  if (!opt.work.empty())
  {
    std::error_code ec;
    fs::create_directories(opt.work, ec);
    std::ofstream saved(opt.work / "only_saved_while_playing.txt");

    for (const uint64_t h : only_saved)
    {
      char line[24];
      std::snprintf(line, sizeof(line), "%016llX\n", (unsigned long long)h);
      saved << line;
    }
  }

  std::vector<const Shader *> list;
  list.reserve(shaders.size());

  for (const auto &[h, s] : shaders)
    list.push_back(&s);

  std::mutex mutex;
  std::vector<Result> results;
  std::atomic<size_t> next{0};
  std::atomic<uint32_t> compiled{0}, reused{0}, failed{0}, unsigned_dxil{0}, done{0}, slimmed{0};
  std::atomic<uint64_t> slim_steps{0};

  auto work = [&]
  {
    Ref<IDxcCompiler3> compiler;

    if (FAILED(create(CLSID_DxcCompiler, __uuidof(IDxcCompiler3), compiler.put())))
      return;

    for (size_t i; (i = next.fetch_add(1)) < list.size();)
    {
      const Shader &s = *list[i];
      std::vector<Result> local;
      const auto tr = sst::xenos::Translate(s.container.data());

      if (!tr.ok)
      {
        // Recorded so the runtime doesn't retry: same translator, same result
        Result r;
        r.entry = {s.hash, 0, tr.spec_constants_mask, 0, 0};
        local.push_back(std::move(r));
        ++failed;
        std::fprintf(stderr, "sst_shader_bake: %016llX: translation failed: %s\n", (unsigned long long)s.hash, tr.error.c_str());
      }
      else
      {
        // SPIR-V: one module (variant 0), the variants are specialization constants
        const uint32_t bits = opt.spirv ? 0 : tr.spec_constants_mask & pack::RuntimeSpecBits(tr.pixel_shader);

        // Every subset of `bits`, 0 included
        for (uint32_t spec = bits;; spec = (spec - 1) & bits)
        {
          Result r;
          r.entry = {s.hash, spec, tr.spec_constants_mask, 0, 0};
          const std::string source = opt.spirv ? tr.hlsl : tr.hlsl + sst::xenos::SpecConstantsDefinition(spec);
          const wchar_t *profile = tr.pixel_shader ? L"ps_6_0" : L"vs_6_0";
          // Same arguments as the runtime shader cache
          std::vector<const wchar_t *> args = {L"-T", profile};

          if (opt.spirv)
          {
            args.insert(args.end(), std::begin(pack::kDxcSpirvArgs), std::end(pack::kDxcSpirvArgs));

            if (!tr.pixel_shader)
              args.push_back(pack::kDxcSpirvVsArg);
          }
          else
          {
            args.insert(args.end(), std::begin(pack::kDxcArgs), std::end(pack::kDxcArgs));
          }

          if (opt.fast)
            args.push_back(pack::kFastMathArg);

          uint64_t source_hash = XXH3_64bits(source.data(), source.size());

          for (const wchar_t *a : args)
            source_hash = XXH3_64bits_withSeed(a, std::wcslen(a) * sizeof(wchar_t), source_hash);

          char name[48];
          std::snprintf(name, sizeof(name), "%016llX_%u.%s", (unsigned long long)s.hash, spec, opt.spirv ? "spv" : "dxil");
          const fs::path cached = opt.work.empty() ? fs::path() : opt.work / name;

          // Work cache
          if (!cached.empty())
          {
            const auto data = ReadFile(cached);
            WorkHeader h{};

            if (data.size() > sizeof(h))
            {
              std::memcpy(&h, data.data(), sizeof(h));

              if (h.magic == kWorkMagic && h.source_hash == source_hash && h.size == data.size() - sizeof(h) && (opt.spirv || IsSigned(data.data() + sizeof(h), h.size)))
              {
                r.dxil.assign(data.begin() + sizeof(h), data.end());
                ++reused;
              }
            }
          }

          if (r.dxil.empty())
          {
            DxcBuffer buffer = {source.data(), source.size(), DXC_CP_UTF8};
            Ref<IDxcResult> result;
            HRESULT status = E_FAIL;
            Ref<IDxcBlob> object;

            if (SUCCEEDED(compiler->Compile(&buffer, const_cast<LPCWSTR *>(args.data()), UINT32(args.size()), nullptr, __uuidof(IDxcResult), result.put())) && SUCCEEDED(result->GetStatus(&status)) && SUCCEEDED(status) && SUCCEEDED(result->GetOutput(DXC_OUT_OBJECT, __uuidof(IDxcBlob), object.put(), nullptr)) && object && object->GetBufferSize())
            {
              const auto *b = static_cast<const uint8_t *>(object->GetBufferPointer());
              r.dxil.assign(b, b + object->GetBufferSize());
              ++compiled;

              if (!opt.spirv && !IsSigned(r.dxil.data(), r.dxil.size()))
                ++unsigned_dxil;
              else if (!cached.empty())
              {
                const WorkHeader h = {kWorkMagic, uint32_t(r.dxil.size()), source_hash};
                auto tmp = cached;
                tmp += ".tmp";
                {
                  std::ofstream out(tmp, std::ios::binary);
                  out.write(reinterpret_cast<const char *>(&h), sizeof(h));
                  out.write(reinterpret_cast<const char *>(r.dxil.data()), std::streamsize(r.dxil.size()));
                }
                std::error_code ec;
                fs::rename(tmp, cached, ec);
              }
            }
            else
            {
              ++failed;
              std::string errors;
              Ref<IDxcBlobUtf8> err;

              if (result && SUCCEEDED(result->GetOutput(DXC_OUT_ERRORS, __uuidof(IDxcBlobUtf8), err.put(), nullptr)) && err && err->GetStringLength())
                errors.assign(err->GetStringPointer(), std::min<size_t>(err->GetStringLength(), 400));

              std::fprintf(stderr, "sst_shader_bake: %016llX variant %u: DXC failed: %s\n", (unsigned long long)s.hash, spec, errors.c_str());
            }
          }

          // (after the work cache, which keeps DXC's own output)
          if (sst::slim::Stats t; opt.spirv && opt.fast && !r.dxil.empty() && sst::slim::Slim(r.dxil, &t))
          {
            ++slimmed;
            slim_steps += t.total();
          }

          local.push_back(std::move(r));

          if (spec == 0)
            break;
        }
      }

      std::lock_guard lock(mutex);

      for (auto &r : local)
        results.push_back(std::move(r));

      if (const uint32_t n = ++done; n % 250 == 0)
        std::printf("sst_shader_bake: %u / %zu shaders\n", n, list.size());
    }
  };

  const unsigned threads = std::max(1u, std::thread::hardware_concurrency());
  std::vector<std::thread> pool;

  for (unsigned i = 0; i < threads; ++i)
    pool.emplace_back(work);

  for (auto &t : pool)
    t.join();

  if (done.load() != list.size())
  {
    std::fprintf(stderr, "sst_shader_bake: couldn't create the DXC compiler\n");
    return 1;
  }

  if (unsigned_dxil)
  {
    std::fprintf(stderr, "sst_shader_bake: %u shaders came out unsigned: dxil.dll must sit next to dxcompiler.dll in %s. D3D12 rejects unsigned DXIL, so no pack was written.\n", unsigned_dxil.load(), opt.dxc.string().c_str());
    return 1;
  }

  // Write the pack
  std::sort(results.begin(), results.end(), [](const Result &a, const Result &b)
            { return pack::EntryLess(a.entry, b.entry); });

  size_t offset = sizeof(pack::Header) + results.size() * sizeof(pack::Entry);
  size_t dxil_bytes = 0;

  for (auto &r : results)
  {
    offset = (offset + 15) & ~size_t(15);
    r.entry.offset = uint32_t(offset);
    r.entry.size = uint32_t(r.dxil.size());
    offset += r.dxil.size();
    dxil_bytes += r.dxil.size();
  }

  if (offset > 0xFFFFFFFFull)
  {
    std::fprintf(stderr, "sst_shader_bake: pack too large\n");
    return 1;
  }

  // The pack in memory, then compressed for the exe (DXIL shrinks a lot; the runtime unpacks it once at startup)
  std::vector<uint8_t> raw(offset, 0);
  {
    const pack::Header h = {pack::kMagic, pack::kFormat, pack::CacheVersion(opt.fast, opt.spirv), uint32_t(results.size())};
    std::memcpy(raw.data(), &h, sizeof(h));
    size_t pos = sizeof(h);

    for (const auto &r : results)
    {
      std::memcpy(raw.data() + pos, &r.entry, sizeof(r.entry));
      pos += sizeof(r.entry);
    }

    for (const auto &r : results)
      std::memcpy(raw.data() + r.entry.offset, r.dxil.data(), r.dxil.size());
  }

  std::vector<uint8_t> file;

  if (!opt.no_compress && opt.spirv)
  {
    file = pack::CompressPlanar(raw);

    if (file.size() >= raw.size())
      file.clear();
  }

#if defined(_WIN32)
  COMPRESSOR_HANDLE compressor = nullptr;

  if (!opt.no_compress && !opt.spirv && CreateCompressor(pack::kAlgorithmXpressHuff, nullptr, &compressor))
  {
    SIZE_T needed = 0;
    Compress(compressor, raw.data(), raw.size(), nullptr, 0, &needed); // asks for the output size

    if (needed)
    {
      file.resize(sizeof(pack::CompressedHeader) + needed);
      SIZE_T written = 0;

      if (Compress(compressor, raw.data(), raw.size(), file.data() + sizeof(pack::CompressedHeader), needed, &written) && written < raw.size())
      {
        const pack::CompressedHeader ch = {pack::kCompressedMagic, pack::kAlgorithmXpressHuff, raw.size()};
        std::memcpy(file.data(), &ch, sizeof(ch));
        file.resize(sizeof(ch) + written);
      }
      else
      {
        file.clear();
      }
    }

    CloseCompressor(compressor);
  }
#endif

  if (file.empty())
  {
    if (!opt.no_compress)
      std::fprintf(stderr, "sst_shader_bake: warning: compression failed, embedding the pack uncompressed\n");

    file = std::move(raw);
  }

  std::error_code ec;
  fs::create_directories(opt.out.parent_path(), ec);
  auto tmp = opt.out;
  tmp += ".tmp";
  {
    std::ofstream out(tmp, std::ios::binary);
    out.write(reinterpret_cast<const char *>(file.data()), std::streamsize(file.size()));

    if (!out)
    {
      std::fprintf(stderr, "sst_shader_bake: can't write %s\n", tmp.string().c_str());
      return 1;
    }
  }

  fs::remove(opt.out, ec);
  fs::rename(tmp, opt.out, ec);

  if (ec)
  {
    std::fprintf(stderr, "sst_shader_bake: can't write %s: %s\n", opt.out.string().c_str(), ec.message().c_str());
    return 1;
  }

  const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  std::printf("sst_shader_bake: %zu variants of %zu shaders (%u compiled, %u reused, %u failed), %.1f MB of %s, %.1f MB packed -> %s in %.1f s\n", results.size(), list.size(), compiled.load(), reused.load(), failed.load(), double(dxil_bytes) / (1 << 20), opt.spirv ? "SPIR-V" : "DXIL", double(file.size()) / (1 << 20), opt.out.string().c_str(), s);

  if (opt.spirv && opt.fast)
    std::printf("sst_shader_bake: lighting maths shortened in %u of them (%llu places)\n", slimmed.load(), (unsigned long long)slim_steps.load());

  return 0;
}
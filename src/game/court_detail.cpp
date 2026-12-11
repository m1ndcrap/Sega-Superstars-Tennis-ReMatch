// Court detail (Settings > VIDEO): lower levels use PS2 crowd amounts and omit extra moving objects.
// MEDIUM and VERY LOW adjust LOW's crowds using court_detail_table.inc.
// On court load, replace cameo locators during .cog relocation and filter objects through natives 0:1 and 0:2.

#include "game/court_data.h"
#include "menu/guest.h"

#include "platform/cvars.h"
#include <rex/logging/log_category.h>
#include <rex/ppc/context.h>
#include <rex/ppc/recompiled_code.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include <format>

SST_CVAR(int32_t, court_detail, 0, "Court detail: 0 high (the Xbox 360's courts), 1 low (as the PS2 version: fewer crowd members and moving background objects; its doubles / ball game courts mostly without a crowd), 2 medium (low, with the singles court's crowd in its doubles / ball game courts too), 3 very low (low, no crowd on any court); from the next court; VIDEO page");

extern "C" void __imp__sub_82129060(PPCContext &__restrict, uint8_t *);
extern "C" void __imp__sub_82128340(PPCContext &__restrict, uint8_t *);
extern "C" void __imp__sub_82286C30(PPCContext &__restrict, uint8_t *);
extern "C" void __imp__sub_82127FA8(PPCContext &__restrict, uint8_t *);
extern "C" void __imp__sub_82286788(PPCContext &__restrict, uint8_t *);

namespace
{
  using sst::menu::GuestPtr;
  using sst::menu::Load32;
  using sst::menu::Store32;

  struct Locator
  {
    const char *name;
    uint32_t hash; // lookup2(name)
    float p[3], r[4], s[3];
  };

  struct LocatorModel
  {
    uint32_t model;                // Locator model name hash (lookup2)
    std::vector<Locator> locators; // PS2 locators
  };

  struct Court
  {
    const char *folder;
    std::vector<LocatorModel> locator_models;
    std::vector<uint32_t> models;
    size_t cameos() const
    {
      size_t n = 0;

      for (const LocatorModel &m : locator_models)
        n += m.locators.size();

      return n;
    }
  };

  const std::vector<Court> &Table()
  {
    static const std::vector<Court> table = []
    {
      std::vector<Court> t;
#define COURT_BEGIN(folder) t.push_back({folder, {}, {}});
#define COURT_LOCATORS(model, count) t.back().locator_models.push_back({model, {}});
#define COURT_LOC(name, hash, px, py, pz, rx, ry, rz, rw, sx, sy, sz) t.back().locator_models.back().locators.push_back({name, hash, {px, py, pz}, {rx, ry, rz, rw}, {sx, sy, sz}});
#define COURT_MODEL(model) t.back().models.push_back(model);
#define COURT_END()
#include "game/court_detail_table.inc"
#undef COURT_BEGIN
#undef COURT_LOCATORS
#undef COURT_LOC
#undef COURT_MODEL
#undef COURT_END
      return t;
    }();
    return table;
  }

  // Current court index (-1: unknown or none)
  std::atomic<int> g_court{-1};
  std::atomic<bool> g_outrun{false};        // OutRun (PalmBeach); special shadow handling
  std::atomic<bool> g_afterburner{false};   // After Burner court
  std::atomic<bool> g_trees_skinned{false}; // Skinned trees in PalmBeach or AdvancedArena
  std::atomic<uint32_t> g_logged{0};
  std::atomic<uint32_t> g_models_dropped{0};

  // Detail levels: 0 HIGH, 1 LOW, 2 MEDIUM, 3 VERY LOW
  int Level() { return std::clamp(sst::cvars::court_detail.Get(), 0, 3); }
  bool Low() { return Level() >= 1; }

  const char *LevelName()
  {
    static constexpr const char *kNames[4] = {"HIGH", "LOW", "MEDIUM", "VERY LOW"};
    return kNames[Level()];
  }

  bool EqualNoCase(std::string_view a, std::string_view b);

  // Singles folder name length for doubles/minigame variants (0: not a variant)
  size_t VariantCut(std::string_view folder)
  {
    const size_t cut = folder.rfind('_');
    return cut != std::string_view::npos && (EqualNoCase(folder.substr(cut), "_DOUBLES") || EqualNoCase(folder.substr(cut), "_MINIGAME")) ? cut : 0;
  }

  // LOW: no crowds on doubles/minigame courts
  const std::vector<Court> &LowTable()
  {
    static const std::vector<Court> table = []
    {
      std::vector<Court> t = Table();

      for (Court &c : t)
        if (VariantCut(c.folder))
          for (LocatorModel &lm : c.locator_models)
            lm.locators.clear();

      return t;
    }();
    return table;
  }

  // MEDIUM: use singles PS2 crowds on doubles/minigame courts
  const std::vector<Court> &MediumTable()
  {
    static const std::vector<Court> table = []
    {
      std::vector<Court> t = Table();

      for (Court &c : t)
      {
        const std::string_view folder(c.folder);
        const size_t cut = VariantCut(folder);

        if (!cut)
          continue;

        for (const Court &singles : Table())
        {
          if (!EqualNoCase(singles.folder, folder.substr(0, cut)))
            continue;

          for (LocatorModel &lm : c.locator_models)
            for (const LocatorModel &from : singles.locator_models)
              if (from.model == lm.model && from.locators.size() > lm.locators.size())
                lm.locators = from.locators;
        }
      }

      return t;
    }();
    return table;
  }

  // VERY LOW: no crowds
  const std::vector<Court> &VeryLowTable()
  {
    static const std::vector<Court> table = []
    {
      std::vector<Court> t = Table();

      for (Court &c : t)
        for (LocatorModel &lm : c.locator_models)
          lm.locators.clear();

      return t;
    }();
    return table;
  }

  // Court at current detail level (nullptr for HIGH or no court)
  const Court *CourtAt(int i)
  {
    if (i < 0 || !Low())
      return nullptr;

    const int level = Level();
    return &(level == 2 ? MediumTable() : level == 3 ? VeryLowTable()
                                                     : LowTable())[size_t(i)];
  }

  const Court *Current() { return CourtAt(g_court.load(std::memory_order_relaxed)); }

  bool EqualNoCase(std::string_view a, std::string_view b)
  {
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y)
                                              { return std::tolower(uint8_t(x)) == std::tolower(uint8_t(y)); });
  }

  bool DropsModel(const Court &c, uint32_t hash) { return std::find(c.models.begin(), c.models.end(), hash) != c.models.end(); }

  // Extract the stadium folder, ignoring case and slash direction
  void NoteStadiumPath(uint8_t *base, uint32_t path)
  {
    if (!path)
      return;

    std::string s;

    for (uint32_t i = 0; i < 260; ++i)
    {
      const char ch = char(*GuestPtr(base, path + i));

      if (!ch)
        break;

      s += ch == '/' ? '\\' : char(std::tolower(uint8_t(ch)));
    }

    const size_t at = s.find("stadium\\");

    if (at == std::string::npos || (at && s[at - 1] != '\\' && s[at - 1] != ':'))
      return;

    const size_t begin = at + 8, end = s.find('\\', begin);

    if (end == std::string::npos)
      return;

    const std::string_view folder(s.data() + begin, end - begin);
    g_outrun.store(folder.starts_with("palmbeach")); // Folder is lowercase
    g_afterburner.store(folder.starts_with("afterburner"));
    g_trees_skinned.store(folder.starts_with("palmbeach") || folder.starts_with("advancedarena"));
    int found = -1;

    for (size_t i = 0; i < Table().size(); ++i)
    {
      if (EqualNoCase(folder, Table()[i].folder))
        found = int(i);
    }

    // Log missing PS2 court data once (tools/court_lod_survey.py)
    if (found < 0)
    {
      static std::mutex m;
      static std::vector<std::string> seen;
      std::lock_guard lock(m);

      if (std::find(seen.begin(), seen.end(), std::string(folder)) == seen.end() && seen.size() < 64)
      {
        seen.emplace_back(folder);
        REXLOG_INFO("[sst-court] stadium folder {}: no court detail data for it (detail {} not applied)", folder, LevelName());
      }
    }

    if (g_court.exchange(found) != found && found >= 0 && g_logged.fetch_add(1) < 40)
    {
      const Court &c = Low() ? *CourtAt(found) : Table()[size_t(found)];
      REXLOG_INFO("[sst-court] court {}: detail {}{}", c.folder, LevelName(), Low() ? std::format(" (as the PS2{}: {} cameos, {} objects left out)", Level() == 2 ? ", the singles court's crowd" : Level() == 3       ? ", no crowd"
                                                                                                                                                                                                : VariantCut(c.folder) ? ", no crowd on a doubles / ball game court"
                                                                                                                                                                                                                       : "",
                                                                                                  c.cameos(), c.models.size())
                                                                                    : std::string());
    }
  }

  // Scratch group entry excluding dropped models
  uint32_t g_scratch = 0;
  constexpr uint32_t kScratchHashes = 4096;
}

// Track file sizes by path
namespace
{
  // Match the court's .gog size to its next allocation
  std::atomic<uint32_t> g_gog_pending{0};
  std::atomic<uint64_t> g_court_data{0};  // Physical start << 32 | size
  std::atomic<uint32_t> g_court_loads{0}; // Court GPU data load count

  // Normalized .gog path, or empty for other files
  std::string GogPath(uint8_t *base, uint32_t path)
  {
    if (!path)
      return {};

    std::string s;

    for (uint32_t i = 0; i < 260; ++i)
    {
      const char ch = char(*GuestPtr(base, path + i));

      if (!ch)
        break;

      s += ch == '/' ? '\\' : char(std::tolower(uint8_t(ch)));
    }

    return s.size() > 4 && s.compare(s.size() - 4, 4, ".gog") == 0 ? s : std::string();
  }

  // Track .gog allocations for per-file draw counts
  struct GpuFile
  {
    std::string name; // Path without "resource\\" prefix or ".gog" suffix
    uint32_t phys = 0, size = 0;
  };

  std::mutex g_files_mutex;
  std::vector<GpuFile> g_files;
  std::string g_file_pending;
  std::atomic<uint32_t> g_file_pending_size{0};
  std::atomic<uint32_t> g_file_loads{0};

  void NoteGpuFileSize(std::string path, uint32_t size)
  {
    if (const size_t r = path.find("resource\\"); r != std::string::npos)
      path.erase(0, r + 9);

    while (!path.empty() && path[0] == '\\')
      path.erase(0, 1);

    path.resize(path.size() - 4);
    std::lock_guard lock(g_files_mutex);
    g_file_pending = std::move(path);
    g_file_pending_size.store(size);
  }

  void NoteGpuFileAllocation(uint32_t size, uint32_t addr)
  {
    // Lock only when a matching file allocation is pending
    if (const uint32_t w = g_file_pending_size.load(std::memory_order_relaxed); !w || !addr || size < w || size > w + (1u << 20))
      return;

    std::lock_guard lock(g_files_mutex);
    const uint32_t want = g_file_pending_size.load(std::memory_order_relaxed);

    if (!want || size < want || size > want + (1u << 20))
      return;

    const uint32_t phys = addr & 0x1FFFFFFFu;
    std::erase_if(g_files, [&](const GpuFile &f)
                  { return f.phys < phys + size && phys < f.phys + f.size; });

    if (g_files.size() >= 64)
      g_files.erase(g_files.begin());

    g_files.push_back({std::move(g_file_pending), phys, size});
    g_file_pending.clear();
    g_file_pending_size.store(0);
    g_file_loads.fetch_add(1, std::memory_order_relaxed);

    if (static int s_logged = 0; s_logged++ < 200)
      REXLOG_INFO("[sst-court] GPU data {}: {:.2f} MB at physical {:08X}", g_files.back().name, double(size) / (1 << 20), phys);
  }
}

void sst::court::NoteGogSize(uint32_t size)
{
  g_gog_pending.store(size);
}

uint32_t sst::court::GpuFileLoads()
{
  return g_file_loads.load(std::memory_order_relaxed);
}

std::string sst::court::GpuFileAt(uint32_t phys, bool *page_uniform)
{
  std::lock_guard lock(g_files_mutex);
  const uint32_t page = phys & ~0xFFFFu, page_end = page + 0x10000u;

  for (const GpuFile &f : g_files)
  {
    if (phys >= f.phys && phys - f.phys < f.size)
    {
      // Check if the entire 64 KB page belongs to this file
      if (page_uniform)
        *page_uniform = page >= f.phys && uint64_t(page_end) <= uint64_t(f.phys) + f.size;

      return f.name;
    }
  }

  if (page_uniform)
  {
    *page_uniform = true;

    for (const GpuFile &f : g_files)
    {
      if (f.phys < page_end && page < uint64_t(f.phys) + f.size)
        *page_uniform = false;
    }
  }

  return {};
}

// Remove file data when its block is freed
void sst::court::NoteGpuBlockFreed(uint32_t phys)
{
  std::lock_guard lock(g_files_mutex);

  if (std::erase_if(g_files, [&](const GpuFile &f)
                    { return f.phys == phys; }))
    g_file_loads.fetch_add(1, std::memory_order_relaxed);
}

void sst::court::NoteAllocation(uint32_t size, uint32_t addr)
{
  NoteGpuFileAllocation(size, addr);
  const uint32_t want = g_gog_pending.load(std::memory_order_relaxed);

  if (!want || !addr || size < want || size > want + (1u << 20))
    return;

  uint32_t expected = want;

  if (!g_gog_pending.compare_exchange_strong(expected, 0))
    return;

  const uint32_t phys = addr & 0x1FFFFFFFu;
  g_court_data.store(uint64_t(phys) << 32 | size);
  g_court_loads.fetch_add(1, std::memory_order_relaxed);
  REXLOG_INFO("[sst-court] the court's GPU data: {:.1f} MB at {:08X} (physical {:08X})", double(size) / (1 << 20), addr, phys);
}

bool sst::court::InCourtData(uint32_t phys)
{
  const uint64_t r = g_court_data.load(std::memory_order_relaxed);
  const uint32_t start = uint32_t(r >> 32), size = uint32_t(r);
  return size && phys >= start && phys - start < size;
}

uint32_t sst::court::CourtLoads()
{
  return g_court_loads.load(std::memory_order_relaxed);
}

bool sst::court::IsOutRun()
{
  return g_outrun.load(std::memory_order_relaxed);
}

bool sst::court::IsAfterburner()
{
  return g_afterburner.load(std::memory_order_relaxed);
}

bool sst::court::SkinnedScenery()
{
  return g_trees_skinned.load(std::memory_order_relaxed);
}

bool sst::court::HaveCourtData()
{
  return uint32_t(g_court_data.load(std::memory_order_relaxed)) != 0;
}

extern "C" REX_FUNC(sub_82129060)
{
  const uint32_t path = ctx.r4.u32;
  NoteStadiumPath(base, path);
  std::string gog_path = GogPath(base, path);
  const bool gog = gog_path.find("stadium\\") != std::string::npos;
  __imp__sub_82129060(ctx, base);

  // Return value is the file size
  if (gog && ctx.r3.u32)
    sst::court::NoteGogSize(ctx.r3.u32);

  if (!gog_path.empty() && ctx.r3.u32)
    NoteGpuFileSize(std::move(gog_path), ctx.r3.u32);
}

// Native 0:1 (return address 0x82286920): filter dropped models from group lookup
extern "C" REX_FUNC(sub_82128340)
{
  const uint32_t lr = uint32_t(ctx.lr);
  __imp__sub_82128340(ctx, base);
  const uint32_t entry = ctx.r3.u32;
  const Court *c = lr == 0x82286920u && entry ? Current() : nullptr;

  if (!c || c->models.empty())
    return;

  const uint32_t count = Load32(base, entry + 4), list = Load32(base, entry + 8);
  uint32_t kept = 0, dropped = 0;

  for (uint32_t i = 0; i < count; ++i)
    dropped += DropsModel(*c, Load32(base, list + 4 * i)) ? 1 : 0;

  if (!dropped || count > kScratchHashes)
    return;

  if (!g_scratch)
    g_scratch = sst::menu::GuestAlloc(12 + 4 * kScratchHashes);

  if (!g_scratch)
    return;

  for (uint32_t i = 0; i < count; ++i)
  {
    const uint32_t h = Load32(base, list + 4 * i);

    if (!DropsModel(*c, h))
      Store32(base, g_scratch + 12 + 4 * kept++, h);
  }

  Store32(base, g_scratch, Load32(base, entry));
  Store32(base, g_scratch + 4, kept);
  Store32(base, g_scratch + 8, g_scratch + 12);
  g_models_dropped.fetch_add(dropped);
  ctx.r3.u64 = g_scratch;
}

// Native 0:2: return nil for dropped models
extern "C" REX_FUNC(sub_82286C30)
{
  if (const Court *c = Current(); c && !c->models.empty() && DropsModel(*c, Load32(base, ctx.r5.u32 + 4)))
  {
    Store32(base, ctx.r3.u32, 0);
    Store32(base, ctx.r3.u32 + 4, 0);
    return;
  }

  __imp__sub_82286C30(ctx, base);
}

// Apply PS2 cameo hashes/transforms before .cog relocation and name pointers afterward
extern "C" REX_FUNC(sub_82127FA8)
{
  const uint32_t cog = ctx.r3.u32;
  const Court *c = Current();

  if (!c || c->locator_models.empty() || !cog)
  {
    __imp__sub_82127FA8(ctx, base);
    return;
  }

  const auto store_f = [&](uint32_t at, float v)
  {
    uint32_t u;
    std::memcpy(&u, &v, 4);
    Store32(base, at, u);
  };

  // Resolve .cog-relative offsets before relocation
  const auto at = [&](uint32_t v)
  { return v && v < cog ? v + cog : v; };
  std::vector<std::pair<uint32_t, const char *>> names; // Node and name (empty: blanked)
  const uint32_t count = Load32(base, cog), list = at(Load32(base, cog + 4));
  uint32_t models = 0;

  for (uint32_t i = 0; i < count && i < 65536; ++i)
  {
    const uint32_t m = at(Load32(base, list + 4 * i));
    const uint32_t hash = Load32(base, m + 0x18);
    const LocatorModel *lm = nullptr;

    for (const LocatorModel &k : c->locator_models)
    {
      if (k.model == hash)
        lm = &k;
    }

    if (!lm)
      continue;

    ++models;
    const uint32_t nodes = Load32(base, m + 0x1C), node_list = at(Load32(base, m + 0x20));
    const uint32_t pos = at(Load32(base, m + 0x24)), rot = at(Load32(base, m + 0x28)), scl = at(Load32(base, m + 0x2C));
    size_t next = 0;

    // Skip the root node; cameo nodes are children
    for (uint32_t k = 1; k < nodes && k < 4096; ++k)
    {
      const uint32_t node = at(Load32(base, node_list + 4 * k));

      if (next < lm->locators.size())
      {
        const Locator &l = lm->locators[next++];
        Store32(base, node + 0x0C, l.hash);

        for (int a = 0; a < 3; ++a)
        {
          store_f(pos + 16 * k + 4 * a, l.p[a]);
          store_f(scl + 16 * k + 4 * a, l.s[a]);
        }

        for (int a = 0; a < 4; ++a)
          store_f(rot + 16 * k + 4 * a, l.r[a]);

        names.push_back({node, l.name});
      }
      else
      {
        Store32(base, node + 0x0C, 0x10601BECu); // lookup2("")
        names.push_back({node, ""});
      }
    }
  }

  __imp__sub_82127FA8(ctx, base);

  // Reuse the guest name pool for each court
  static uint32_t pool = 0;
  constexpr uint32_t kPool = 16 << 10;

  if (!pool)
    pool = sst::menu::GuestAlloc(kPool);

  if (!pool)
    return;

  uint32_t used = 0, given = 0, blanked = 0;

  for (const auto &[node, name] : names)
  {
    const uint32_t n = uint32_t(std::strlen(name)) + 1;

    if (used + n > kPool)
      break;

    std::memcpy(GuestPtr(base, pool + used), name, n);
    Store32(base, node + 0x14, pool + used);
    used += n;
    (*name ? given : blanked) += 1;
  }

  // Log only forests containing the court's locator models
  if (models)
    REXLOG_INFO("[sst-court] court {}: {} locator models given the PS2's crowd ({} cameo locators, {} of the 360's nodes blanked; detail {})", c->folder, models, given, blanked, LevelName());
}

// Native 0:15: guard against nil objects removed by court detail
extern "C" REX_FUNC(sub_82286788)
{
  if (!Load32(base, ctx.r5.u32))
  {
    Store32(base, ctx.r3.u32, 0);
    Store32(base, ctx.r3.u32 + 4, 2);
    return;
  }

  __imp__sub_82286788(ctx, base);
}
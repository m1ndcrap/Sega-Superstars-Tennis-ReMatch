// SumoTool scene loading and patching (.DAT layouts and .REL relocations):
//   - PauseMenu: VIDEO row and scrollbar (pause_patch.cpp)
//   - SSTMainMenu: QUIT row, list arrows and achievements
//   - MsgBox: achievement popup
//   - Ultrawide layouts (scene_widen.cpp) and HUD edge anchoring (hud_anchor.cpp)
//
// Allocate extra room during reads (sub_82594618 / sub_825946B0); patch after both files load (sub_82595158).

#include "menu/scene_files_internal.h"
#include "menu/achievements.h"
#include "menu/be_bytes.h"
#include "menu/port_text.h"
#include "menu/guest.h"
#include "menu/hud_anchor.h"
#include "menu/main_menu_quit.h"
#include "menu/menu_internal.h"
#include "menu/pause_patch.h"
#include "menu/scene_format.h"
#include "menu/scene_patches.h"
#include "menu/video_settings.h"
#include "input/touch_controls.h"

#include "platform/cvars.h"
#include <rex/logging/log_category.h>
#include <rex/ppc/recompiled_code.h>

#include <algorithm>
#include <bit>
#include <atomic>
#include <cstring>
#include <functional>
#include <map>
#include <optional>
#include <unordered_map>

SST_CVAR(bool, main_menu_movie_right, false, "Phones: the main menu's movie moved right to the screen's right edge, unscaled (instead of sst_main_menu_movie_fill)");
SST_CVAR(double, puyo_meter_scale, 0.765, "Phones: Puyo Pop Fever ball game's fever meter (the column of orbs at the right) this size, toward the top right corner (1 = the game's; 0.6-1)");
SST_CVAR(double, puyo_meter_dy, 0.07, "Phones: Puyo Pop Fever ball game's fever meter moved this far down (frame heights), clear of the pause button");
SST_CVAR(double, name_entry_scale, 1.0, "Phones: the name entry keyboard (new records) this much bigger (1 = the game's size; at most 1.4)");
SST_CVAR(double, main_menu_swoosh_sy, 1.03, "Phones: the main menu's swoosh this much taller, about its top (1 = the game's; at most 1.1), so its band reaches the screen's bottom");
SST_CVAR(double, main_menu_swoosh_dx, 0.0, "Phones: the main menu's swoosh this much further right (layout widths; 0 = the game's place, at most 0.05)");
SST_CVAR(double, main_menu_spacing, 1.10, "Phones: the main menu's rows this much further apart (1 = the game's spacing; at most 1.25)");
SST_CVAR(bool, pause_zoom, true, "Phones: the pause menu (its rows, VIDEO / CONTROLS pages and YES / NO boxes) scaled up (sst_pause_zoom_scale)");
SST_CVAR(double, pause_zoom_scale, 1.25, "Phones: how much bigger the pause menu is, about its centre (1 = the game's size; at most 2.2)");
SST_CVAR(double, main_menu_zoom, 1.21, "Phones: the main menu's labels this much bigger (1 = the game's size; at most 1.4)");
SST_CVAR(bool, hud_anchor, true, "Ultrawide: move in-match HUD elements to the screen edges (and off-screen ones further out). false: the HUD stays in the 16:9 box (for comparing)");
SST_CVAR(bool, vs_spread, true, "Ultrawide: the VS (loading) and character select screens' characters and player labels spread across the screen as at 16:9, instead of staying in the middle 16:9 area");

extern "C" void __imp__sub_82594618(PPCContext &__restrict, uint8_t *);
extern "C" void __imp__sub_825946B0(PPCContext &__restrict, uint8_t *);
extern "C" void __imp__sub_82595158(PPCContext &__restrict, uint8_t *);
extern "C" void __imp__sub_82580E98(PPCContext &__restrict, uint8_t *);
extern "C" void sub_82594820(PPCContext &__restrict, uint8_t *); // file size (path)
extern "C" void sub_82122480(PPCContext &__restrict, uint8_t *); // allocate (size, align)
extern "C" void sub_82128A90(PPCContext &__restrict, uint8_t *); // Async read (fs, path, buffer, 0) -> request handle
extern "C" void sub_821289D8(PPCContext &__restrict, uint8_t *); // read file (fs, path, buffer)

namespace sst::menu::results
{
  float MenuScale()
  {
    return video::kPhone ? 1.25f : 1.0f;
  }
}

namespace sst::menu::listrows
{
  float MsgBoxRowScale(int count)
  {
    return video::kPhone && count >= 1 && count <= 2 ? 1.4f : 1.0f; // Two rows: height 0.075, top 0.478; clears four lines of text
  }

  float MsgBoxRowTop(int count, int i)
  {
    const float k = MsgBoxRowScale(count), bottom = kMsgBoxRow0 + float(count - 1) * kMsgBoxPitch + kMsgBoxRowH;
    return bottom - (bottom - (kMsgBoxRow0 + float(i) * kMsgBoxPitch)) * k;
  }

  // Scale mission and ball game tiles to leave ~2 px gaps.
  float MissionRowScale() { return video::kPhone ? 0.081f / 0.061f : 1.0f; }
  float BallRowScale() { return video::kPhone ? 1.18f : 1.0f; }
}

namespace sst::menu::balltimer
{
  std::vector<KeyY> g_keys; // Game thread writes on bghuds.dat load; touch_menus UI hook reads

  const std::vector<KeyY> &Keys()
  {
    return g_keys;
  }
}

namespace sst::menu::charselect
{
  // Offset scaled portraits by 63/902 of the frame height.
  float NudgeY() { return Scale() != 1.0f ? 0.069f : 0.0f; }

  float Scale()
  {
    return video::kPhone ? 1.22f : 1.0f;
  }
}

namespace sst::menu
{
  using namespace scene_files;

  // Phone pause dialog text wrapping scale (0: disabled)
  std::atomic<float> g_pause_message_wrap{0.0f};

  namespace scene_files
  {
    // Phones: move score card up and left, below FPS counter and clear of rounded corners. Avoid wide quads near x 0; keep in 16:9 via hud::SetKeptInBox.
    constexpr float kPhoneScoreCardDx = -0.130f, kPhoneScoreCardDy = -0.655f;

    constexpr uint32_t kFileSystem = 0x82DB97A0; // Game file system
    constexpr int32_t kMaxSceneFile = 0x800000;  // Larger files use normal reads
    constexpr uint32_t kPauseDatExtra = 0x4000, kPauseRelExtra = 0x1000;

    // Scene read modes
    enum class FileKind
    {
      kAsUsual,  // Original buffer
      kPauseDat, // Extra room for VIDEO row
      kPauseRel,
      kOtherDat, // Extra room for layout patches
      kOtherRel,
    };

    // Expanded buffer: capacity, loader size address and file name
    struct Room
    {
      uint32_t room, size_at;
      std::string name; // Lowercase filename
    };

    std::mutex g_mutex;                                    // Guards maps below
    std::unordered_map<uint32_t, Room> g_rooms;            // Buffer -> capacity and metadata
    std::unordered_map<uint32_t, std::string> g_dat_names; // DAT buffer -> filename (HUD anchoring)

    bool WideLayoutFor(const std::string &dat_name)
    {
      // Extend star field columns except in 4:3 mode.
      const bool star_field = dat_name == "starbg.dat" || dat_name.starts_with("whtfade");
      return WideLayouts() || (star_field && sst::cvars::wide_layouts.Get() && !video::Boot().four_three);
    }

    // Lowercase guest path
    std::string LowerPath(uint8_t *base, uint32_t path)
    {
      std::string s;

      for (uint32_t i = 0; i < 260; ++i)
      {
        const char c = char(*GuestPtr(base, path + i));

        if (!c)
          break;

        s += char(std::tolower(uint8_t(c)));
      }

      return s;
    }

    FileKind KindOf(uint8_t *base, uint32_t path, const std::string &name)
    {
      if (sst::cvars::graphics_menu.Get())
      {
        const FileKind kind = name == "pausemenu.dat" ? FileKind::kPauseDat : name == "pausemenu.rel" ? FileKind::kPauseRel
                                                                                                      : FileKind::kAsUsual;
        static std::atomic<int> logged{0};

        if (name.ends_with(".dat") && logged.fetch_add(1) < 40)
          REXLOG_INFO("[sst-menu] scene file {}{}", LowerPath(base, path), kind != FileKind::kAsUsual ? " (pause menu)" : "");

        if (kind != FileKind::kAsUsual)
          return kind;
      }

      const bool dat = name.ends_with(".dat"), rel = name.ends_with(".rel");

      if (!dat && !rel)
        return FileKind::kAsUsual;

      const std::string as_dat = rel ? name.substr(0, name.size() - 4) + ".dat" : name;
      const bool wide = WideLayoutFor(as_dat) && scenes::WantsWideLayout(as_dat);
      const bool main_menu = as_dat == "sstmainmenu.dat" && (ExtraMainMenuRow() || sst::cvars::graphics_menu.Get());

      if (wide || main_menu || sst::ach::ExtraRoom(name))
        return dat ? FileKind::kOtherDat : FileKind::kOtherRel;

      return FileKind::kAsUsual;
    }

    uint32_t ExtraRoom(FileKind kind, uint32_t size, const std::string &name)
    {
      uint32_t extra = 0;

      switch (kind)
      {
      case FileKind::kPauseDat:
        extra = kPauseDatExtra;
        break;
      case FileKind::kPauseRel:
        extra = kPauseRelExtra;
        break;
      default:
        extra = scenes::ExtraRoom(size, kind == FileKind::kOtherRel);
        break;
      }

      return extra + sst::ach::ExtraRoom(name);
    }

    // Read into expanded buffer (r3 path, r4 buffer out, r5 size out, r6 alignment). Return size or async request handle.
    void ReadWithRoom(PPCContext &ctx, uint8_t *base, FileKind kind, bool async, const std::string &name)
    {
      const uint32_t path = ctx.r3.u32, out_buf = ctx.r4.u32, out_size = ctx.r5.u32, align = ctx.r6.u32;
      ctx.r3.u32 = path;
      sub_82594820(ctx, base);
      const int32_t size = int32_t(ctx.r3.u32);
      Store32(base, out_size, uint32_t(size));

      if (size <= 0 || size > kMaxSceneFile)
      {
        ctx.r3.u32 = async ? 0 : uint32_t(size);
        return;
      }

      const uint32_t room = (uint32_t(size) + ExtraRoom(kind, uint32_t(size), name) + 0x7FF) & ~0x7FFu;
      ctx.r3.u32 = room;
      ctx.r4.u32 = align;
      sub_82122480(ctx, base);
      const uint32_t buffer = ctx.r3.u32;
      Store32(base, out_buf, buffer);

      if (buffer)
      {
        std::lock_guard lock(g_mutex);
        g_rooms[buffer] = {room, out_size, name};

        if (kind == FileKind::kOtherDat)
          g_dat_names[buffer] = name;
      }

      ctx.r3.u32 = kFileSystem;
      ctx.r4.u32 = path;
      ctx.r5.u32 = buffer;

      if (async)
      {
        ctx.r6.u32 = 0;
        sub_82128A90(ctx, base);
      }
      else
      {
        sub_821289D8(ctx, base);
        ctx.r3.u32 = uint32_t(size);
      }
    }

    template <void (*Original)(PPCContext &__restrict, uint8_t *)>
    void ReadScene(PPCContext &ctx, uint8_t *base, bool async)
    {
      const uint32_t path = ctx.r3.u32, out_buf = ctx.r4.u32;
      const std::string name = GuestFileName(base, path);
      const FileKind kind = KindOf(base, path, name);

      if (kind != FileKind::kAsUsual)
      {
        ReadWithRoom(ctx, base, kind, async, name);
        sst::text::OnSceneFile(name, Load32(base, out_buf));
        return;
      }

      Original(ctx, base);

      if (name.ends_with(".dat"))
      {
        // Track scenes for off-screen and HUD edge anchoring
        std::lock_guard lock(g_mutex);
        g_dat_names[Load32(base, out_buf)] = name;
      }

      sst::ach::OnSceneFile(base, name, Load32(base, out_buf));
      sst::text::OnSceneFile(name, Load32(base, out_buf)); // Track language fonts for text fitting
    }
  }

  bool GeneralRowOk() { return g_general_row; }

  namespace
  {
    std::atomic<float> g_main_menu_zoom{1.0f};
  }

  void SetMainMenuZoom(float zoom) { g_main_menu_zoom.store(zoom, std::memory_order_relaxed); }

  namespace
  {
    std::atomic<float> g_pause_zoom{1.0f}, g_pause_px{0.5f}, g_pause_py{0.5f};
  }

  void SetPauseZoom(float zoom, float px, float py)
  {
    g_pause_px.store(px, std::memory_order_relaxed);
    g_pause_py.store(py, std::memory_order_relaxed);
    g_pause_zoom.store(zoom, std::memory_order_relaxed);
    sst::input::touch::SetPauseZoom(zoom, px, py); // Scale touch overlay panel too
  }

  PauseZoomInfo PauseZoom() { return {g_pause_zoom.load(std::memory_order_relaxed), g_pause_px.load(std::memory_order_relaxed), g_pause_py.load(std::memory_order_relaxed)}; }

  namespace
  {
    std::atomic<float> g_main_menu_spacing{1.0f};
  }

  void SetMainMenuSpacing(float spacing) { g_main_menu_spacing.store(spacing, std::memory_order_relaxed); }
  float MainMenuSpacing() { return g_main_menu_spacing.load(std::memory_order_relaxed); }
  float MainMenuZoom() { return g_main_menu_zoom.load(std::memory_order_relaxed); }

  // Ultrawide layouts when boot aspect exceeds 16:9 (scene_widen.cpp)
  bool WideLayouts()
  {
    return sst::cvars::wide_layouts.Get() && !video::Boot().four_three && hud::ShiftFor(CameraAspect()) > 0.001f;
  }
}

using namespace sst::menu;
using namespace sst::menu::scene_files;

// SumoTool scene reads: sync sub_82594618, async sub_825946B0 (in-match)
extern "C" REX_FUNC(sub_82594618)
{
  ReadScene<__imp__sub_82594618>(ctx, base, false);
}

extern "C" REX_FUNC(sub_825946B0)
{
  ReadScene<__imp__sub_825946B0>(ctx, base, true);
}

// Initialize scene: r4 DAT, r5 REL, each pointer in high word and size in low word
extern "C" REX_FUNC(sub_82595158)
{
  Scene s{base};
  s.dat = uint32_t(ctx.r4.u64 >> 32), s.dat_size = uint32_t(ctx.r4.u64);
  s.rel = uint32_t(ctx.r5.u64 >> 32), s.rel_size = uint32_t(ctx.r5.u64);

  std::string dat_name; // Filename for HUD anchoring

  {
    std::lock_guard lock(g_mutex);

    if (auto it = g_dat_names.find(s.dat); it != g_dat_names.end())
    {
      dat_name = it->second;
      g_dat_names.erase(it);
    }

    if (auto it = g_rooms.find(s.dat); it != g_rooms.end())
    {
      s.dat_room = it->second.room, s.dat_size_at = it->second.size_at, s.name = it->second.name;
      g_rooms.erase(it);
    }

    if (auto it = g_rooms.find(s.rel); it != g_rooms.end())
    {
      s.rel_room = it->second.room, s.rel_size_at = it->second.size_at;
      g_rooms.erase(it);
    }
  }

  // Phones: move score card above touch stick
  if (video::kPhone && dat_name == "hud.dat" && s.dat && s.dat_size && !video::Boot().four_three)
  {
    // Adjust the score card's left offset for narrower screens, targeting a 0.044 margin
    const float dx = std::min(kPhoneScoreCardDx + std::max(0.0f, 0.109f - hud::ShiftFor(CameraAspect())), -0.010f);
    const int moved = hud::MoveScoreCard(s.Dat(), s.dat_size, dx, kPhoneScoreCardDy, nullptr);
    REXLOG_INFO("[sst-menu] hud.dat: score card to the top left ({} elements, x {:+.3f}, y {:+.3f})", moved, dx, kPhoneScoreCardDy);
  }

  // Phones: scale results rows (251819A4 / 00B467C7 / 841C8A16) and box 97A4C027 by 1.25 around their centres (results::MenuScale).
  if (video::kPhone && dat_name == "results.dat" && s.dat && s.dat_size)
  {
    Bytes d, r;
    std::string error;
    int scaled = 0, total = 0;
    const float scale = results::MenuScale();

    for (const auto &[objects, py] : {std::pair{std::vector<uint32_t>{0x251819A4u, 0x00B467C7u, 0x841C8A16u}, 0.735f}, std::pair{std::vector<uint32_t>{0x97A4C027u}, 0.763f}})
    {
      if (scale != 1.0f && scenes::ScaleObjects(s.Dat(), s.dat_size, s.Rel(), s.rel_size, objects, scale, 0.5f, py, false, d, r, error, scaled) && d.size() == s.dat_size && r.size() == s.rel_size)
      {
        std::memcpy(s.Dat(), d.data(), d.size());
        std::memcpy(s.Rel(), r.data(), r.size());
        total += scaled;
      }
    }

    REXLOG_INFO("[sst-menu] results.dat: the menus after a match x{:.2f} ({} groups){}", scale, total, error.empty() ? std::string() : " - " + error);
  }

  // Phones: enlarge dialog rows upward and mission / ball game tiles around their centres (~2 px gaps). Hit tests use listrows.
  if (video::kPhone && s.dat && s.dat_size && (dat_name == "msgbox.dat" || dat_name == "challsel.dat" || dat_name == "ballgames.dat" || dat_name == "sstmainmenu.dat"))
  {
    Bytes d, r;
    std::string error;
    int edited = 0;
    std::vector<uint32_t> objects;
    std::function<void(uint32_t, uint32_t, float &, float &)> f;
    using sst::menu::Tag;

    if (dat_name == "msgbox.dat")
    {
      // Option groups (1: 1DF4B4E5, 2: DA5D37EF): rows, gloss, highlights, labels and borders
      static const std::map<uint32_t, int> kRowsOf = {
          {0x6B0831FEu, 1}, {0x0C7D9AA3u, 1}, {0xBDE5F178u, 1}, {0x65A9C777u, 1}, {0x928EFD7Au, 1}, {0x6F60D382u, 1}, {0x4DD4E95Eu, 2}, {0xBC885FA4u, 2}, {0x89D5DDCAu, 2}, {0x0BF90693u, 2}, {0x21DD167Cu, 2}, {0x888C8CEEu, 2}, {0xF2030978u, 2}, {0xA584042Eu, 2}, {0xD6871189u, 2}, {0xAC2537C1u, 2}};

      for (const auto &[h, n] : kRowsOf)
        objects.push_back(h);

      f = [](uint32_t h, uint32_t type, float &top, float &height)
      {
        const int n = kRowsOf.at(h);
        const float k = listrows::MsgBoxRowScale(n), bottom = listrows::kMsgBoxRow0 + float(n - 1) * listrows::kMsgBoxPitch + listrows::kMsgBoxRowH;
        const auto map = [&](float y)
        { return bottom - (bottom - y) * k; };
        constexpr float kTextBelowMiddle = 0.0113f; // Label offset below row centre

        if (type == Tag("TEXT"))
          top = map(top - kTextBelowMiddle) + kTextBelowMiddle;
        else if (height < 0.01f)
          top = map(top + 0.5f * height) - 0.5f * height; // Move thin lines without scaling
        else
        {
          top = map(top);
          height *= k;
        }
      };
    }
    else if (dat_name == "sstmainmenu.dat")
    {
      // OPTIONS pages: enlarge full-width row tiles and highlights from 0.068 to 0.0845 about their centres (pitch 0.087).
      sst::menu::scene::Scene parsed;

      if (sst::menu::scene::Parse(s.Dat(), s.dat_size, parsed, error))
        for (const auto &[h, t] : parsed.tracks)
          if (const auto o = parsed.objects.find(h); o != parsed.objects.end() && o->second.type == Tag("TXTR") && std::fabs(t.w - 1.0f) < 0.001f && std::fabs(t.h - 0.068f) < 0.001f)
            objects.push_back(h);

      f = [](uint32_t, uint32_t, float &top, float &height)
      {
        constexpr float k = 0.0845f / 0.068f;
        top += 0.5f * height * (1.0f - k);
        height *= k;
      };
    }
    else
    {
      // Mission (9) and ball game (8) tiles, highlights and slide-in pieces
      objects = dat_name == "challsel.dat" ? std::vector<uint32_t>{0x2FFEF962u, 0xA5FD35DBu, 0x116C81BBu, 0xE23DA64Cu, 0x6239A05Fu, 0x8C9BB31Fu, 0xD0DA03B2u, 0x2E50242Au, 0x538B4F2Du, 0xE4F22A51u} : std::vector<uint32_t>{0x5E494065u, 0x70222661u, 0x99C628A9u, 0x93E66BB7u, 0xA15D914Du, 0x44CDCB52u, 0x13EBD81Fu, 0xA085194Au, 0xC13FE64Au, 0x1C6185E6u, 0x611EBC22u, 0x8410F5DEu, 0x821A4B29u, 0xFF05EC1Cu, 0x0422DA82u, 0x871696A4u, 0x0427C171u, 0x1E87D991u, 0x855DEED0u, 0xD702EF95u, 0xC76679AEu, 0x8744A53Fu, 0x54F71B09u, 0xCB8FA674u, 0xA9D68B34u, 0x88F7471Fu, 0x86298B18u, 0x57C5FE31u, 0xCFF9E4B8u, 0xE97668ACu, 0xBC01BB17u, 0xFAC72C01u, 0x977DA1FBu, 0xBCC83BB7u, 0x9AF6AB95u, 0x1701FA23u, 0x4C35CFCBu, 0x2EEB4B49u, 0xB986B1ADu, 0x6E5CC6F2u, 0xED96C65Bu, 0x06C6CB22u, 0xD37541BCu, 0x06DDD53Cu, 0x683D4414u, 0x64D1EA8Au, 0x36067B41u, 0xE349A7FBu, 0x02342485u};
      const float k = dat_name == "challsel.dat" ? listrows::MissionRowScale() : listrows::BallRowScale();
      f = [k](uint32_t, uint32_t, float &top, float &height)
      {
        top += 0.5f * height * (1.0f - k);
        height *= k;
      };
    }

    if (scenes::RemapRectsY(s.Dat(), s.dat_size, s.Rel(), s.rel_size, objects, f, d, r, error, edited) && d.size() == s.dat_size && r.size() == s.rel_size)
    {
      std::memcpy(s.Dat(), d.data(), d.size());
      std::memcpy(s.Rel(), r.data(), r.size());
      REXLOG_INFO("[sst-menu] {}: {} rows taller to tap ({} objects)", dat_name, dat_name == "msgbox.dat" ? "the YES / NO" : "the list's", edited);
    }
    else
      REXLOG_WARN("[sst-menu] {}: rows not made taller{}", dat_name, error.empty() ? std::string(" (the file's size would change)") : " - " + error);
  }

  if (video::kPhone && dat_name == "hiscore.dat" && s.dat && s.dat_size)
  {
    constexpr float kArrowScale = 2.0f;
    Bytes d, r;
    std::string error;
    int scaled = 0, total = 0;

    // High-score arrows include up / down (47AB0533 / D7AF98FE), drawn in the same box.
    struct Arrow
    {
      uint32_t hash;
      float cx, cy;
    };

    for (const Arrow &arrow : {Arrow{0x0F558506u, 0.057f + 0.0185f, 0.490f + 0.0095f}, Arrow{0x4A0E610Fu, 0.908f + 0.0185f, 0.490f + 0.0095f}, Arrow{0x47AB0533u, 0.482f + 0.0185f, 0.144f + 0.0095f}, Arrow{0xD7AF98FEu, 0.482f + 0.0185f, 0.814f + 0.0095f}})
    {
      if (scenes::ScaleObjects(s.Dat(), s.dat_size, s.Rel(), s.rel_size, {arrow.hash}, kArrowScale, arrow.cx, arrow.cy, false, d, r, error, scaled) && d.size() == s.dat_size && r.size() == s.rel_size)
      {
        std::memcpy(s.Dat(), d.data(), d.size());
        std::memcpy(s.Rel(), r.data(), r.size());
        total += scaled;
      }
    }

    REXLOG_INFO("[sst-menu] hiscore.dat: the arrows x{:.1f} ({} of 4){}", kArrowScale, total, error.empty() ? std::string() : " - " + error);
  }

  // Inset shared texture edges by half a texel (2048 page) to prevent loading screen seams outside 720p.
  if (dat_name.starts_with("bg_") && dat_name.find("loading") != std::string::npos && s.dat && s.dat_size)
    InsetSharedTextureEdges(s.Dat(), s.dat_size, dat_name);

  if (!dat_name.empty() && s.dat && s.dat_size && !video::Boot().four_three)
  {
    // Keep phone score card in 16:9 box
    const bool keep = video::kPhone && dat_name == "hud.dat";
    hud::SetKeptInBox(keep ? &hud::ScoreCardElements() : nullptr);
    AnchorHud(s, dat_name);
    hud::SetKeptInBox(nullptr);

    if (video::kPhone && dat_name == "bghuds.dat")
    {
      ScalePuyoMeter(s);
      MoveSonicLives(s);
      MoveJsrPaint(s);
      MoveBallCounters(s);
      FindTimerKeys(s);
    }
  }

  if (s.CanGrow())
  {
    // Add custom rows before widening layouts.
    if (s.name == "sstmainmenu.dat" && ExtraMainMenuRow())
      AddQuitRow(s);

    if (s.name == "sstmainmenu.dat" && sst::cvars::graphics_menu.Get())
      AddListArrows(s);

    if (s.name == "sstmainmenu.dat" && sst::cvars::graphics_menu.Get() && sst::cvars::language_menu.Get())
      AddGeneralRow(s);

    if (s.name == "sstmainmenu.dat" && !video::kPhone && sst::cvars::graphics_menu.Get() && sst::cvars::extras_menu.Get())
      AddSettingsExtrasRow(s);

    if (s.name == "sstmainmenu.dat" || s.name == "msgbox.dat")
      AddAchievements(s);

    if (s.name != "pausemenu.dat" && WideLayoutFor(s.name) && scenes::WantsWideLayout(s.name))
      AddWideLayout(s);

    if (s.name == "pausemenu.dat")
      AddPauseVideoRow(s);

    if (s.name == "sstmainmenu.dat" && video::kPhone && sst::cvars::main_menu_zoom.Get() > 1.0f)
      ZoomMainMenu(s);

    if (s.name == "nameentry.dat" && video::kPhone)
      ScaleNameEntry(s);
  }

  // Phones: enlarge character portraits and strip (886618A3, 78380403) after ultrawide passes. Pivot relative to group centre; CharHit uses the same mapping.
  if (video::kPhone && dat_name == "charselect.dat" && s.dat && s.dat_size && charselect::Scale() != 1.0f)
  {
    Bytes d, r;
    std::string error;
    int scaled = 0;

    if (scenes::ScaleObjects(s.Dat(), s.dat_size, s.Rel(), s.rel_size, {0x886618A3u}, charselect::Scale(), charselect::kPivotX - 0.5f, charselect::kPivotY - 0.5f + charselect::NudgeY() / (1.0f - charselect::Scale()), false, d, r, error, scaled) && d.size() == s.dat_size && r.size() == s.rel_size)
    {
      std::memcpy(s.Dat(), d.data(), d.size());
      std::memcpy(s.Rel(), r.data(), r.size());
    }

    REXLOG_INFO("[sst-menu] charselect.dat: the portraits and their strip x{:.2f} about ({:.3f}, {:.3f}) ({} groups){}", charselect::Scale(), charselect::kPivotX, charselect::kPivotY, scaled, error.empty() ? std::string() : " - " + error);
  }

  ctx.r4.u64 = (uint64_t(s.dat) << 32) | s.dat_size;
  ctx.r5.u64 = (uint64_t(s.rel) << 32) | s.rel_size;
  __imp__sub_82595158(ctx, base);
}

// Extend SCIS horizontal clamp (+0x4C / +0x54, pixels) for ultrawide geometry; avoids empty rectangles beyond 16:9.
extern "C" REX_FUNC(sub_82580E98)
{
  const float shift = sst::menu::hud::ShiftFor(sst::menu::CameraAspect());

  if (shift <= 0.0f || sst::menu::video::Boot().four_three)
  {
    __imp__sub_82580E98(ctx, base);
    return;
  }

  auto load_f = [&](uint32_t a)
  {
    const uint32_t v = sst::menu::Load32(base, a);
    float f;
    std::memcpy(&f, &v, 4);
    return f;
  };

  const float lo = load_f(ctx.r3.u32 + 0x4C), hi = load_f(ctx.r3.u32 + 0x54);
  const float extra = (hi - lo) * shift;
  ctx.f1.f64 = double(std::clamp(float(ctx.f1.f64), lo - extra, hi + extra));
}

// Pause YES / NO text (51F0A1AE, CFCF58C0): divide wrap width by zoom in sub_82590888 during sub_8257E630.
extern "C" void __imp__sub_8257E630(PPCContext &__restrict, uint8_t *);
extern "C" void __imp__sub_82590888(PPCContext &__restrict, uint8_t *);

namespace
{
  thread_local uint32_t t_text_drawn = 0;
}

extern "C" REX_FUNC(sub_8257E630)
{
  const uint32_t was = t_text_drawn;
  t_text_drawn = ctx.r4.u32 ? sst::menu::Load32(base, ctx.r4.u32 + 8) : 0;
  __imp__sub_8257E630(ctx, base);
  t_text_drawn = was;
}

extern "C" REX_FUNC(sub_82590888)
{
  const float zoom = sst::menu::g_pause_message_wrap.load(std::memory_order_relaxed);

  if (zoom > 1.0f && (t_text_drawn == 0x51F0A1AEu || t_text_drawn == 0xCFCF58C0u))
    ctx.f1.f64 = double(float(ctx.f1.f64) / zoom);

  __imp__sub_82590888(ctx, base);
}
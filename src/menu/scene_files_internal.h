// Shared declarations for scene loading and patching

#pragma once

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
#include <atomic>
#include <bit>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

SST_CVAR_DECLARE(bool, main_menu_movie_right);
SST_CVAR_DECLARE(double, puyo_meter_scale);
SST_CVAR_DECLARE(double, puyo_meter_dy);
SST_CVAR_DECLARE(double, name_entry_scale);
SST_CVAR_DECLARE(double, main_menu_swoosh_sy);
SST_CVAR_DECLARE(double, main_menu_swoosh_dx);
SST_CVAR_DECLARE(double, main_menu_spacing);
SST_CVAR_DECLARE(bool, pause_zoom);
SST_CVAR_DECLARE(double, pause_zoom_scale);
SST_CVAR_DECLARE(double, main_menu_zoom);
SST_CVAR_DECLARE(bool, hud_anchor);
SST_CVAR_DECLARE(bool, vs_spread);

namespace sst::menu
{
  extern std::atomic<float> g_pause_message_wrap; // scene_files.cpp
}

namespace sst::menu::balltimer
{
  extern std::vector<KeyY> g_keys; // scene_files.cpp
}

namespace sst::menu::scene_files
{
  using scenes::Bytes;

  // Scene files in guest memory and their buffer capacities
  struct Scene
  {
    uint8_t *base;
    uint32_t dat = 0, rel = 0, dat_size = 0, rel_size = 0;
    uint32_t dat_room = 0, rel_room = 0, dat_size_at = 0, rel_size_at = 0; // 0: no extra room
    std::string name;                                                      // DAT filename

    uint8_t *Dat() const { return GuestPtr(base, dat); }
    uint8_t *Rel() const { return GuestPtr(base, rel); }
    bool CanGrow() const { return dat_room && rel_room && dat_size <= dat_room && rel_size <= rel_room; }
    bool Fits(const Bytes &d, const Bytes &r) const { return d.size() <= dat_room && r.size() <= rel_room; }

    // Replace files and update the loader's recorded sizes
    void Replace(const Bytes &d, const Bytes &r)
    {
      std::memcpy(Dat(), d.data(), d.size());
      std::memcpy(Rel(), r.data(), r.size());

      if (Load32(base, dat_size_at) == dat_size)
        Store32(base, dat_size_at, uint32_t(d.size()));

      if (Load32(base, rel_size_at) == rel_size)
        Store32(base, rel_size_at, uint32_t(r.size()));

      dat_size = uint32_t(d.size());
      rel_size = uint32_t(r.size());
    }

    // Replace if the rewrite succeeds and fits
    bool ReplaceIfFits(bool rewritten, const Bytes &d, const Bytes &r, std::string &error)
    {
      if (!rewritten)
        return false;

      if (!Fits(d, r))
      {
        error = "too large";
        return false;
      }

      Replace(d, r);
      return true;
    }
  };

  // scene_hud_patches.cpp
  void AnchorHud(const Scene &s, const std::string &dat_name);
  void ScaleNameEntry(Scene &s);
  void ScalePuyoMeter(Scene &s);
  void MoveSonicLives(Scene &s);
  void InsetSharedTextureEdges(uint8_t *dat, size_t size, const std::string &name);
  void MoveBallCounters(Scene &s);
  void FindTimerKeys(Scene &s);
  void MoveJsrPaint(Scene &s);

  // scene_menu_patches.cpp
  void AddQuitRow(Scene &s);
  void ZoomMainMenu(Scene &s);
  void AddListArrows(Scene &s);
  extern std::atomic<bool> g_general_row;
  void AddGeneralRow(Scene &s);
  void AddSettingsExtrasRow(Scene &s);
  void AddAchievements(Scene &s);
  void AddWideLayout(Scene &s);
  void AddPauseVideoRow(Scene &s);
}
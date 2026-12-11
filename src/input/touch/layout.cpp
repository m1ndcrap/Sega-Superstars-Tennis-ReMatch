// Touch controls: saved layout

#include "input/touch/touch_controls_internal.h"

namespace sst::input::touch::detail
{
  constexpr const char *kSpotNames[kSpots] = {"topspin", "slice", "superstar", "partner", "camera", "options", "stick"};

  std::mutex g_layout_mutex;
  Spot g_layout[kSpots] = {
      {kButtons[0].x, kButtons[0].y, 1},
      {kButtons[1].x, kButtons[1].y, 1},
      {kButtons[2].x, kButtons[2].y, 1},
      {kButtons[3].x, kButtons[3].y, 1},
      {kButtons[4].x, kButtons[4].y, 1},
      {kButtons[5].x, kButtons[5].y, 1},
      {kStickRestX, kStickRestY, 1},
  };

  Spot SpotOf(size_t i)
  {
    std::lock_guard lock(g_layout_mutex);
    return g_layout[i];
  }

  Spot DefaultSpot(size_t i)
  {
    return i < kButtonCount ? Spot{kButtons[i].x, kButtons[i].y, 1} : Spot{kStickRestX, kStickRestY, 1};
  }

  float SpotRadius(size_t i, const Spot &s)
  {
    return (i < kButtonCount ? kButtons[i].radius : kStickRadius) * s.scale;
  }

  // Joystick mode: dynamic (touch position) or fixed (layout position)
  std::atomic<bool> g_stick_fixed{false};

  // Persist vibration separately from the game's autosave (-1: unset)
  std::atomic<int> g_vibration_saved{-1};

  std::filesystem::path LayoutFile()
  {
    return sst::paths::DataDir() / "sst_touch_layout.ini";
  }

  void SaveLayout()
  {
    Spot l[kSpots];
    {
      std::lock_guard lock(g_layout_mutex);
      std::copy(std::begin(g_layout), std::end(g_layout), l);
    }

    std::ofstream f(LayoutFile());

    if (!f)
    {
      REXLOG_WARN("[sst-input] touch layout: can't write {}", LayoutFile().string());
      return;
    }

    f << "# Touch controls layout: name x y scale (x, y: 0..1 of a 16:9 frame)\n";

    for (size_t i = 0; i < kSpots; ++i)
      f << kSpotNames[i] << ' ' << l[i].x << ' ' << l[i].y << ' ' << l[i].scale << '\n';

    f << "stick_fixed " << (g_stick_fixed.load() ? 1 : 0) << " 0 0\n";

    if (const int v = g_vibration_saved.load(); v >= 0)
      f << "vibration " << v << " 0 0\n";

    REXLOG_INFO("[sst-input] touch layout saved");
  }

  void LoadLayout()
  {
    std::ifstream f(LayoutFile());
    std::string line;
    int read = 0;

    while (f && std::getline(f, line))
    {
      std::istringstream in(line);
      std::string name;
      Spot s{};

      if (!(in >> name >> s.x >> s.y >> s.scale) || name.empty() || name[0] == '#')
        continue;

      if (name == "stick_fixed")
      {
        g_stick_fixed.store(s.x != 0.0f);
        continue;
      }

      if (name == "vibration")
      {
        g_vibration_saved.store(s.x != 0.0f ? 1 : 0);
        continue;
      }

      for (size_t i = 0; i < kSpots; ++i)
      {
        if (name == kSpotNames[i] && std::isfinite(s.x) && std::isfinite(s.y) && std::isfinite(s.scale))
        {
          std::lock_guard lock(g_layout_mutex);
          g_layout[i] = {std::clamp(s.x, 0.0f, 1.0f), std::clamp(s.y, 0.0f, 1.0f), std::clamp(s.scale, kMinScale, kMaxScale)};
          ++read;
        }
      }
    }

    if (read)
      REXLOG_INFO("[sst-input] touch layout: {} control(s) from sst_touch_layout.ini", read);
  }
}
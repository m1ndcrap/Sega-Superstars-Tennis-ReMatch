// Settings > EXTRAS, saved in sst_settings.ini.
// Reactive ring monitors default on; PS2 ring monitors default off.

#include "menu/extras_settings.h"
#include "platform/paths.h"

#include "platform/cvars.h"
#include <rex/logging/log_category.h>

#include <cctype>
#include <cstdlib>
#include <fstream>
#include <string>
#include <vector>

SST_CVAR_DECLARE(bool, ring_monitor_fritz);     // game/ring_monitor_fritz.cpp
SST_CVAR_DECLARE(bool, reactive_ring_monitors); // game/ring_monitor_fritz.cpp

namespace sst::menu::extras
{
  namespace
  {
    struct Key
    {
      const char *ini, *cvar;
    };

    constexpr Key kKeys[] = {{"reactive_ring_monitors", "sst_reactive_ring_monitors"}, {"ps2_ring_monitors", "sst_ring_monitor_fritz"}};

    std::string Trim(const std::string &s)
    {
      size_t a = 0, b = s.size();

      while (a < b && std::isspace(static_cast<unsigned char>(s[a])))
        ++a;

      while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1])))
        --b;

      return s.substr(a, b - a);
    }

    bool Get(const Key &k) { return k.cvar == kKeys[0].cvar ? sst::cvars::reactive_ring_monitors.Get() : sst::cvars::ring_monitor_fritz.Get(); }
  }

  void Load()
  {
    std::ifstream f(sst::paths::DataDir() / "sst_settings.ini");
    std::string line;

    while (f && std::getline(f, line))
    {
      const size_t eq = line.find('=');

      if (eq == std::string::npos || line.empty() || line[0] == '#' || line[0] == ';')
        continue;

      const std::string key = Trim(line.substr(0, eq));

      for (const Key &k : kKeys)
      {
        if (key != k.ini)
          continue;

        const bool on = std::atoi(Trim(line.substr(eq + 1)).c_str()) != 0;
        sst::cvars::Set(k.cvar, on ? "true" : "false");
        REXLOG_INFO("[sst-menu] EXTRAS: {} {} (sst_settings.ini)", k.ini, on ? "on" : "off");
      }
    }
  }

  bool Reactive() { return sst::cvars::reactive_ring_monitors.Get(); }
  void SetReactive(bool on) { sst::cvars::Set("sst_reactive_ring_monitors", on ? "true" : "false"); }
  bool Ps2Monitors() { return sst::cvars::ring_monitor_fritz.Get(); }
  void SetPs2Monitors(bool on) { sst::cvars::Set("sst_ring_monitor_fritz", on ? "true" : "false"); }

  void Save()
  {
    const auto path = sst::paths::DataDir() / "sst_settings.ini";
    std::vector<std::string> lines;
    bool written[std::size(kKeys)] = {};
    {
      std::ifstream in(path);
      std::string line;

      while (in && std::getline(in, line))
      {
        if (!line.empty() && line.back() == '\r')
          line.pop_back();

        const size_t eq = line.find('=');
        bool skip = false;

        if (eq != std::string::npos && !line.empty() && line[0] != '#' && line[0] != ';')
        {
          const std::string key = Trim(line.substr(0, eq));
          skip = key == "ring_monitor_fritz"; // Remove legacy key

          for (size_t i = 0; i < std::size(kKeys); ++i)
          {
            if (key != kKeys[i].ini)
              continue;

            skip = written[i];
            line = std::string(kKeys[i].ini) + " = " + (Get(kKeys[i]) ? "1" : "0");
            written[i] = true;
          }
        }

        if (!skip)
          lines.push_back(line);
      }
    }

    for (size_t i = 0; i < std::size(kKeys); ++i)
    {
      if (!written[i])
        lines.push_back(std::string(kKeys[i].ini) + " = " + (Get(kKeys[i]) ? "1" : "0"));
    }

    std::ofstream out(path, std::ios::trunc);

    for (const std::string &line : lines)
      out << line << "\n";

    if (!out)
      REXLOG_ERROR("[sst-menu] could not write {}", path.string());
  }
}
// Settings > EXTRAS: the port's extras and where they're kept (look at extras_settings.cpp)

#pragma once

namespace sst::menu::extras
{
  // sst_settings.ini's extras into their cvars (at startup)
  void Load();

  // The current values into sst_settings.ini
  void Save();

  // REACTIVE RING MONITORS and WII/PS2 RING MONITORS (game/ring_monitor_fritz.cpp)
  bool Reactive();
  void SetReactive(bool on);
  bool Ps2Monitors();
  void SetPs2Monitors(bool on);
}
#pragma once

// What the game is playing, from the scripts that start
namespace sst::game
{
  // Planet Superstar missions and ball games have their objects (rings, spike balls, paint cans, etc) cast shadows at every SHADOWS setting but OFF
  bool MissionMode();

  // Planet Superstar's map has everything on it cast shadows except at SHADOWS OFF
  bool PlanetMap();
}
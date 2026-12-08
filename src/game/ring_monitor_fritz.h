// Green Hill's ring monitors fritz to static between their ring animations similar to PS2/Wii versions

#pragma once

#include <cstdint>

namespace sst::game::fritz
{
  // An effect's animation is starting (sub_821DD760, r4 the clip) where a Green Hill TV's clips are noted
  void OnAnimationStart(uint8_t *base, uint32_t effect, uint32_t clip);

  // The ball's place (court_collision.cpp, each collision step)
  void OnBall(float x, float y, float z);
}
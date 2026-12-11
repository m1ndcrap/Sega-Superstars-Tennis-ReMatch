#pragma once

// The phone's own vibration for the game's rumble (iOS: Core Haptics; elsewhere nothing): the two motors' speeds, 0..1
namespace sst::input::haptics
{
  void Set(float low, float high);
}
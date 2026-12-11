// VIDEO > FPS LIMIT: the game's frame pacing
#pragma once

namespace sst::frame_rate
{
  // On the game thread inside one of the game's fixed-step ticks (sub_8213C118)
  bool InGameTick();

  void NoteScriptNative();
}
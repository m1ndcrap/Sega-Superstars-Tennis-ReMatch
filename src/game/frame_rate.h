// VIDEO > FPS LIMIT: the game's frame pacing
#pragma once

namespace sst::frame_rate
{
  // On the game thread inside one of the game's fixed-step ticks (sub_8213C118)
  bool InGameTick();

  void NoteScriptNative();

  // Vblanks between the game's own swaps: 1 = it draws at 60, 2 = at 30 (true 30, or its intros and loading)
  int SwapInterval();
}
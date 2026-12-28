// Android frame timing diagnostics: tracks CPU time, scheduling delays and waits.
// Logs missed refreshes and compares late and normal frames every 600 swaps.

#pragma once

namespace sst::android::late
{
  struct Waits
  {
    // Game and render thread wait times.
    double renderer = 0, idle = 0, gpu = 0, morphs = 0;
    double gpu_ms = 0; // Last measured GPU frame time
    unsigned draws = 0;
  };

#if defined(__ANDROID__)
  // Called on each thread at the end of its frame.
  void GameFrame(const Waits &w);
  void RenderFrame(const Waits &w);

  // Record display refreshes since the previous swap.
  void Swap(unsigned long long refreshes);
#else
  inline void GameFrame(const Waits &) {}
  inline void RenderFrame(const Waits &) {}
  inline void Swap(unsigned long long) {}
#endif
}
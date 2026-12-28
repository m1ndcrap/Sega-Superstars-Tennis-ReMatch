// Android CPU profiler: samples threads every 7 ms of CPU time.
// Resolve logged function offsets using tools/profile_names.py.

#pragma once

namespace sst::android::profile
{
  // Start profiling the current thread.
  void StartThread(const char *what);

  // Log samples since the last report.
  void Report();
}
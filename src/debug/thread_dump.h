// Diagnostic snapshots of the process's threads (Apple: Mach thread info) to see which run, wait, or starve during a stall
#pragma once

namespace sst::debug
{
  // Logs every thread's name, policy / priority, run state, CPU use
  void DumpThreads(const char *reason);
}

namespace sst::debug
{
  // Samples every thread's stack `rounds` times, `interval_ms` apart, and logs each thread's most common stacks. Blocks the caller
  void SampleThreads(const char *reason, int rounds, int interval_ms);
}

namespace sst::debug
{
  // The same on its own thread (the caller is sampled too)
  void SampleThreadsAsync(const char *reason, int rounds, int interval_ms);
}

namespace sst::debug
{
  // Every 'period_s' seconds lists each thread's share of a core and the process total
  void StartCpuReports(int period_s);
}
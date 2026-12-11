#pragma once

// Per-thread CPU usage since the last call (% of one core), busiest first.
// Apple only; empty on the first call or unsupported platforms.
#include <string>

namespace sst::perf
{
  std::string ThreadCpuSummary();
}
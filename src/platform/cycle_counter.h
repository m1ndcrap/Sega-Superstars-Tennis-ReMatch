// Fast profiler tick counter, calibrated against steady_clock.
// x86-64: rdtsc
// ARM64: cntvct_el0 (24 MHz on Apple Silicon)
// Other: steady_clock

#pragma once

#include <chrono>
#include <cstdint>

#if defined(_M_X64) || defined(__x86_64__)
#if defined(_MSC_VER)
#include <intrin.h>
#else
#include <x86intrin.h>
#endif
#endif

namespace sst
{
  inline uint64_t CycleCount()
  {
#if defined(_M_X64) || defined(__x86_64__)
    return __rdtsc();
#elif defined(__aarch64__) || defined(__arm64__)
    uint64_t v;
    asm volatile("mrs %0, cntvct_el0" : "=r"(v));
    return v;
#else
    return uint64_t(std::chrono::steady_clock::now().time_since_epoch().count());
#endif
  }
}
#pragma once

// GPU fence wait callbacks (cpu_waits.cpp)
namespace sst::perf
{
  void OnGpuProgress();                         // Command processor thread
  void SetGpuProgressConnected(bool connected); // Callback registration (native.cpp)
}
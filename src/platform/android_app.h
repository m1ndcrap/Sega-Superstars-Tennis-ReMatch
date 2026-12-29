// Android: the phone (model, SoC, Android version), its big CPU cores, thread priorities and the Java activity's services (restart)

#pragma once

#include <cstdint>
#include <filesystem>
#include <string>

namespace sst::android
{
  // A system property (ro.product.model, ro.soc.model, ...), empty if unset
  std::string Property(const char *name);

  // The Android version's API level (31 on Android 12)
  int ApiLevel();

  // The folder of libmain.so and the SDK's libraries (the APK's native library folder)
  std::filesystem::path NativeLibraryDir();

  // The app's internal files folder (not reachable over USB; libraries can be loaded from it)
  std::filesystem::path InternalDir();

  // Logs the phone, its SoC, Android version, big cores and the app's folders (once, at start-up)
  void LogDevice();

  // The CPUs above the slowest cluster (Snapdragon 845: cpu4-7), as a mask; 0 when all clusters are alike
  uint64_t BigCores();

  // One of the two threads a frame waits for: raises its priority to nice -4 and adds it to the performance hint session. 'what' names it in the log
  void BoostCurrentThread(const char *what);

  // Keeps a compiling thread off the big cores when there are 2 or fewer, leaving them to the two hot threads. 'what' names it in the log
  void KeepOffBigCores(const char *what);

  // A thread that runs only while the hot threads have little to do: any core, behind them in priority (it would otherwise inherit its maker's)
  void AnyCoreThread();

  // The game's rendering thread, once a frame (at Swap): reports the frame's CPU time to the ADPF hint session and logs both hot threads' load every 600 frames
  void GameFrameDone();

  // The render thread, once a frame
  void RenderFrameDone();

  // Raises the calling thread's priority to 'nice' (-20 .. 19, lower is sooner); a pacing thread uses -8 (Android's urgent display)
  void RaiseCurrentThreadPriority(int nice, const char *what);

  // The render thread, once a frame with the frame's draws: tells matches from menus and sets the threads' priorities and cores for them
  void MatchFrame(uint64_t draws);

  // Starts the app again: the activity's helper process waits for this one to end, then opens the game. False if the Java side can't
  bool Restart();
}
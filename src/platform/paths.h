// Port paths for settings, logs, caches, crash reports and shader packs.
// Windows / Linux / unbundled macOS: files beside the executable.
// macOS bundles: write to Application Support/SST Rematch.
// iOS: write to Documents. Both read shader packs from the app bundle.
// Android: write to the app's external files folder (Android/data/<package>/files, reachable over USB); shader packs are the APK's assets.

#pragma once

#include <filesystem>

namespace sst::paths
{
  // Executable and library directory
  std::filesystem::path ExeDir();

  // Read-only resources: executable directory or app bundle (Contents/Resources on macOS). Android: empty, so resources are relative paths, which SDL_IOFromFile reads from the APK's assets
  std::filesystem::path ResourceDir();

  // Writable data: executable directory, Application Support (macOS), Documents (iOS), or Android/data/<package>/files (Android)
  std::filesystem::path DataDir();

  // Large, frequently accessed caches: DataDir()/cache, or internal storage on Android to avoid FUSE
  std::filesystem::path FastCacheDir();

  // True inside an app bundle (always on iOS and Android)
  bool InAppBundle();

  // App bundle parent directory (empty on iOS or outside a bundle)
  std::filesystem::path BundleParentDir();

  // Extracted game assets directory (Documents/assets on iOS)
  std::filesystem::path GameDataRoot();
  void SetGameDataRoot(const std::filesystem::path &root);
}
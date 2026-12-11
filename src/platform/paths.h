// Port paths for settings, logs, caches, crash reports and shader packs.
// Windows / Linux / unbundled macOS: files beside the executable.
// macOS bundles: write to Application Support/SST Rematch.
// iOS: write to Documents. Both read shader packs from the app bundle.

#pragma once

#include <filesystem>

namespace sst::paths
{
  // Executable and library directory
  std::filesystem::path ExeDir();

  // Read-only resources: executable directory or app bundle (Contents/Resources on macOS)
  std::filesystem::path ResourceDir();

  // Writable data: executable directory, Application Support (macOS), or Documents (iOS)
  std::filesystem::path DataDir();

  // True inside an app bundle (always on iOS)
  bool InAppBundle();

  // App bundle parent directory (empty on iOS or outside a bundle)
  std::filesystem::path BundleParentDir();

  // Extracted game assets directory (Documents/assets on iOS)
  std::filesystem::path GameDataRoot();
  void SetGameDataRoot(const std::filesystem::path &root);
}
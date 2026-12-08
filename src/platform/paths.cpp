// Port file paths

#include "platform/paths.h"

#include <rex/platform/file.h>

#include <cstdlib>
#include <system_error>

#if defined(__APPLE__)
#include <TargetConditionals.h>
#include <pwd.h>
#include <unistd.h>
#endif

namespace sst::paths
{
  namespace
  {
    // Return the .app bundle path, or empty if outside a bundle
    std::filesystem::path BundleDir()
    {
#if defined(__APPLE__) && TARGET_OS_IPHONE
      const std::filesystem::path exe = rex::platform::GetExecutableFolder();

      if (exe.extension() == ".app")
        return exe;
#elif defined(__APPLE__)
      const std::filesystem::path exe = rex::platform::GetExecutableFolder();
      const std::filesystem::path contents = exe.parent_path();
      const std::filesystem::path bundle = contents.parent_path();

      if (exe.filename() == "MacOS" && contents.filename() == "Contents" && bundle.extension() == ".app")
        return bundle;
#endif
      return {};
    }

#if defined(__APPLE__)
    std::filesystem::path HomeDir()
    {
      if (const char *home = std::getenv("HOME"); home && home[0])
        return home;

      if (const passwd *pw = getpwuid(getuid()); pw && pw->pw_dir)
        return pw->pw_dir;

      return {};
    }
#endif
  }

  std::filesystem::path ExeDir()
  {
    return rex::platform::GetExecutableFolder();
  }

  bool InAppBundle()
  {
    static const bool in_bundle = !BundleDir().empty();
    return in_bundle;
  }

  std::filesystem::path BundleParentDir()
  {
#if defined(__APPLE__) && TARGET_OS_IPHONE
    return {}; // No user files beside the iOS app
#else
    static const std::filesystem::path dir = BundleDir().parent_path();
    return InAppBundle() ? dir : std::filesystem::path();
#endif
  }

  std::filesystem::path ResourceDir()
  {
#if defined(__APPLE__) && TARGET_OS_IPHONE
    static const std::filesystem::path dir = InAppBundle() ? BundleDir() : ExeDir();
#else
    static const std::filesystem::path dir = InAppBundle() ? BundleDir() / "Contents" / "Resources" : ExeDir();
#endif
    return dir;
  }

  std::filesystem::path DataDir()
  {
    static const std::filesystem::path dir = []
    {
#if defined(__APPLE__)
      if (InAppBundle())
      {
        if (const std::filesystem::path home = HomeDir(); !home.empty())
        {
#if TARGET_OS_IPHONE
          // Documents exposed through the Files app (UIFileSharingEnabled)
          std::filesystem::path d = home / "Documents";
#else
          std::filesystem::path d = home / "Library" / "Application Support" / "SST Rematch";
#endif
          std::error_code ec;
          std::filesystem::create_directories(d, ec);
          return d;
        }
      }
#endif
      return ExeDir();
    }();
    return dir;
  }

  namespace
  {
    std::filesystem::path g_game_data_root;
  }

  std::filesystem::path GameDataRoot()
  {
    return g_game_data_root;
  }

  void SetGameDataRoot(const std::filesystem::path &root)
  {
    g_game_data_root = root;
  }
}
// Port file paths

#include "platform/paths.h"

#include <rex/platform/file.h>

#include <cstdlib>
#include <system_error>

#if defined(__APPLE__)
#include <TargetConditionals.h>
#include <pwd.h>
#include <unistd.h>
#elif defined(__ANDROID__)
#include <SDL3/SDL_system.h>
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
#if defined(__ANDROID__)
    return true; // (an APK: data in the app's own folder)
#else
    static const bool in_bundle = !BundleDir().empty();
    return in_bundle;
#endif
  }

  std::filesystem::path BundleParentDir()
  {
#if (defined(__APPLE__) && TARGET_OS_IPHONE) || defined(__ANDROID__)
    return {}; // No user files beside a phone app
#else
    static const std::filesystem::path dir = BundleDir().parent_path();
    return InAppBundle() ? dir : std::filesystem::path();
#endif
  }

  std::filesystem::path ResourceDir()
  {
#if defined(__ANDROID__)
    static const std::filesystem::path dir; // (empty: the APK's assets, through SDL_IOFromFile)
#elif defined(__APPLE__) && TARGET_OS_IPHONE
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
#elif defined(__ANDROID__)
      // Android/data/<package>/files: the player copies the game there over USB, and finds logs and settings there. The internal folder if there's no external storage
      for (const char *p : {SDL_GetAndroidExternalStoragePath(), SDL_GetAndroidInternalStoragePath()})
      {
        if (p && p[0])
        {
          std::filesystem::path d = p;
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

  std::filesystem::path FastCacheDir()
  {
    static const std::filesystem::path dir = []
    {
#if defined(__ANDROID__)
      if (const char *p = SDL_GetAndroidInternalStoragePath(); p && p[0])
        return std::filesystem::path(p) / "cache";
#endif
      return DataDir() / "cache";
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
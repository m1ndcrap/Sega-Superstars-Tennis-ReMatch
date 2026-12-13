// ReXGlue Recompiled Project

#pragma once

#include "debug/crash_log.h"
#ifdef _WIN32
#include "gpu/d3d12_setup.h"
#endif
#include "gpu/driver/sst_driver_module.h"
#include "gpu/native/native.h"
#include "input/controls.h"
#include "input/cursor.h"
#include "menu/achievements.h"
#include "menu/graphics_menu.h"
#include "menu/restart.h"
#include "platform/cvars.h"
#include "platform/guest_space.h"
#include "platform/paths.h"
#if defined(__ANDROID__)
#include "platform/android_app.h"
#endif
#include "window/window_fit.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

#include <rex/app/title_app.h>
#include <rex/kernel/title_paths.h>
#include <rex/logging/log_category.h>
#include <rex/platform/file.h>
#include <rex/ui/ui_system.h>

extern const rex::ppc::PPCImage kPPCImageConfig;

class SstRematchApp : public rex::app::TitleApp
{
public:
  SstRematchApp() : TitleApp("sst_rematch", kPPCImageConfig)
  {
    // Wait for the previous process during restart
    sst::menu::WaitForRestartParent();
#if defined(__APPLE__)
    // MoltenVK defaults (user environment values take priority):
    // - Argument buffers for bindless textures and samplers
    // - Disable fast math for accurate shader behavior
    setenv("MVK_CONFIG_USE_METAL_ARGUMENT_BUFFERS", "1", 0);
    setenv("MVK_CONFIG_FAST_MATH_ENABLED", "0", 0);
#if TARGET_OS_IPHONE
    // iOS SDL settings:
    // - Playback audio in silent mode
    // - Disable HIDAPI to avoid Bluetooth permission prompts
    setenv("SDL_AUDIO_CATEGORY", "playback", 0);
    setenv("SDL_JOYSTICK_HIDAPI", "0", 0);
    setenv("SDL_TOUCH_MOUSE_EVENTS", "0", 0); // Touch input, not mouse clicks

    // Capture framework errors in Documents/logs/stderr.log
    {
      std::error_code ec;
      const std::filesystem::path logs = sst::paths::DataDir() / "logs";
      std::filesystem::create_directories(logs, ec);
      std::freopen((logs / "stderr.log").string().c_str(), "w", stderr);
      std::setvbuf(stderr, nullptr, _IONBF, 0);
    }
#endif
#endif
#if defined(__ANDROID__)
    // Android SDL settings (environment values the player sets take priority):
    // - Back is a key (Esc: back / pause / quit), not the end of the activity
    // - Touch input, not mouse clicks
    setenv("SDL_ANDROID_TRAP_BACK_BUTTON", "1", 0);
    setenv("SDL_TOUCH_MOUSE_EVENTS", "0", 0);
    setenv("SDL_ORIENTATIONS", "LandscapeLeft LandscapeRight", 0);

    // Capture native errors in the app folder's logs/stderr.log
    {
      std::error_code ec;
      const std::filesystem::path logs = sst::paths::DataDir() / "logs";
      std::filesystem::create_directories(logs, ec);
      std::freopen((logs / "stderr.log").string().c_str(), "w", stderr);
      std::setvbuf(stderr, nullptr, _IONBF, 0);
    }
#endif
  }

protected:
  // Configure defaults before config and command-line overrides
  rex::Result<void> OnConfigure(rex::SettingsRegistry &settings) override
  {
    if (auto registered = sst::cvars::Register(settings); !registered)
      return registered;

    ConfigurePaths();

    // Register custom graphics and input drivers
    sst::cvars::SetDefault("gpu.driver", "sst");
    sst::cvars::SetDefault("hid.drivers", "sst");
    (void)settings.SetText(rex::SettingLayer::kLock, "hid.mnk_mode", "false"); // Custom keyboard input
#if (defined(__APPLE__) && TARGET_OS_IPHONE) || defined(__ANDROID__)
    // Phones: buffer 24 audio frames (128 ms) to cover short stalls
    sst::cvars::SetDefault("apu.max_queued_frames", "24");
#endif
#ifdef _WIN32
    // D3D12 device removal diagnostics
    sst::gpu::ConfigureDevice();
#endif
    // Load keyboard bindings and video settings
    sst::input::ApplyDefaults();
    sst::menu::ConfigureVideoMode();
    return rex::Ok();
  }

  // SDK controller drivers used by the custom input driver
  void OnModules(std::vector<std::string> &modules) override
  {
    modules.push_back("rexhid-sdl3");
#ifdef _WIN32
    modules.push_back("rexhid-xinput");
#endif
  }

  void OnRegisterModules(std::vector<rex::IModule *> &modules) override
  {
    modules.push_back(&sst::gpu::DriverModule());
    modules.push_back(&sst::input::DriverModule());
  }

  // Initialize the window using VIDEO settings
  rex::Result<void> OnInit() override
  {
    REXLOG_INFO("[sst] version {} (compiled {} {}), ReXGlue SDK 0.12.0 with the edits of sdk/", SST_VERSION, __DATE__, __TIME__);
#if defined(__ANDROID__)
    sst::android::LogDevice();
#endif
    rex::ui::IUISystem &ui = GetUI();
    (void)ui.GetSettings().title.Set("Sega Superstars Tennis Rematch");
    (void)ui.GetSettings().achievement_toasts.Set(!sst::ach::UseGameUi()); // (the game-styled popups replace the SDK's toasts: sdk/ edit)

    // Apply window settings through the UI task queue
    sst::menu::Initialize([&ui](const sst::window::Request &request)
                          { ui.PostTask([&ui, request]
                                        { sst::window::Apply(ui, request); }); },
                          []
                          { rex::app::RequestShutdown(0); });

    sst::input::StartCursorHider();
    return rex::Ok();
  }

  // Initialize port features before the game starts
  rex::Result<void> OnTitleLaunch(rex::kernel::TitleRuntime &title) override
  {
    // Install crash logging after guest memory fault handlers
    sst::debug::InstallCrashLog();

    sst::paths::SetGameDataRoot(title.GetTitlePaths().game_root.Get()); // Converted movie location
    sst::native::Initialize(title.GetAddressSpace());

    // Initialize achievements and unlock popups
    sst::ach::Initialize(title);
    return rex::Ok();
  }

  void OnShutdown() override { sst::native::Shutdown(); }

private:
  void ConfigurePaths()
  {
    // App bundles: writable files in DataDir, assets there or beside the app
    if (sst::paths::InAppBundle())
    {
      const std::filesystem::path data = sst::paths::DataDir();
      // iOS: Documents/assets only. Android: Android/data/<package>/files/assets only
      const std::filesystem::path parent = sst::paths::BundleParentDir();
      const std::filesystem::path beside = parent / "assets";
      std::error_code ec;
      const std::filesystem::path game = !parent.empty() && !std::filesystem::is_directory(data / "assets", ec) && std::filesystem::is_directory(beside, ec) ? beside : data / "assets";
      SetPath("title.game_root", game);
      SetPath("app.user_root", data);
      SetPath("app.config_file", data / "sst_rematch.toml");
      SetPath("app.log_root", data / "logs");
      return;
    }

    // Assets beside the executable; saves in the SDK's legacy user directory
    const std::filesystem::path game = rex::platform::GetExecutableFolder() / "assets";
    SetPath("title.game_root", game);
    SetPath("app.user_root", rex::platform::GetUserFolder() / "sst_rematch");
  }

  static void SetPath(std::string_view name, const std::filesystem::path &path) { sst::cvars::SetDefault(name, path.generic_string()); }
};
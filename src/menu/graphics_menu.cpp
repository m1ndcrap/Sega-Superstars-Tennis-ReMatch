// The port's menu changes: startup and the switches for each of them (menu_internal.h lists where each one lives)

#if defined(__ANDROID__)
#include "platform/android_app.h"
#endif
#include <bit>
#include "menu/graphics_menu.h"
#include "menu/extras_settings.h"
#include "menu/menu_internal.h"
#include "menu/video_settings.h"

#include "platform/cvars.h"
#include <rex/logging/log_category.h>

SST_CVAR(bool, skip_intro, true, "The boot intro (SEGA movie, logo cards) can be skipped with Start / A (Enter on the keyboard)");
SST_CVAR(bool, online_play_name, true, "Main menu: the Xbox LIVE item is called ONLINE PLAY");
SST_CVAR(bool, quit_item, !sst::menu::video::kPhone, "Main menu: a QUIT item below OPTIONS (asks, then closes the game; Esc on the main menu asks too). Off on phones (apps there are not quit)");
SST_CVAR(bool, quick_play_item, true, "Phones: a QUICK PLAY item below OPTIONS on the main menu (what Square / X does there), when QUIT is off");

bool sst::menu::QuickPlayRow()
{
  return sst::menu::video::kPhone && sst::cvars::quick_play_item.Get() && !sst::cvars::quit_item.Get();
}
SST_CVAR(bool, language_menu, true, "Settings > GENERAL: the port's list with the game's four settings and LANGUAGE (instead of the game's own page)");
SST_CVAR(bool, controls_name, true, "Settings: the CONTROLLER page is called CONTROLS");
SST_CVAR(bool, controller_diagram, true, "Settings > CONTROLLER shows the DualShock 3 diagram while a PlayStation pad is in use");
SST_CVAR(bool, wide_layouts, true, "Ultrawide aspect ratios: menus, loading screens and backgrounds get layouts that fill the extra width (generated from the 16:9 ones)");
SST_CVAR(bool, extras_menu, true, "Settings > EXTRAS, the port's extras (REACTIVE RING MONITORS, WII/PS2 RING MONITORS): a row above SAVE / LOAD (phones: in SAVE / LOAD's place, hidden there: auto save)");
SST_CVAR(bool, graphics_menu, true, "Replace Options > Settings > VIDEO with the port's VIDEO page");

namespace sst::menu
{
  namespace
  {
    std::mutex g_mutex;
    std::function<void()> g_request_quit;
    bool g_loaded_from_file = false; // sst_settings.ini existed (else the first boot picks a preset)
  }

  std::mutex &MenuMutex() { return g_mutex; }

  void RequestQuit()
  {
    if (g_request_quit)
      g_request_quit();
  }

  void Initialize(std::function<void(const sst::window::Request &)> set_window, std::function<void()> request_quit)
  {
    std::lock_guard lock(g_mutex);
    video::SetWindowHandler(std::move(set_window));
    g_request_quit = std::move(request_quit);

    video::Settings &s = video::Current();
    s = video::FromFlags();
    g_loaded_from_file = video::Load(s);

    // Phones: always the screen's own shape (16:9 stands for "not the 4:3 mode") and the accurate shaders (no rows for them)
    if constexpr (video::kPhone)
    {
      s.v[video::kAspect] = 1;
      s.v[video::kShaderPrecision] = 0;
    }

    // Before Apply: the window's shape depends on the 4:3 mode
    video::BootSettings &boot = video::Boot();
    boot.aspect = std::clamp(s.v[video::kAspect], 0, 4);
    boot.precision = s.v[video::kShaderPrecision];
    boot.four_three = boot.aspect == 0;

    video::Apply(s);
    REXLOG_INFO("[sst-menu] video settings{}: {}", g_loaded_from_file ? " (sst_settings.ini)" : "", video::Describe(s));
    extras::Load();             // Settings > EXTRAS
    ApplyCameraAspect(nullptr); // scenes loaded at boot already see the aspect

    if (boot.four_three)
      REXLOG_INFO("[sst-menu] aspect ratio 4:3: the game's own 4:3 mode (video mode 1280x1024)");
  }

  void ConfigureVideoMode()
  {
    video::Settings s = video::FromFlags();
    video::Load(s);

    // ASPECT RATIO 4:3: a 4:3 video mode (1280x1024, the game's HD 4:3 mode) makes the game pick its 4:3 layouts and cameras at boot
    if (!video::kPhone && std::clamp(s.v[video::kAspect], 0, 4) == 0)
    {
      sst::cvars::SetDefault("video_mode_width", "1280");
      sst::cvars::SetDefault("video_mode_height", "1024");
    }
  }

  bool NativeFourThree()
  {
    return video::Boot().four_three;
  }

  void OnGpuDetected(uint64_t video_memory_mb, const std::string &name)
  {
    std::lock_guard lock(g_mutex);

    if (g_loaded_from_file)
      return;

    // First boot (no sst_settings.ini): a preset from the GPU's memory
    const int preset = video_memory_mb < 3000 ? video::kLow : video_memory_mb < 7000 ? video::kMedium
                                                                                     : video::kHigh;

    video::Settings &s = video::Current();
    video::ApplyPreset(s, preset);

#if defined(__ANDROID__)
    // Android: 1080p at 60 fps on a Snapdragon 845 (Pixel 3) is the floor to hold, so the first boot is 1080p, full scale, no AA, with the cheaper shadows and models (the VIDEO page changes any of it)
    video::ApplyPreset(s, video::kMedium);
    s.v[video::kAaType] = video::kAaOff;
    s.v[video::kShadows] = 2;       // 512
    s.v[video::kShadowQuality] = 1; // LOW: the players' and COM's
    s.v[video::kModelDetail] = 1;   // MEDIUM: simpler court models
    s.v[video::kCourtDetail] = 2;   // MEDIUM: the PS2's courts with the singles court's crowd
    s.v[video::kPreset] = video::kCustom;

    // For devices with 2 big cores or fewer, the LOW preset at 720p with the LOW courts, which this class of phone holds near 60
    const int big_cores = std::popcount(sst::android::BigCores());

    if (big_cores > 0 && big_cores <= 2)
    {
      video::ApplyPreset(s, video::kLow);
      s.v[video::kAaType] = video::kAaOff;
      s.v[video::kShadows] = 2;       // 512
      s.v[video::kShadowQuality] = 1; // LOW
      s.v[video::kBloom] = 0;
      s.v[video::kModelDetail] = 0; // LOW
      s.v[video::kCourtDetail] = 1; // LOW
    }
#endif

    // LOW (integrated GPUs, small video memory): FAST shaders too, set before the renderer starts so this run uses them
    s.v[video::kShaderPrecision] = preset == video::kLow && !video::kPhone ? 1 : 0;
    video::Boot().precision = s.v[video::kShaderPrecision];
    video::Apply(s);
    video::Save(s);
    g_loaded_from_file = true;
#if defined(__ANDROID__)
    REXLOG_INFO("[sst-menu] first boot: {} with {} MB video memory -> Android's 1080p defaults ({})", name, video_memory_mb, video::Describe(s));
#else
    static const char *kNames[] = {"LOW", "MEDIUM", "HIGH"};
    REXLOG_INFO("[sst-menu] first boot: {} with {} MB video memory -> {} preset ({})", name, video_memory_mb, kNames[preset], video::Describe(s));
#endif
  }
}
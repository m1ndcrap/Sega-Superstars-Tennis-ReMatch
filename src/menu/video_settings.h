// The VIDEO settings: the rows of the VIDEO page, their values, quality presets, sst_settings.ini, and the cvars they set

#pragma once

#include "window/window_fit.h"

#include <array>
#include <functional>
#include <string>

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

namespace sst::menu::video
{
  // Phones: the picture fills the screen at its own shape (no ASPECT RATIO row), and the shaders are always the accurate ones (no SHADER QUALITY row)
#if (defined(__APPLE__) && TARGET_OS_IPHONE) || defined(__ANDROID__)
  constexpr bool kPhone = true;
#else
  constexpr bool kPhone = false;
#endif

  enum Row : int
  {
    kPreset,
    kFullscreen,
    kShadows,       // SHADOW RES: the shadow map's size (all shadows: one map)
    kShadowQuality, // SHADOWS: OFF none; LOW the players' / COM's only; MEDIUM characters and NPCs, not the court's; HIGH all
    kBloom,
    kCourtDetail,
    kModelDetail, // MODEL DETAIL: LOW simpler court and character models, MEDIUM simpler court models, HIGH the 360's (gpu/native/model_lod.h)
    kReflections, // SURFACE SHINE: the materials' highlights and reflections, on courts and characters (thirdparty/xenosrecomp/sst_shine.h)
    kShaderPrecision,
    kResolution,
    kAspect,
    kRenderScale,
    kAaType,
    kAaLevel,
    kFpsLimit,
    kThermal, // phones: THERMAL MODE OFF / RESOLUTION / 30 FPS while the phone is hot (perf/thermal.cpp)
    kFpsCounter,
    kVSync,
    kBrightness,
    kRows
  };

  struct RowInfo
  {
    const char *key;   // sst_settings.ini
    const char *label; // shown (the label font has A-Z, 0-4, '-', ':', '/')
    int count;         // values 0..count-1
    bool slider;       // stops at the ends instead of wrapping
  };

  constexpr std::array<RowInfo, kRows> kRowInfo = {{
      {"preset", "QUALITY PRESET", 6, false},
      {"fullscreen", "FULLSCREEN", 2, false},
      {"shadow_resolution", "SHADOW RES", 5, false}, // (the resolution: "SHADOW RESOLUTION" is wider than the label column, and the pause menu's font has no Q)
      {"shadow_quality", "SHADOWS", 4, false},       // (was CHAR SHADOWS + COURT SHADOWS: their ini keys are read once, Load)
      {"bloom", "BLOOM", 2, false},
      {"court_detail", "COURT DETAIL", 4, false}, // (0 HIGH, 1 LOW, 2 MEDIUM, 3 VERY LOW - shown VERY LOW, LOW, MEDIUM, HIGH: Change)
      {"model_detail", "MODEL DETAIL", 3, false},
      {"reflections", "SURFACE SHINE", 2, false},
      {"shader_precision", "SHADER QUALITY", 2, false}, // "SHADER PRECISION" is wider than the label column was made for
      {"resolution", "RESOLUTION", 5, false},
      {"aspect_ratio", "ASPECT RATIO", 5, false},
      {"render_scale", "RENDER SCALE", 11, true},
      {"aa_type", "ANTI-ALIASING", 3, false},
      {"aa_level", "AA LEVEL", 3, false},
      {"fps_limit", "FPS LIMIT", 2, false},
      {"thermal_mode", "THERMAL MODE", 3, false},
      {"fps_counter", "FPS COUNTER", 2, false},
      {"vsync", "VSYNC", 2, false},
      {"brightness", "BRIGHTNESS", 21, true},
  }};

  // The in-match VIDEO page: every row but those needing a restart (ASPECT RATIO, SHADER PRECISION) or the next court (COURT DETAIL); phones without FULLSCREEN; THERMAL MODE on phones only
  constexpr int kPauseRowCount = kRows - 3 - 1;

  constexpr std::array<int, kPauseRowCount> kPauseRows = []
  {
    std::array<int, kPauseRowCount> rows{};
    int n = 0;

    for (int r = 0; r < kRows; ++r)
    {
      if (r != kAspect && r != kShaderPrecision && r != kCourtDetail && (!kPhone || r != kFullscreen) && (kPhone || r != kThermal))
        rows[n++] = r;
    }

    return rows;
  }();

  // The Settings > VIDEO page's rows: all of them; on phones none of those two, nor FULLSCREEN
  constexpr int kMainRowCount = kPhone ? kRows - 3 : kRows - 1;

  constexpr std::array<int, kMainRowCount> kMainRows = []
  {
    std::array<int, kMainRowCount> rows{};
    int n = 0;

    for (int r = 0; r < kRows; ++r)
    {
      if (kPhone ? r != kAspect && r != kShaderPrecision && r != kFullscreen : r != kThermal)
        rows[n++] = r;
    }

    return rows;
  }();

  // The display aspect (width / height) an ASPECT RATIO value (0-4: 4:3, 16:9, 16:10, 21:9, 32:9) stands for. Phones: the screen's own shape (e.g. 19.5:9 on an iPhone 14), whatever the value
  float AspectValue(int aspect);

  // The screen's shape on a phone (landscape: long side / short side); 0 elsewhere
  float PhoneScreenAspect();

  enum Preset : int
  {
    kVeryLow,
    kLow,
    kMedium,
    kHigh,
    kUltra,
    kCustom // shown, not picked
  };

  enum AaType : int
  {
    kAaOff,
    kFxaa,
    kMsaa
  };

  // Each row's value is its position in the row's list (see the ini's header comment for what they mean)
  struct Settings
  {
    std::array<int, kRows> v = {kCustom, 0, 3, 3, 1, 0, 2, 1, 0, 1, 1, 10, kAaOff, 1, 1, 0, 0, 1, 10};
    bool operator==(const Settings &) const = default;
  };

  // What this run started with (changes to these wait for a restart)
  struct BootSettings
  {
    int aspect = 1;          // ASPECT RATIO
    int precision = 0;       // SHADER PRECISION: the renderer picks its shader pack once, when it starts
    bool four_three = false; // ASPECT RATIO 4:3: the game runs in its own 4:3 mode
  };

  // From the cvars (command line / config), with the matching preset
  Settings FromFlags();

  // sst_settings.ini over `s`; false if there is no file (or nothing in it)
  bool Load(Settings &s);
  void Save(const Settings &s);

  // Sets the cvars the renderer and presenter read; the window (fullscreen, windowed size and shape) goes through the handler (SetWindowHandler)
  void Apply(const Settings &s);
  void SetWindowHandler(std::function<void(const sst::window::Request &)> handler);

  // All the rows a preset covers: shadows, bloom, court / model detail, reflections, resolution (at most what the monitor shows), render scale, anti-aliasing
  void ApplyPreset(Settings &s, int preset);

  // Left / right on a row (dir -1 / +1); the preset follows the rows it covers
  void Change(Settings &s, int row, int dir);

  std::string ValueText(const Settings &s, int row);

  // "preset MEDIUM, fullscreen OFF, ..." (log lines)
  std::string Describe(const Settings &s);

  // The pause menu's fonts have fewer glyphs: the row's label / value in the letters they have
  std::string PauseLabel(int row);
  std::string PauseValue(const Settings &s, int row);
  std::string PauseConfirmLabel(); // (phones: the pause VIDEO page's last row, CONFIRM)

  // The settings in use. Callers hold MenuMutex() (menu_internal.h)
  Settings &Current();
  BootSettings &Boot();

  // This RESOLUTION value fits on the monitor at the aspect ratio
  bool ResolutionFits(const Settings &s, int value);

  // ASPECT RATIO / SHADER PRECISION differ from what this run started with
  bool RestartNeeded();
}
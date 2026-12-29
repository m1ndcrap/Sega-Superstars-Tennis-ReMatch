// VIDEO settings

#include "menu/video_settings.h"
#include "menu/port_text.h"

#include "platform/cvars.h"
#include "platform/paths.h"
#include <rex/logging/log_category.h>

#include <SDL3/SDL_video.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <fstream>
#include <string>
#include <vector>

SST_CVAR(int32_t, resolution, 720, "Internal resolution in lines: 480, 720, 1080, 1440, 2160, at most what the monitor shows at the aspect ratio. Windowed it sets the window's size, and the internal resolution then follows the window (sst_window_resolution; VIDEO page)");
SST_CVAR(int32_t, render_scale, 100, "3D render scale in percent of the internal resolution, 50-100 (the UI stays at the internal resolution; VIDEO page)");
SST_CVAR(int32_t, shadow_size, 1024, "Shadow map size (SHADOW QUALITY, all shadows): 128-2048 (the game's is 1024; 3D textures stop at 2048 in D3D12; 0, from older settings, = 1024 with character shadows off; VIDEO page)");
SST_CVAR(bool, char_shadows, true, "(old: SHADOWS - sst_shadow_quality - replaced it) character / NPC shadows");
SST_CVAR(int32_t, shadow_quality, 3, "Shadows (VIDEO page SHADOWS): 0 off; 1 low - the players' and COM's only (no court, scenery or crowd / NPC shadows, the court a little darker); 2 medium - characters and NPCs, not the court's; 3 high - all");
SST_CVAR(int32_t, aa_type, 0, "Anti-aliasing: 0 off, 1 FXAA, 2 MSAA (VIDEO page)");
SST_CVAR(int32_t, aa_level, 4, "MSAA samples: 2, 4, 8 (VIDEO page)");
SST_CVAR(int32_t, aspect, 1, "Aspect ratio: 0 4:3, 1 16:9, 2 16:10, 3 21:9, 4 32:9 (VIDEO page)");
SST_CVAR_DECLARE(int32_t, thermal_mode); // (perf/thermal.cpp)
SST_CVAR(int32_t, fps_limit, 60, "Frame rate limit: 30 or 60 (VIDEO page)");
SST_CVAR(bool, vsync, true, "VSync (VIDEO page)");
SST_CVAR(int32_t, brightness, 50, "Brightness 0-100, 50 = the game's default (VIDEO page)");
SST_CVAR(bool, fullscreen, false, "Borderless fullscreen (VIDEO page)");
SST_CVAR(bool, bloom, true, "Bloom / glow (VIDEO page)");
SST_CVAR(bool, court_shadows, true, "(old: SHADOWS - sst_shadow_quality - replaced it) court shadows");
SST_CVAR(bool, fps_counter, false, "FPS counter in the top-left corner (VIDEO page)");
SST_CVAR_DECLARE(bool, fast_shaders);
SST_CVAR(int32_t, reflections, 1, "REFLECTIONS (VIDEO page): 1 ON, 0 OFF - materials without their highlights and reflections, courts and characters (flat, as in the PS2 / Wii versions; Eggman's glasses keep theirs)");
SST_CVAR(int32_t, model_detail, 2, "MODEL DETAIL (VIDEO page): 0 LOW - simpler court and character models, 1 MEDIUM - simpler court models, 2 HIGH - the Xbox 360's models (gpu/native/model_lod.h)");
SST_CVAR_DECLARE(int32_t, court_detail); // (game/court_detail.cpp) // SHADER PRECISION (gpu/native/shader_cache.cpp)

namespace sst::menu::video
{
  namespace
  {
    // What a row's list positions stand for
    constexpr int kShadowSizes[5] = {128, 256, 512, 1024, 2048};
    constexpr int kResolutions[5] = {480, 720, 1080, 1440, 2160};
    constexpr const char *kAspects[5] = {"4:3", "16:9", "16:10", "21:9", "32:9"};
    constexpr int kAaLevels[3] = {2, 4, 8};
    constexpr int RenderScalePercent(int v) { return 50 + 5 * v; }
    constexpr int BrightnessPercent(int v) { return 5 * v; }

    // Quality presets: the rows they set
    struct PresetRows
    {
      const char *name;
      int shadow_quality, shadows, bloom, court_detail, model_detail, reflections, resolution, render_scale, aa_type, aa_level;
    };

    constexpr PresetRows kPresets[kCustom] = {
        // SHADOWS, SHADOW RES, BLOOM, COURT DETAIL (3 VERY LOW, 1 LOW, 2 MEDIUM, 0 HIGH), MODEL DETAIL, REFLECTIONS, RESOLUTION, RENDER SCALE, ANTI-ALIASING
        {"VERY LOW", 0, 1, 0, 3, 0, 0, 1, 5, kAaOff, 1}, // no shadows, no crowd, 720p with the 3D at 75%
        {"LOW", 1, 2, 0, 1, 0, 0, 1, 10, kAaOff, 1},     // 720p; what a Galaxy Tab A9+ (Snapdragon 695) holds 60 fps with (run 064)
        {"MEDIUM", 2, 3, 1, 2, 1, 1, 2, 10, kFxaa, 1},   // 1080p, FXAA, simpler courts and scenery
        {"HIGH", 3, 3, 1, 0, 2, 1, 2, 10, kFxaa, 1},     // 1080p, FXAA, everything the Xbox 360 shows
        {"ULTRA", 3, 4, 1, 0, 2, 1, 4, 10, kMsaa, 1},    // 2160p (or the most the monitor shows), 2048 shadows, MSAA 4x
    };

    // A preset's RESOLUTION: at most what the monitor shows
    int PresetResolution(const Settings &s, const PresetRows &q)
    {
      int v = q.resolution;

      while (v > 0 && !ResolutionFits(s, v))
        --v;

      return v;
    }

    // The aspect ratio the window shows: the presenter's (4:3 picked after startup shows 16:9 until the restart, as the renderer does)
    float WindowAspect(const Settings &s, const BootSettings &boot)
    {
      const int aspect = boot.four_three ? 0 : s.v[kAspect] == 0 ? 1
                                                                 : s.v[kAspect];
      return AspectValue(aspect);
    }

    Settings g_current;
    BootSettings g_boot;
    std::function<void(const sst::window::Request &)> g_set_window;

    // The preset the rows match (CUSTOM if none). The monitor counts (PresetResolution) and isn't known yet when the settings load, so the page asks again
    int MatchPreset(const Settings &s)
    {
      for (int p = 0; p < kCustom; ++p)
      {
        const PresetRows &q = kPresets[p];

        if (s.v[kShadowQuality] != q.shadow_quality || (q.shadow_quality != 0 && s.v[kShadows] != q.shadows))
          continue; // (SHADOWS OFF: SHADOW RES doesn't matter)

        if (s.v[kBloom] != q.bloom || s.v[kCourtDetail] != q.court_detail || s.v[kModelDetail] != q.model_detail || s.v[kReflections] != q.reflections)
          continue;

        if (s.v[kRenderScale] != q.render_scale || s.v[kAaType] != q.aa_type || (q.aa_type == kMsaa && s.v[kAaLevel] != q.aa_level))
          continue;

        if (s.v[kResolution] == PresetResolution(s, q))
          return p;
      }

      return kCustom;
    }

    void UpdatePreset(Settings &s) { s.v[kPreset] = MatchPreset(s); }

    // The list position whose value is nearest
    int NearestIndex(const int *values, int n, int value)
    {
      int best = 0;

      for (int i = 0; i < n; ++i)
      {
        if (std::abs(values[i] - value) < std::abs(values[best] - value))
          best = i;
      }

      return best;
    }

    std::filesystem::path SettingsPath()
    {
      return sst::paths::DataDir() / "sst_settings.ini";
    }

    std::string Trim(const std::string &x)
    {
      const size_t a = x.find_first_not_of(" \t\r");
      const size_t b = x.find_last_not_of(" \t\r");
      return a == std::string::npos ? std::string() : x.substr(a, b - a + 1);
    }

    // In the letters the pause menu's fonts have: the row font (labels) A-Y without J/Q, 1-4, " ().?"; the value font also 0-9
    std::string PauseText(std::string text, bool digits)
    {
      std::string out;

      for (char c : text)
      {
        if (c >= 'a' && c <= 'z')
          c = char(c - 'a' + 'A');

        if (c == '-')
          c = ' ';

        if (c == ':')
          c = 'X'; // 16:9 -> 16X9

        const bool ok = (c >= 'A' && c <= 'Y' && c != 'J' && c != 'Q') || (c >= '1' && c <= '4') || (digits && c >= '0' && c <= '9') || c == ' ' || c == '(' || c == ')' || c == '.' || c == '?';

        if (ok)
          out += c;
      }

      return out;
    }
  }

  Settings &Current() { return g_current; }
  BootSettings &Boot() { return g_boot; }

  void SetWindowHandler(std::function<void(const sst::window::Request &)> handler) { g_set_window = std::move(handler); }

  Settings FromFlags()
  {
    Settings s;
    s.v[kResolution] = NearestIndex(kResolutions, 5, sst::cvars::resolution.Get());
    s.v[kRenderScale] = std::clamp((sst::cvars::render_scale.Get() - 50) / 5, 0, 10);
    // (older settings: shadow size 0 was SHADOWS OFF - now 1024 with character shadows off)
    const int shadow_size = sst::cvars::shadow_size.Get();
    s.v[kShadows] = NearestIndex(kShadowSizes, 5, shadow_size > 0 ? shadow_size : 1024);
    s.v[kShadowQuality] = std::clamp(sst::cvars::shadow_quality.Get(), 0, 3);
    s.v[kAaType] = std::clamp(sst::cvars::aa_type.Get(), 0, 2);
    s.v[kAaLevel] = NearestIndex(kAaLevels, 3, sst::cvars::aa_level.Get());
    s.v[kAspect] = std::clamp(sst::cvars::aspect.Get(), 0, 4);
    s.v[kFpsLimit] = sst::cvars::fps_limit.Get() <= 30 ? 0 : 1;
    s.v[kThermal] = std::clamp(sst::cvars::thermal_mode.Get(), 0, 2);
    s.v[kVSync] = sst::cvars::vsync.Get() ? 1 : 0;
    s.v[kBrightness] = std::clamp(sst::cvars::brightness.Get() / 5, 0, 20);
    s.v[kFullscreen] = sst::cvars::fullscreen.Get() ? 1 : 0;
    s.v[kBloom] = sst::cvars::bloom.Get() ? 1 : 0;
    s.v[kCourtDetail] = std::clamp(sst::cvars::court_detail.Get(), 0, 3);
    s.v[kModelDetail] = std::clamp(sst::cvars::model_detail.Get(), 0, 2);
    s.v[kReflections] = std::clamp(sst::cvars::reflections.Get(), 0, 1);
    s.v[kFpsCounter] = sst::cvars::fps_counter.Get() ? 1 : 0;
    s.v[kShaderPrecision] = sst::cvars::fast_shaders.Get() ? 1 : 0;
    UpdatePreset(s);
    return s;
  }

  bool Load(Settings &s)
  {
    std::ifstream f(SettingsPath());

    if (!f)
      return false;

    std::string line;
    bool any = false, quality = false;
    int old_char = -1, old_court = -1; // (older files: CHAR SHADOWS / COURT SHADOWS, before SHADOWS)

    while (std::getline(f, line))
    {
      const size_t eq = line.find('=');

      if (eq == std::string::npos || line[0] == '#' || line[0] == ';')
        continue;

      const std::string key = Trim(line.substr(0, eq));
      const int value = std::atoi(Trim(line.substr(eq + 1)).c_str());
      quality = quality || key == kRowInfo[kShadowQuality].key;

      if (key == "char_shadows")
        old_char = value ? 1 : 0;
      else if (key == "court_shadows")
        old_court = value ? 1 : 0;

      for (int r = 0; r < kRows; ++r)
      {
        if (key == kRowInfo[r].key)
        {
          s.v[r] = std::clamp(value, 0, kRowInfo[r].count - 1);
          any = true;
        }
      }
    }

    // (CHAR + COURT on: HIGH; CHAR alone: MEDIUM; neither: OFF; COURT alone has no level of its own: HIGH)
    if (!quality && (old_char >= 0 || old_court >= 0))
    {
      s.v[kShadowQuality] = old_court == 1 ? 3 : old_char == 0 ? 0
                                                               : 2;
      any = true;
    }

    UpdatePreset(s);
    return any;
  }

  void Save(const Settings &s)
  {
    // Lines this page does not own (e.g. "language = french", read by menu/language.cpp) are kept
    std::vector<std::string> others;
    {
      std::ifstream in(SettingsPath());
      std::string line;

      while (in && std::getline(in, line))
      {
        const size_t eq = line.find('=');

        if (eq == std::string::npos || line.empty() || line[0] == '#' || line[0] == ';')
          continue;

        const std::string key = Trim(line.substr(0, eq));
        bool ours = false;

        for (int r = 0; r < kRows; ++r)
          ours = ours || key == kRowInfo[r].key;

        ours = ours || key == "char_shadows" || key == "court_shadows"; // (SHADOWS took their place)

        if (!ours)
          others.push_back(Trim(line));
      }
    }

    std::ofstream f(SettingsPath(), std::ios::trunc);

    if (!f)
    {
      REXLOG_ERROR("[sst-menu] could not write {}", SettingsPath().string());
      return;
    }

    f << "# sst_rematch video settings (Options > Settings > VIDEO). Values are list\n"
         "# positions: preset (follows the others) 0 very low 1 low 2 medium 3 high 4 ultra 5 custom; shadow_resolution 0-4 = 128-2048;\n"
         "# shadow_quality 0 off 1 low (players / COM only) 2 medium (no court shadows) 3 high;\n"
         "# bloom 0 off 1 on; court_detail 0 high 1 low (as the PS2 version) 2 medium (low, the singles crowd on doubles / ball game courts) 3 very low (low, no crowd); model_detail 0 low (simpler court and characters) 1 medium (simpler court) 2 high;\n"
         "# reflections 0 off (flat materials) 1 on;\n"
         "# shader_precision 0 accurate 1 fast; resolution 0-4 = 480p 720p 1080p 1440p 2160p; aspect_ratio 0-4 = 4:3 16:9 16:10\n"
         "# 21:9 32:9; render_scale 0-10 = 50-100%; aa_type 0 off 1 FXAA 2 MSAA; aa_level\n"
         "# 0-2 = 2x 4x 8x; fps_limit 0 = 30, 1 = 60; thermal_mode 0 off, 1 resolution, 2 30 fps (phones); brightness 0-20 = 0-100.\n"
         "# language: auto (Windows display language), english, french, german, spanish, italian (restart to apply).\n";

    for (int r = 0; r < kRows; ++r)
      f << kRowInfo[r].key << " = " << s.v[r] << "\n";

    bool language = false;

    for (const std::string &line : others)
    {
      f << line << "\n";
      language = language || Trim(line.substr(0, line.find('='))) == "language";
    }

    if (!language)
      f << "language = auto\n";
  }

  void Apply(const Settings &s)
  {
    auto set = [](const char *name, const std::string &value)
    { sst::cvars::Set(name, value); };

    auto set_bool = [&](const char *name, int v)
    { set(name, v ? "true" : "false"); };

    set("sst_resolution", std::to_string(kResolutions[s.v[kResolution]]));
    set("sst_render_scale", std::to_string(RenderScalePercent(s.v[kRenderScale])));
    set("sst_shadow_size", std::to_string(kShadowSizes[s.v[kShadows]]));
    set("sst_aa_type", std::to_string(s.v[kAaType]));
    set("sst_aa_level", std::to_string(kAaLevels[s.v[kAaLevel]]));
    set("sst_aspect", std::to_string(s.v[kAspect]));
    set("sst_fps_limit", s.v[kFpsLimit] ? "60" : "30");
    set("sst_thermal_mode", std::to_string(s.v[kThermal]));
    set_bool("sst_vsync", s.v[kVSync]);
    set("sst_brightness", std::to_string(BrightnessPercent(s.v[kBrightness])));
    set_bool("sst_bloom", s.v[kBloom]);
    set("sst_shadow_quality", std::to_string(s.v[kShadowQuality]));
    set("sst_court_detail", std::to_string(s.v[kCourtDetail]));
    set("sst_model_detail", std::to_string(s.v[kModelDetail]));
    set("sst_reflections", std::to_string(s.v[kReflections]));
    set_bool("sst_fps_counter", s.v[kFpsCounter]);
    set_bool("sst_fast_shaders", s.v[kShaderPrecision]); // read when the renderer starts
    set_bool("sst_fullscreen", s.v[kFullscreen]);

    // The window: shaped like the picture the presenter shows (4:3 picked after startup shows 16:9 until the restart, as the renderer does), sized from RESOLUTION
    if (g_set_window)
    {
      sst::window::Request request;
      request.fullscreen = s.v[kFullscreen] != 0;
      request.lines = kResolutions[s.v[kResolution]];
      request.aspect = WindowAspect(s, g_boot);
      g_set_window(request);
    }
  }

  float PhoneScreenAspect()
  {
    if constexpr (!kPhone)
      return 0.0f;

    // The display's mode, long side over short side (the game runs landscape); kept once SDL has it
    static std::atomic<float> cached{0.0f};

    if (const float a = cached.load(std::memory_order_relaxed); a > 0.0f)
      return a;

    if (const SDL_DisplayID display = SDL_GetPrimaryDisplay())
    {
      if (const SDL_DisplayMode *mode = SDL_GetCurrentDisplayMode(display); mode && mode->w > 0 && mode->h > 0)
      {
        const float a = std::clamp(float(std::max(mode->w, mode->h)) / float(std::min(mode->w, mode->h)), 4.0f / 3.0f, 32.0f / 9.0f);
        cached.store(a, std::memory_order_relaxed);
        REXLOG_INFO("[sst-menu] screen {}x{}: aspect ratio {:.4f} ({:.2f}:9)", std::max(mode->w, mode->h), std::min(mode->w, mode->h), a, a * 9.0f);
        return a;
      }
    }

    return 19.5f / 9.0f; // (SDL not up yet: a modern phone's shape until it is)
  }

  float AspectValue(int aspect)
  {
    if constexpr (kPhone)
      return PhoneScreenAspect();

    static constexpr float kAspectValues[5] = {4.0f / 3.0f, 16.0f / 9.0f, 1.6f, 21.0f / 9.0f, 32.0f / 9.0f};
    return kAspectValues[std::clamp(aspect, 0, 4)];
  }

  void ApplyPreset(Settings &s, int preset)
  {
    const PresetRows &q = kPresets[preset];
    s.v[kShadowQuality] = q.shadow_quality;
    s.v[kShadows] = q.shadows;
    s.v[kBloom] = q.bloom;
    s.v[kCourtDetail] = q.court_detail;
    s.v[kModelDetail] = q.model_detail;
    s.v[kReflections] = q.reflections;
    s.v[kResolution] = PresetResolution(s, q);
    s.v[kRenderScale] = q.render_scale;
    s.v[kAaType] = q.aa_type;
    s.v[kAaLevel] = q.aa_level;
    s.v[kPreset] = preset;
  }

  void Change(Settings &s, int row, int dir)
  {
    if (row == kAaLevel && s.v[kAaType] != kMsaa)
      return; // only MSAA has levels

    const RowInfo &info = kRowInfo[row];
    const int count = row == kPreset ? int(kCustom) : info.count; // (CUSTOM is shown, not picked)
    int v = row == kPreset ? MatchPreset(s) : s.v[row];

    if (row == kPreset && v == kCustom)
      v = dir > 0 ? -1 : int(kCustom); // into VERY LOW (right) or ULTRA (left)

    // COURT DETAIL's values (0 HIGH, 1 LOW, 2 MEDIUM, 3 VERY LOW: LOW keeps the ini's 1) step in their shown order
    if (row == kCourtDetail)
    {
      static constexpr int kOrder[4] = {3, 1, 2, 0}; // VERY LOW, LOW, MEDIUM, HIGH
      int at = 0;

      for (int i = 0; i < 4; ++i)
      {
        if (kOrder[i] == v)
          at = i;
      }

      s.v[row] = kOrder[((at + dir) % 4 + 4) % 4];
      UpdatePreset(s);
      return;
    }

    v += dir;
    v = info.slider ? std::clamp(v, 0, count - 1) : (v + count) % count;

    // RESOLUTION: past the values the monitor can't show at the aspect ratio (if none fits, any goes)
    if (row == kResolution && !ResolutionFits(s, v))
    {
      for (int step = 1; step < count; ++step)
      {
        const int w = ((v + dir * step) % count + count) % count;

        if (ResolutionFits(s, w))
        {
          v = w;
          break;
        }
      }
    }

    if (row == kPreset)
    {
      ApplyPreset(s, v);
    }
    else
    {
      s.v[row] = v;
      UpdatePreset(s);
    }
  }

  std::string ValueText(const Settings &s, int row)
  {
    const int v = s.v[row];

    // Rows whose change waits for a restart show it
    auto restart = [](std::string text, bool changed)
    { return changed ? text + " (RESTART)" : text; };

    switch (row)
    {
    case kPreset:
    {
      const int preset = MatchPreset(s);
      return preset == kCustom ? "CUSTOM" : kPresets[preset].name;
    }

    case kFullscreen:

    case kBloom:

    case kReflections:

    case kFpsCounter:

    case kVSync:
      return v ? "ON" : "OFF";

    case kShadows:
      return std::to_string(kShadowSizes[std::clamp(v, 0, 4)]);

    case kShadowQuality:
      return v == 0 ? "OFF" : v == 1 ? "LOW"
                          : v == 2   ? "MEDIUM"
                                     : "HIGH";

    case kCourtDetail: // (from the next court)
      return v == 0 ? "HIGH" : v == 1 ? "LOW"
                           : v == 2   ? "MEDIUM"
                                      : "VERY LOW";

    case kModelDetail: // (at once)
      return v == 0 ? "LOW" : v == 1 ? "MEDIUM"
                                     : "HIGH";

    case kResolution:
      return std::to_string(kResolutions[v]) + "P";

    case kShaderPrecision: // the shaders and pipelines are made once per run
      return restart(v ? "FAST" : "ACCURATE", v != g_boot.precision);

    case kAspect: // layouts are set up as scenes load
      return restart(kAspects[v], v != g_boot.aspect);

    case kRenderScale:
      return std::to_string(RenderScalePercent(v)) + "%";

    case kAaType:
      return v == kAaOff ? "OFF" : v == kFxaa ? "FXAA"
                                              : "MSAA";

    case kAaLevel:
      return s.v[kAaType] == kMsaa ? std::to_string(kAaLevels[v]) + "X" : "N/A";

    case kFpsLimit:
      return v ? "60" : "30";

    case kThermal:
      return v == 2 ? "30 FPS" : v == 1 ? "RESOLUTION"
                                        : "OFF";

    case kBrightness:
      return std::to_string(BrightnessPercent(v));
    }

    return "";
  }

  std::string Describe(const Settings &s)
  {
    std::string out;

    for (int r = 0; r < kRows; ++r)
    {
      if (r)
        out += ", ";

      out += kRowInfo[r].key;
      out += ' ';
      out += ValueText(s, r);
    }

    return out;
  }

  // The pause menu's fonts (PauseMenu's language file): rows 0x54291604, values 0x2207B8BE. In the game's language when the fonts are known (port_text.h); else the English font's letters (PauseText)
  namespace
  {
    constexpr uint32_t kPauseLabelFont = 0x54291604, kPauseValueFont = 0x2207B8BE;

    std::string PauseFit(std::string text, uint32_t font, bool digits)
    {
      if (!sst::text::FontKnown(nullptr, "pausemenu", font))
        return PauseText(text, digits);

      for (char &c : text)
      {
        if (c >= 'a' && c <= 'z')
          c = char(c - 'a' + 'A');
      }

      // As PauseText: 16:9 -> 16X9, ANTI-ALIASING -> ANTI ALIASING when the font has no ':' / '-'
      if (!sst::text::HasChar(nullptr, "pausemenu", font, ':'))
        std::replace(text.begin(), text.end(), ':', 'X');

      if (!sst::text::HasChar(nullptr, "pausemenu", font, '-'))
        std::replace(text.begin(), text.end(), '-', ' ');

      return sst::text::Fit(nullptr, text, "pausemenu", font);
    }
  }

  std::string PauseLabel(int row)
  {
    if (row == kPreset)
      return PauseFit(sst::text::Tr("PRESET"), kPauseLabelFont, false); // (English: no Q in the font)

    return PauseFit(sst::text::Tr(kRowInfo[row].label), kPauseLabelFont, false);
  }

  std::string PauseConfirmLabel()
  {
    return PauseFit(sst::text::Tr("CONFIRM"), kPauseLabelFont, false);
  }

  std::string PauseValue(const Settings &s, int row)
  {
    if (row == kAaLevel && s.v[kAaType] != kMsaa)
      return PauseFit(sst::text::Tr("NONE"), kPauseValueFont, true);

    return PauseFit(sst::text::Tr(ValueText(s, row)), kPauseValueFont, true);
  }

  // Windowed and fullscreen alike: the picture is shown at the aspect ratio on this monitor, so nothing taller than it can show
  bool ResolutionFits(const Settings &s, int value)
  {
    const int max_lines = sst::window::MaxLines(WindowAspect(s, g_boot));
    return max_lines <= 0 || kResolutions[std::clamp(value, 0, 4)] <= max_lines || kResolutions[0] > max_lines;
  }

  // A new aspect ratio needs a restart (4:3 is the game's own mode, wide layouts are made as scenes load), and so does a new shader precision (the shader pack is picked at startup)
  bool RestartNeeded()
  {
    return g_current.v[kAspect] != g_boot.aspect || g_current.v[kShaderPrecision] != g_boot.precision;
  }
}
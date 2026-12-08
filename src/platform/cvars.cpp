// Port settings

#include "platform/cvars.h"

#include <rex/logging/log_category.h>
#include <rex/settings_registry.h>

#include <cstdlib>
#include <utility>

namespace sst::cvars
{
  namespace
  {
    // Legacy SDK v0.10 setting names
    constexpr std::pair<std::string_view, std::string_view> kSdkNames[] = {
        {"audio_maxqframes", "apu.max_queued_frames"},
        {"video_mode_width", "ui.video_mode_width"},
        {"video_mode_height", "ui.video_mode_height"},
        {"d3d12_adapter", "gpu.d3d12.adapter"},
        {"mnk_mode", "hid.mnk_mode"},
        {"input_backend", "hid.drivers"},
        {"fullscreen", "ui.fullscreen"},
    };

    // Legacy keyboard binding names (before v0.12)
    constexpr std::string_view kKeybindNames[] = {"keybind_a", "keybind_b", "keybind_x", "keybind_y", "keybind_left_shoulder", "keybind_right_shoulder", "keybind_left_trigger", "keybind_right_trigger", "keybind_lstick_press", "keybind_rstick_press", "keybind_back", "keybind_start", "keybind_dpad_up",
                                                  "keybind_dpad_down", "keybind_dpad_left", "keybind_dpad_right", "keybind_lstick_up", "keybind_lstick_down", "keybind_lstick_left", "keybind_lstick_right", "keybind_rstick_up", "keybind_rstick_down", "keybind_rstick_left", "keybind_rstick_right", "keybind_guide"};

    // Resolve legacy and unqualified names to their full setting names
    std::string FullName(std::string_view name)
    {
      if (name.find('.') != std::string_view::npos)
        return std::string(name);

      for (const auto &[old_name, new_name] : kSdkNames)
        if (name == old_name)
          return std::string(new_name);

      if (name.starts_with("keybind_"))
        return "hid." + std::string(name);

      if (name.starts_with("sst_"))
        name.remove_prefix(4);

      return "sst." + std::string(name);
    }
  }

  rex::SettingOwner &Owner()
  {
    static rex::SettingOwner owner("sst");
    return owner;
  }

  rex::Result<void> Register(rex::ISettingsRegistry &registry)
  {
    if (auto registered = registry.Register(Owner()); !registered)
      return registered;

    // Register legacy aliases for config files and command-line arguments
    for (rex::SettingBase *setting : Owner().GetOwnedSettings())
    {
      std::string_view name = setting->GetName();

      if (name.starts_with("sst."))
        name.remove_prefix(4);

      registry.AddAlias("sst_" + std::string(name), "sst." + std::string(name));
    }

    for (const auto &[old_name, new_name] : kSdkNames)
      if (old_name != "input_backend" && !registry.IsAlias(old_name))
        registry.AddAlias(old_name, new_name);

    for (std::string_view key : kKeybindNames)
      registry.AddAlias(key, "hid." + std::string(key));

    return rex::Ok();
  }

  std::string Text(std::string_view name)
  {
    auto setting = REX_SETTINGS().Find(FullName(name));
    return setting ? (*setting)->GetText() : std::string();
  }

  bool Bool(std::string_view name) { return Text(name) == "true"; }

  int32_t Int(std::string_view name)
  {
    const std::string text = Text(name);
    return int32_t(std::strtol(text.c_str(), nullptr, 10));
  }

  bool IsSet(std::string_view name)
  {
    auto setting = REX_SETTINGS().Find(FullName(name));
    return setting && (*setting)->GetLayer() != rex::SettingLayer::kDefault;
  }

  bool SetDefault(std::string_view name, std::string_view text)
  {
    auto result = REX_SETTINGS().SetText(rex::SettingLayer::kTitle, FullName(name), text);

    if (!result)
      REXLOG_WARN("[sst] setting {} = {} refused: {}", FullName(name), text, result.error().GetDescription());

    return bool(result);
  }

  bool Set(std::string_view name, std::string_view text)
  {
    auto result = REX_SETTINGS().SetText(FullName(name), text);

    if (!result)
      REXLOG_WARN("[sst] setting {} = {} refused: {}", FullName(name), text, result.error().GetDescription());

    return bool(result);
  }
}
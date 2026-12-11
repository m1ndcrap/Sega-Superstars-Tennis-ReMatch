// Port settings under the "sst" scope (sst.<name> or [sst] in sst_rematch.toml)

#pragma once

#include <rex/setting.h>

#include <cstdint>
#include <string>
#include <string_view>

namespace rex
{
  class ISettingsRegistry;
}

namespace sst::cvars
{
  // Shared owner for all SST_CVAR settings
  rex::SettingOwner &Owner();

  // Register settings at startup (App::OnConfigure)
  rex::Result<void> Register(rex::ISettingsRegistry &registry);

  // Read setting text by short, full, or legacy name
  std::string Text(std::string_view name);

  // Read typed values (false / 0 if missing)
  bool Bool(std::string_view name);
  int32_t Int(std::string_view name);

  // True if explicitly set beyond the default
  bool IsSet(std::string_view name);

  // Set a runtime value, overriding config and command-line values
  bool Set(std::string_view name, std::string_view text);

  // Set a title default, overridden by config and command-line values
  bool SetDefault(std::string_view name, std::string_view text);
}

// Define a port setting at global scope; read with .Get()
#define SST_CVAR(Type, name, default_value, help, ...)                                                        \
  namespace sst::cvars                                                                                        \
  {                                                                                                           \
    ::rex::Setting<Type> name{&::sst::cvars::Owner(), #name, default_value, help __VA_OPT__(, ) __VA_ARGS__}; \
  }

// Declare a setting defined elsewhere
#define SST_CVAR_DECLARE(Type, name)  \
  namespace sst::cvars                \
  {                                   \
    extern ::rex::Setting<Type> name; \
  }
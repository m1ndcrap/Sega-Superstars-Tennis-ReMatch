// Input: devices and players (devices.cpp), keyboard bindings (key_bindings.cpp)

#pragma once

#include <cstdint>
#include <memory>
#include <string>

namespace rex
{
  class IModule;
}

namespace sst::input
{
  enum class PromptStyle : uint32_t
  {
    kXbox = 0,
    kPlayStation = 1,
    kKeyboard = 2,
  };

  // SST's key layout and the keyboard's player (sst_keys.ini), as defaults: the config file and the command line win (App::OnConfigure)
  void ApplyDefaults();

  // The "sst" input driver's module (hid.drivers = sst): every player's pad is one device, merged from the SDK's pad drivers (SDL3, XInput), the keyboard and touch, so the port decides who plays on which slot
  rex::IModule &DriverModule();

  // Kind of device last used (any button, trigger or stick past the dead zone); before any input, the first pad connected (keyboard if none). --sst_prompts forces a style
  PromptStyle CurrentPromptStyle();

  // Count of Start / A presses on any device (keyboard: Enter, K, Esc), for skipping the intro
  uint32_t ConfirmPresses();

  // Esc on the keyboard: pause (START) in a match, back (B) in menus, QUIT on the main menu's category list
  void SetInMatch(bool in_match); // from the front-end's script starts (HUD scripts: match; menu scripts: not)
  bool InMatch();
  void MainMenuFrame(bool category_list); // every main menu frame: on its category list or not
  bool TitleScreenUp();
  void SetTitleScreen(bool up);           // the title screen ("startscreen") is up: a Start press from a device on another slot moves it to slot 1 first (the game's 1P must be the profile's slot)
  void PauseMenuFrame();                  // every frame the in-match pause menu reads input (Esc: back instead of pause)
  bool PauseMenuUp();                     // in a match, with the pause menu reading input (in the last 250 ms), or opening / fading out
  void PauseMenuNative(uint32_t id);                 // any native of the pause menu's script (its opening and fade-out too)
  void PauseMenuClosing();                // the pause menu's closing animation started
  int64_t PauseMenuLastNativeMs();        // (diagnostics) the pause script's last native but its wait loop's, and its id
  uint32_t PauseMenuLastNativeId();
  int64_t PauseMenuLastMs();              // steady clock ms the pause menu was last up (0: never)
  void SetDialogUp(bool up);              // the port's YES / NO box (Esc = B = NO)
  uint32_t EscapePresses();               // Esc presses counted on the main menu's category list

  // The title screen was left: the device that pressed Start there is the game's 1P (lightbar colours follow the game's player numbers)
  void MarkGameStarted();

  // Y presses on any device (the CONTROLS page opens KEY BINDINGS with Y)
  uint32_t YPresses();

  // CONTROLS > KEY BINDINGS: rows 0..KeyBindingCount()-1: KEYBOARD PLAYER (shared with 1P / separate), then the bindings (Y on the page: ResetKeyBindings). Saved to sst_keys.ini next to the exe
  int KeyBindingCount();
  const char *KeyBindingLabel(int row);
  std::string KeyBindingValue(int row); // "PRESS A KEY" while the row waits for a key
  bool KeyBindingToggle(int row);       // KEYBOARD PLAYER: switches it (false: not that row)
  void BeginKeyCapture(int row);        // the next key pressed (Esc: cancel) becomes the row's binding
  int PollKeyCapture();                 // every frame: 1 bound, 2 cancelled (redraw), 0 nothing new
  bool KeyCaptureActive();              // waiting for a key or for its release: menu input is ignored
  void ResetKeyBindings();

  // Bumped whenever CurrentPromptStyle() changes
  uint32_t PromptStyleGeneration();

  const char *PromptStyleName(PromptStyle style);
}
// The port's menu changes (VIDEO page, QUIT, CONTROLS, wide layouts, ...) at startup; menu_internal.h lists the parts

#pragma once

#include "window/window_fit.h"

#include <cstdint>
#include <functional>
#include <string>

namespace sst::menu
{
    // Loads sst_settings.ini (if present) and applies it. 'set_window' switches borderless fullscreen and sizes the window; 'request_quit' closes the game (after a restart has launched). Call once at startup
    void Initialize(std::function<void(const sst::window::Request &)> set_window, std::function<void()> request_quit);

    // Before the SDK starts (App::OnConfigure): the video mode the game sees at boot (1280x1024 for ASPECT RATIO 4:3, from sst_settings.ini)
    void ConfigureVideoMode();

    // The GPU, once known: on the first boot (no sst_settings.ini yet) picks the quality preset from its video memory and saves the settings
    void OnGpuDetected(uint64_t video_memory_mb, const std::string &name);

    // ASPECT RATIO 4:3 at startup: the game runs in its own 4:3 mode (4:3 menus and HUD, 1280x1024 frame) until the next restart. Valid after Initialize
    bool NativeFourThree();
}
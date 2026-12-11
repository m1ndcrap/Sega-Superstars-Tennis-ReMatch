// Windowed: shaped to the chosen aspect ratio, resizable (the aspect stays locked while dragging), and the internal resolution follows its size. For both fullscreen and windows, the monitor's size limits RESOLUTION on the VIDEO page

#pragma once

namespace rex::ui
{
  class IUISystem;
}

namespace sst::window
{
  // What the VIDEO settings ask of the window
  struct Request
  {
    bool fullscreen = false;
    int lines = 720;             // RESOLUTION: the windowed picture's height in pixels when this (or the aspect) changes
    float aspect = 16.0f / 9.0f; // the aspect ratio the picture is shown at
  };

  // UI thread: puts the window in or out of borderless fullscreen and reads its monitor's size. Windowed: locks dragging to 'aspect' and, when the resolution or aspect changed (or never sized), sizes and centres the window to fit the screen
  void Apply(rex::ui::IUISystem &ui, const Request &request);

  // The internal resolution in lines while windowed with sst_window_resolution on like the height of the picture in the window (the window less any letterbox), once the size has stayed the same for a moment (no new targets every frame of a drag) or else 0 (RESOLUTION applies).
  int RenderLines();

  // Any thread: the tallest picture (lines) at 'aspect' the window's monitor can show (its height, or width / aspect when less), so the VIDEO page can grey out RESOLUTION values that don't fit. 0: monitor not known yet
  int MaxLines(float aspect);
}
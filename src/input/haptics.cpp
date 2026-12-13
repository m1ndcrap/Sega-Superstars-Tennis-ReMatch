// The phone's vibration (iOS: Core Haptics, loaded with dlopen, called through objc_msgSend; Android: the vibrator as SDL's haptic device) for the game's rumble on touch controls: one continuous haptic following the motors' intensity. Elsewhere: nothing.

#include "input/haptics.h"

#include "platform/cvars.h"
#include <rex/logging/log_category.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <mutex>

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

SST_CVAR(bool, touch_haptics, true, "Touch controls: the game's rumble plays on the phone's own vibration (iOS Core Haptics, Android's vibrator) while no controller is connected");

#if defined(__APPLE__) && TARGET_OS_IPHONE

#include <dlfcn.h>
#include <objc/message.h>
#include <objc/runtime.h>

extern "C" void *objc_autoreleasePoolPush(void);
extern "C" void objc_autoreleasePoolPop(void *);

namespace sst::input::haptics
{
  namespace
  {
    using Id = void *;

    template <typename R, typename... Args>
    R Send(Id object, const char *selector, Args... args)
    {
      return reinterpret_cast<R (*)(Id, SEL, Args...)>(objc_msgSend)(object, sel_registerName(selector), args...);
    }

    Id Class(const char *name)
    {
      return reinterpret_cast<Id>(objc_getClass(name));
    }

    Id New(const char *name)
    {
      Id c = Class(name);
      return c ? Send<Id>(c, "alloc") : nullptr;
    }

    Id String(const char *s)
    {
      return Send<Id>(Class("NSString"), "stringWithUTF8String:", s);
    }

    // Core Haptics' string constants (from the framework; their values as the fallback)
    Id Constant(void *framework, const char *symbol, const char *value)
    {
      if (framework)
      {
        if (Id *p = reinterpret_cast<Id *>(dlsym(framework, symbol)); p && *p)
          return *p;
      }

      return String(value);
    }

    Id Array(Id *objects, unsigned long count)
    {
      return Send<Id>(Class("NSArray"), "arrayWithObjects:count:", objects, count);
    }

    void Release(Id object)
    {
      if (object)
        Send<void>(object, "release");
    }

    std::mutex g_mutex;
    bool g_tried = false, g_supported = false;
    void *g_framework = nullptr;
    Id g_engine = nullptr, g_player = nullptr;
    bool g_playing = false;
    float g_level = 0;
    Id g_continuous = nullptr, g_intensity = nullptr, g_sharpness = nullptr, g_intensity_control = nullptr;

    bool Failed(Id error, const char *what)
    {
      if (!error)
        return false;

      Id text = Send<Id>(error, "localizedDescription");
      const char *c = text ? Send<const char *>(text, "UTF8String") : nullptr;
      REXLOG_WARN("[sst-input] haptics: {} failed: {}", what, c ? c : "?");
      return true;
    }

    void DropLocked()
    {
      Release(g_player);
      Release(g_engine);
      g_player = g_engine = nullptr;
      g_playing = false;
    }

    // The engine and the looping continuous haptic (intensity 1, scaled by the dynamic intensity control); false: none
    bool ReadyLocked()
    {
      if (!g_tried)
      {
        g_tried = true;
        g_framework = dlopen("/System/Library/Frameworks/CoreHaptics.framework/CoreHaptics", RTLD_NOW);
        Id engine_class = Class("CHHapticEngine");
        Id caps = engine_class ? Send<Id>(engine_class, "capabilitiesForHardware") : nullptr;
        g_supported = caps && Send<bool>(caps, "supportsHaptics");
        g_continuous = Constant(g_framework, "CHHapticEventTypeHapticContinuous", "HapticContinuous");
        g_intensity = Constant(g_framework, "CHHapticEventParameterIDHapticIntensity", "HapticIntensity");
        g_sharpness = Constant(g_framework, "CHHapticEventParameterIDHapticSharpness", "HapticSharpness");
        g_intensity_control = Constant(g_framework, "CHHapticDynamicParameterIDHapticIntensityControl", "HapticIntensityControl");

        for (Id s : {g_continuous, g_intensity, g_sharpness, g_intensity_control})
          if (s)
            Send<Id>(s, "retain");

        REXLOG_INFO("[sst-input] haptics: Core Haptics {}", g_supported ? "available (the touch controls' rumble)" : "not available on this device");
      }

      if (!g_supported)
        return false;

      if (g_engine && g_player)
        return true;

      DropLocked();
      Id error = nullptr;
      g_engine = Send<Id>(New("CHHapticEngine"), "initAndReturnError:", &error);

      if (!g_engine || Failed(error, "making the engine"))
        return DropLocked(), false;

      Send<void>(g_engine, "setPlaysHapticsOnly:", true);
      Send<void>(g_engine, "setAutoShutdownEnabled:", true);
      Send<bool>(g_engine, "startAndReturnError:", &error);

      if (Failed(error, "starting the engine"))
        return DropLocked(), false;

      Id parameters[2] = {Send<Id>(New("CHHapticEventParameter"), "initWithParameterID:value:", g_intensity, 1.0f),
                          Send<Id>(New("CHHapticEventParameter"), "initWithParameterID:value:", g_sharpness, 0.35f)};
      Id event = Send<Id>(New("CHHapticEvent"), "initWithEventType:parameters:relativeTime:duration:", g_continuous, Array(parameters, 2), 0.0, 30.0);
      Id events[1] = {event};
      Id pattern = event ? Send<Id>(New("CHHapticPattern"), "initWithEvents:parameters:error:", Array(events, 1), Array(nullptr, 0), &error) : nullptr;
      Release(parameters[0]);
      Release(parameters[1]);
      Release(event);

      if (!pattern || Failed(error, "making the pattern"))
        return Release(pattern), DropLocked(), false;

      g_player = Send<Id>(g_engine, "createAdvancedPlayerWithPattern:error:", pattern, &error);
      Release(pattern);

      if (!g_player || Failed(error, "making the player"))
        return g_player = nullptr, DropLocked(), false;

      Send<Id>(g_player, "retain");
      Send<void>(g_player, "setLoopEnabled:", true);
      return true;
    }

    void SetLocked(float level)
    {
      for (int attempt = 0; attempt < 2; ++attempt)
      {
        if (!ReadyLocked())
          return;

        Id error = nullptr;

        if (level <= 0.0f)
        {
          if (g_playing)
            Send<bool>(g_player, "stopAtTime:error:", 0.0, &error);

          g_playing = false;
        }
        else
        {
          Id control = Send<Id>(New("CHHapticDynamicParameter"), "initWithParameterID:value:relativeTime:", g_intensity_control, level, 0.0);
          Id controls[1] = {control};
          Send<bool>(g_player, "sendParameters:atTime:error:", Array(controls, 1), 0.0, &error);
          Release(control);

          if (!error && !g_playing)
          {
            Send<bool>(g_player, "startAtTime:error:", 0.0, &error);
            g_playing = !error;
          }
        }

        // The engine stops when the app goes to the background
        if (!Failed(error, "playing"))
          return;

        DropLocked();
      }
    }
  }

  void Set(float low, float high)
  {
    // Both motors as one: the stronger, the big motor's weight a little less (it is the softer rumble)
    float level = std::clamp(std::max(low * 0.85f, high), 0.0f, 1.0f);

    if (!sst::cvars::touch_haptics.Get())
      level = 0;

    std::lock_guard lock(g_mutex);

    // Only changes worth a call: the game re-sends the same speeds every frame
    if (std::fabs(level - g_level) < 0.04f && (level > 0) == (g_level > 0))
      return;

    g_level = level;
    void *pool = objc_autoreleasePoolPush();
    SetLocked(level);
    objc_autoreleasePoolPop(pool);
  }
}

#elif defined(__ANDROID__)

#include <SDL3/SDL_haptic.h>
#include <SDL3/SDL_init.h>

#include <string>

namespace sst::input::haptics
{
  namespace
  {
    std::mutex g_mutex;
    bool g_tried = false;
    SDL_Haptic *g_haptic = nullptr;
    float g_level = 0.0f;

    // The phone's vibrator: SDL's haptic device that isn't a controller's
    bool ReadyLocked()
    {
      if (g_tried)
        return g_haptic != nullptr;

      g_tried = true;

      if (!SDL_InitSubSystem(SDL_INIT_HAPTIC))
      {
        REXLOG_INFO("[sst-input] haptics: {}", SDL_GetError());
        return false;
      }

      int count = 0;

      if (SDL_HapticID *ids = SDL_GetHaptics(&count))
      {
        for (int i = 0; i < count && !g_haptic; ++i)
        {
          SDL_Haptic *h = SDL_OpenHaptic(ids[i]);

          if (h && SDL_InitHapticRumble(h))
            g_haptic = h;
          else if (h)
            SDL_CloseHaptic(h);
        }

        SDL_free(ids);
      }

      REXLOG_INFO("[sst-input] haptics: {}", g_haptic ? std::string("the phone's vibrator (") + (SDL_GetHapticName(g_haptic) ? SDL_GetHapticName(g_haptic) : "") + ")" : std::string("no vibrator"));
      return g_haptic != nullptr;
    }
  }

  void Set(float low, float high)
  {
    // Both motors as one: the stronger, the big motor's weight a little less (it is the softer rumble)
    float level = std::clamp(std::max(low * 0.85f, high), 0.0f, 1.0f);

    if (!sst::cvars::touch_haptics.Get())
      level = 0;

    std::lock_guard lock(g_mutex);

    // Only changes worth a call: the game re-sends the same speeds every frame
    if (std::fabs(level - g_level) < 0.04f && (level > 0) == (g_level > 0))
      return;

    g_level = level;

    if (!ReadyLocked())
      return;

    // A long one-shot at the new strength, replaced at the next change (the game ends a rumble with zero speeds)
    if (level > 0.0f)
      SDL_PlayHapticRumble(g_haptic, level, 4000);
    else
      SDL_StopHapticRumble(g_haptic);
  }
}

#else

namespace sst::input::haptics
{
  void Set(float, float) {}
}

#endif
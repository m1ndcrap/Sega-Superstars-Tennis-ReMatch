// SST input driver: merge pads, keyboard and touch by player slot; manage prompts and Esc.

#include "input/controls.h"
#include "input/input_internal.h"
#include "input/lightbar.h"
#include "input/touch_controls.h"

#include "platform/cvars.h"
#include <rex/driver_context.h>
#include <rex/driver_module.h>
#include <rex/driver_registration.h>
#include <rex/hid/input_driver.h>
#include <rex/hid/input_system.h>
#include <rex/logging/log_category.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <format>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

SST_CVAR(std::string, prompts, "auto", "Button prompts: auto (the device used last), xbox, playstation or keyboard");
SST_CVAR(std::string, keyboard_player, "shared", "Keyboard's player: shared (1P, together with the first pad), separate (1P on its own, pads 2P-4P; also set in CONTROLS > KEY BINDINGS) or 1-4");
SST_CVAR(bool, keyboard, true, "The keyboard plays (SST's layout, CONTROLS > KEY BINDINGS)");
SST_CVAR(std::string, pad_driver, "sdl3", "The SDK's pad driver the port reads: sdl3, or xinput (Windows: XInput pads only)", rex::kInitOnly);

namespace sst::input
{
  namespace
  {
    using rex::hid::PadState;

    constexpr uint32_t kPlayers = 4;

    enum class Kind : uint8_t
    {
      kNone,
      kKeyboard,
      kPlayStation,
      kXbox
    };

    // Keyboard / touch device keys (pads: driver << 48 | id)
    constexpr uint64_t kKeyboardKey = ~0ull, kTouchKey = ~0ull - 1;

    std::mutex g_mutex;
    std::unordered_map<uint64_t, Kind> g_kinds; // Connected device types
    std::vector<uint64_t> g_pad_order;          // Pad connection order
    std::atomic<uint32_t> g_last_used{uint32_t(Kind::kNone)};
    std::atomic<uint32_t> g_generation{0};
    std::atomic<uint32_t> g_confirm_presses{0};
    std::atomic<uint32_t> g_y_presses{0};
    std::atomic<uint64_t> g_last_confirm_device{0}; // Last Start / A device
    std::atomic<int> g_primary_user{-1};
    std::atomic<bool> g_title{false};        // Title screen active
    std::atomic<uint64_t> g_title_device{0}; // Title screen Start device (profile slot 0)
    std::atomic<uint32_t> g_style{uint32_t(PromptStyle::kKeyboard)};
    rex::IInterfaceFactory *g_factory = nullptr;
    rex::hid::IInputSystem *g_input = nullptr;

    // Esc handling
    std::atomic<bool> g_in_match{false};
    std::atomic<int64_t> g_main_menu_beat{0}; // Last category-list frame (steady clock ms; 0: none)
    std::atomic<bool> g_dialog_up{false};
    std::atomic<int64_t> g_pause_beat{0};   // Last pause menu frame (steady clock ms)
    std::atomic<int64_t> g_pause_native{0}; // Last pause native outside the wait loop (steady clock ms)
    std::atomic<uint32_t> g_pause_native_id{0};
    std::atomic<int64_t> g_pause_closing{0}; // CONTINUE closing animation start
    constexpr int64_t kPauseFadeMs = 250;    // Pause animation grace period
    std::atomic<uint32_t> g_escape_presses{0};

    int64_t NowMs()
    {
      return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    enum class EscapeMode : uint8_t
    {
      kBack,    // B: menus
      kPause,   // START: in a match
      kMainMenu // Main menu QUIT, no button (native 0x53:17)
    };

    EscapeMode CurrentEscapeMode()
    {
      if (g_dialog_up.load())
        return EscapeMode::kBack; // B = NO in confirmation dialogs

      if (const int64_t beat = g_main_menu_beat.load(); beat && NowMs() - beat < 250)
        return EscapeMode::kMainMenu;

      if (!g_in_match.load())
        return EscapeMode::kBack;

      // Esc pauses a match or closes the pause menu
      if (const int64_t beat = g_pause_beat.load(); beat && NowMs() - beat < 250)
        return EscapeMode::kBack;

      return EscapeMode::kPause;
    }

    Kind KindOf(const rex::hid::PadDevice &pad)
    {
      using rex::hid::PadType;
      const PadType type = pad.info.type;

      if (type == PadType::kPS3 || type == PadType::kPS4 || type == PadType::kPS5 || pad.info.vendor == 0x054C || pad.identity.vendor == 0x054C)
        return Kind::kPlayStation;

      const std::string name = Lower(pad.name);

      for (const char *k : {"dualsense", "dualshock", "playstation", "sony", "ps3", "ps4", "ps5"})
      {
        if (name.find(k) != std::string::npos)
          return Kind::kPlayStation;
      }

      return Kind::kXbox;
    }

    PromptStyle StyleFor(Kind k)
    {
      return k == Kind::kPlayStation ? PromptStyle::kPlayStation : k == Kind::kXbox ? PromptStyle::kXbox
                                                                                    : PromptStyle::kKeyboard;
    }

    // Update prompt style with g_mutex held
    void Update()
    {
      PromptStyle style;
      const std::string forced = Lower(sst::cvars::prompts.Get());

      if (forced == "xbox")
      {
        style = PromptStyle::kXbox;
      }
      else if (forced == "playstation" || forced == "ps")
      {
        style = PromptStyle::kPlayStation;
      }
      else if (forced == "keyboard")
      {
        style = PromptStyle::kKeyboard;
      }
      else if (const Kind used = Kind(g_last_used.load()); used != Kind::kNone)
      {
        style = StyleFor(used);
      }
      else
      {
        style = PromptStyle::kKeyboard;

        for (uint64_t id : g_pad_order)
        {
          if (auto it = g_kinds.find(id); it != g_kinds.end())
          {
            style = StyleFor(it->second);
            break;
          }
        }
      }

      if (g_style.exchange(uint32_t(style)) != uint32_t(style))
      {
        g_generation.fetch_add(1);
        REXLOG_INFO("[sst-input] button prompts: {}", PromptStyleName(style));
      }
    }

    // Keyboard pad using SDK key names and modifier chords (hid.keybind_*)
    class KeyboardPad
    {
    public:
      PadState Read()
      {
        PadState pad;

        if (!g_input || !WindowFocused())
          return pad;

        Refresh();
        int lx = 0, ly = 0, rx = 0, ry = 0;

        for (const Binding &b : bindings_)
        {
          if (!Down(b))
            continue;

          pad.buttons = uint16_t(pad.buttons | b.button);

          switch (b.axis)
          {
          case kLeftTrigger:
            pad.left_trigger = 255;
            break;

          case kRightTrigger:
            pad.right_trigger = 255;
            break;

          case kLeftUp:
            ++ly;
            break;

          case kLeftDown:
            --ly;
            break;

          case kLeftLeft:
            --lx;
            break;

          case kLeftRight:
            ++lx;
            break;

          case kRightUp:
            ++ry;
            break;

          case kRightDown:
            --ry;
            break;

          case kRightLeft:
            --rx;
            break;

          case kRightRight:
            ++rx;
            break;

          default:
            break;
          }
        }

        auto axis = [](int v)
        { return int16_t(v > 0 ? 32767 : v < 0 ? -32768
                                               : 0); };
        pad.thumb_lx = axis(lx);
        pad.thumb_ly = axis(ly);
        pad.thumb_rx = axis(rx);
        pad.thumb_ry = axis(ry);
        return pad;
      }

    private:
      enum Axis : uint8_t
      {
        kNoAxis,
        kLeftTrigger,
        kRightTrigger,
        kLeftUp,
        kLeftDown,
        kLeftLeft,
        kLeftRight,
        kRightUp,
        kRightDown,
        kRightLeft,
        kRightRight,
      };

      struct Chord
      {
        uint16_t key = 0;
        bool shift = false, ctrl = false, alt = false;
      };

      struct Binding
      {
        const char *setting;
        uint16_t button;
        Axis axis;
        std::string text;
        std::vector<Chord> chords;
      };

      static bool Down(const Binding &b)
      {
        using rex::VirtualKey;

        for (const Chord &c : b.chords)
        {
          if (KeyDown(c.key) && (!c.shift || KeyDown(uint32_t(VirtualKey::kShift))) && (!c.ctrl || KeyDown(uint32_t(VirtualKey::kControl))) && (!c.alt || KeyDown(uint32_t(VirtualKey::kMenu))))
            return true;
        }

        return false;
      }

      // Reparse changed bindings
      void Refresh()
      {
        for (Binding &b : bindings_)
        {
          std::string text = sst::cvars::Text(b.setting);

          if (text == b.text && !b.chords.empty())
            continue;

          b.text = std::move(text);
          b.chords.clear();
          size_t start = 0;

          while (start <= b.text.size())
          {
            const size_t comma = std::min(b.text.find(',', start), b.text.size());
            std::string part = b.text.substr(start, comma - start);
            start = comma + 1;
            Chord c;

            for (size_t plus; (plus = part.find('+')) != std::string::npos && plus + 1 < part.size();)
            {
              const std::string mod = Lower(part.substr(0, plus));
              c.shift |= mod == "shift";
              c.ctrl |= mod == "ctrl" || mod == "control";
              c.alt |= mod == "alt";
              part = part.substr(plus + 1);
            }

            c.key = part.empty() ? 0 : uint16_t(g_input->ParseVirtualKey(part));

            if (c.key)
              b.chords.push_back(c);
          }
        }
      }

      std::vector<Binding> bindings_ = {
          {"keybind_a", rex::hid::kPadA, kNoAxis},
          {"keybind_b", rex::hid::kPadB, kNoAxis},
          {"keybind_x", rex::hid::kPadX, kNoAxis},
          {"keybind_y", rex::hid::kPadY, kNoAxis},
          {"keybind_left_shoulder", rex::hid::kPadLeftShoulder, kNoAxis},
          {"keybind_right_shoulder", rex::hid::kPadRightShoulder, kNoAxis},
          {"keybind_left_trigger", 0, kLeftTrigger},
          {"keybind_right_trigger", 0, kRightTrigger},
          {"keybind_lstick_press", rex::hid::kPadLeftThumb, kNoAxis},
          {"keybind_rstick_press", rex::hid::kPadRightThumb, kNoAxis},
          {"keybind_back", rex::hid::kPadBack, kNoAxis},
          {"keybind_start", rex::hid::kPadStart, kNoAxis},
          {"keybind_guide", rex::hid::kPadGuide, kNoAxis},
          {"keybind_dpad_up", rex::hid::kPadDPadUp, kNoAxis},
          {"keybind_dpad_down", rex::hid::kPadDPadDown, kNoAxis},
          {"keybind_dpad_left", rex::hid::kPadDPadLeft, kNoAxis},
          {"keybind_dpad_right", rex::hid::kPadDPadRight, kNoAxis},
          {"keybind_lstick_up", 0, kLeftUp},
          {"keybind_lstick_down", 0, kLeftDown},
          {"keybind_lstick_left", 0, kLeftLeft},
          {"keybind_lstick_right", 0, kLeftRight},
          {"keybind_rstick_up", 0, kRightUp},
          {"keybind_rstick_down", 0, kRightDown},
          {"keybind_rstick_left", 0, kRightLeft},
          {"keybind_rstick_right", 0, kRightRight},
      };
    };

    bool IsNeutral(const PadState &p)
    {
      constexpr int kDead = 8000;
      return !p.buttons && p.left_trigger < 30 && p.right_trigger < 30 && std::abs(p.thumb_lx) < kDead && std::abs(p.thumb_ly) < kDead && std::abs(p.thumb_rx) < kDead && std::abs(p.thumb_ry) < kDead;
    }

    // Merge buttons and take the strongest trigger / stick input
    void Merge(PadState &into, const PadState &from)
    {
      auto far = [](int16_t a, int16_t b)
      { return std::abs(int(b)) > std::abs(int(a)) ? b : a; };
      into.buttons = uint16_t(into.buttons | from.buttons);
      into.left_trigger = std::max(into.left_trigger, from.left_trigger);
      into.right_trigger = std::max(into.right_trigger, from.right_trigger);
      into.thumb_lx = far(into.thumb_lx, from.thumb_lx);
      into.thumb_ly = far(into.thumb_ly, from.thumb_ly);
      into.thumb_rx = far(into.thumb_rx, from.thumb_rx);
      into.thumb_ry = far(into.thumb_ry, from.thumb_ry);
    }

    void PromoteDevice(uint64_t key);

    // One virtual pad per player (id = slot + 1, XInput slot = slot)
    class SstInputDriver final : public rex::hid::IInputDriver
    {
    public:
      std::string_view GetName() const override { return "sst"; }

      rex::Result<void> Initialize(rex::IDriverContext &context) override
      {
        // Load the SDK pad driver registered by App::OnModules
        const std::string wanted = Lower(sst::cvars::pad_driver.Get());

        if (g_factory)
        {
          for (rex::IDriverModule *module : g_factory->FindAll<rex::IDriverModule>())
          {
            for (const rex::DriverRegistration &r : module->GetDrivers())
            {
              if (r.type != rex::DriverType::kInput || r.name != wanted)
                continue;

              std::unique_ptr<rex::IDriver> driver = r.create();

              if (auto started = driver->Initialize(context); !started)
              {
                REXLOG_WARN("[sst-input] the {} pad driver didn't start: {}", wanted, started.error().message);
                continue;
              }

              inner_.emplace_back(static_cast<rex::hid::IInputDriver *>(driver.release()));
            }
          }
        }

        if (inner_.empty())
          REXLOG_WARN("[sst-input] no pad driver ({}): keyboard{} only", wanted, touch::Supported() ? " and touch" : "");

        touch_ = touch::Start();
        std::lock_guard lock(g_mutex);
        Update();
        return rex::Ok();
      }

      void Shutdown() override
      {
        for (auto it = inner_.rbegin(); it != inner_.rend(); ++it)
          (*it)->Shutdown();

        inner_.clear();
      }

      uint64_t GetDeviceRevision() const override
      {
        // Track touch availability and keyboard setting changes
        const bool touch = touch_ && touch::Active(), keyboard = sst::cvars::keyboard.Get();

        if (touch != touch_active_.exchange(touch) || keyboard != keyboard_on_.exchange(keyboard))
          ++revision_;

        uint64_t revision = revision_.load();

        for (const auto &driver : inner_)
          revision += driver->GetDeviceRevision();

        return revision;
      }

      void EnumerateDevices(std::vector<rex::hid::PadDevice> &out) override
      {
        std::lock_guard lock(mutex_);
        sources_.clear();
        std::vector<rex::hid::PadDevice> pads;

        for (size_t d = 0; d < inner_.size(); ++d)
        {
          pads.clear();
          inner_[d]->EnumerateDevices(pads);

          for (rex::hid::PadDevice &pad : pads)
          {
            Source s;
            s.driver = d;
            s.key = uint64_t(d) << 48 ^ pad.id.value;
            s.kind = KindOf(pad);
            s.pad = std::move(pad);
            sources_.push_back(std::move(s));
          }
        }

        Track();

        if (sst::cvars::keyboard.Get())
          sources_.push_back({Source::kKeyboard, 0, kKeyboardKey, Kind::kKeyboard, {.name = "Keyboard"}});

        if (touch_ && touch::Active())
          sources_.push_back({Source::kTouch, 0, kTouchKey, Kind::kPlayStation, {.name = "Touch Controls (DualSense)"}});

        AssignLocked();

        for (uint32_t u = 0; u < kPlayers; ++u)
        {
          if (users_[u].empty())
            continue;

          rex::hid::PadDevice device;
          device.id = {u + 1};
          device.identity.xinput_slot = int32_t(u);
          device.identity.serial = std::format("sst-player-{}", u + 1);

          for (size_t i : users_[u])
          {
            const Source &s = sources_[i];
            device.name += (device.name.empty() ? "" : " + ") + s.pad.name;

            if (s.type == Source::kPad && device.info.type == rex::hid::PadType::kUnknown)
              device.info = s.pad.info;
          }

          out.push_back(std::move(device));
        }
      }

      rex::Result<PadState> GetDeviceState(rex::hid::PadDeviceID id) override
      {
        std::unique_lock lock(mutex_);
        const uint32_t slot = uint32_t(id.value - 1);

        if (slot >= kPlayers || users_[slot].empty())
          return rex::Err<PadState>(rex::ErrorCategory::kNotFound, "the pad disconnected");

        PadState merged;
        bool any = false;
        std::vector<uint64_t> promote;

        for (size_t i : users_[slot])
        {
          const Source &s = sources_[i];
          PadState state;

          if (s.type == Source::kPad)
          {
            auto read = inner_[s.driver]->GetDeviceState(s.pad.id);

            if (!read)
              continue;

            state = *read;
          }
          else if (s.type == Source::kKeyboard)
          {
            state = keyboard_.Read();
          }
          else if (!touch::ReadPad(state))
          {
            continue;
          }

          if (Watch(s, state))
            promote.push_back(s.key);

          if (!any)
            merged = state;
          else
            Merge(merged, state);

          any = true;
        }

        lock.unlock();

        for (uint64_t key : promote)
          PromoteDevice(key);

        if (!any)
          return rex::Err<PadState>(rex::ErrorCategory::kNotFound, "the pad disconnected");

        return merged;
      }

      rex::Result<rex::hid::PadCapabilities> GetDeviceCapabilities(rex::hid::PadDeviceID id) override
      {
        std::lock_guard lock(mutex_);
        const uint32_t slot = uint32_t(id.value - 1);

        if (slot >= kPlayers || users_[slot].empty())
          return rex::Err<rex::hid::PadCapabilities>(rex::ErrorCategory::kNotFound, "the pad disconnected");

        for (size_t i : users_[slot])
        {
          if (const Source &s = sources_[i]; s.type == Source::kPad)
            if (auto caps = inner_[s.driver]->GetDeviceCapabilities(s.pad.id))
              return caps;
        }

        // Keyboard and touch emulate full pads; touch supports phone vibration
        rex::hid::PadCapabilities caps;
        caps.supported = {0xFFFF, 255, 255, 32767, 32767, 32767, 32767};
        caps.motors = {0xFFFF, 0xFFFF};
        return caps;
      }

      rex::Result<void> SetDeviceVibration(rex::hid::PadDeviceID id, const rex::hid::PadVibration &vibration) override
      {
        std::lock_guard lock(mutex_);
        const uint32_t slot = uint32_t(id.value - 1);

        if (slot >= kPlayers)
          return rex::Err(rex::ErrorCategory::kNotFound, "the pad disconnected");

        for (size_t i : users_[slot])
        {
          const Source &s = sources_[i];

          if (s.type == Source::kPad)
            (void)inner_[s.driver]->SetDeviceVibration(s.pad.id, vibration);
          else if (s.type == Source::kTouch)
            touch::Vibrate(vibration.left_motor, vibration.right_motor);
        }

        return rex::Ok();
      }

      uint16_t TakeDevicePresses(rex::hid::PadDeviceID id) override
      {
        std::lock_guard lock(mutex_);
        const uint32_t slot = uint32_t(id.value - 1);
        uint16_t presses = 0;

        if (slot < kPlayers)
          for (size_t i : users_[slot])
          {
            if (const Source &s = sources_[i]; s.type == Source::kPad)
              presses = uint16_t(presses | inner_[s.driver]->TakeDevicePresses(s.pad.id));
          }

        return presses;
      }

      // Refresh player assignments
      void Reassign()
      {
        {
          std::lock_guard lock(mutex_);
          AssignLocked();
        }

        ++revision_;
      }

      // Device player slot (-1: none)
      int UserOf(uint64_t key)
      {
        std::lock_guard lock(mutex_);

        for (uint32_t u = 0; u < kPlayers; ++u)
        {
          for (size_t i : users_[u])
          {
            if (sources_[i].key == key)
              return int(u);
          }
        }

        return -1;
      }

    private:
      struct Source
      {
        enum Type : uint8_t
        {
          kPad,
          kKeyboard,
          kTouch
        } type = kPad;
        size_t driver = 0; // Inner driver index for pads
        uint64_t key = 0;
        Kind kind = Kind::kNone;
        rex::hid::PadDevice pad; // Driver-reported pad or virtual device name
      };

      // Track pad connections, order and prompts with mutex_ held
      void Track()
      {
        std::lock_guard lock(g_mutex);
        bool changed = false;

        for (const Source &s : sources_)
        {
          if (g_kinds.emplace(s.key, s.kind).second)
          {
            g_pad_order.push_back(s.key);
            changed = true;
            REXLOG_INFO("[sst-input] controller \"{}\": {} buttons", s.pad.name, s.kind == Kind::kPlayStation ? "PlayStation" : "Xbox");
          }
        }

        for (auto it = g_kinds.begin(); it != g_kinds.end();)
        {
          if (std::none_of(sources_.begin(), sources_.end(), [&](const Source &s)
                           { return s.key == it->first; }))
          {
            std::erase(g_pad_order, it->first);
            changed = true;

            if (g_last_used.load() == uint32_t(it->second))
              g_last_used = uint32_t(Kind::kNone);

            it = g_kinds.erase(it);
          }
          else
          {
            ++it;
          }
        }

        if (changed)
          Update();
      }

      // Assign with mutex_ held: shared = keyboard / touch and first pad on 1P; separate = keyboard on 1P, pads on 2P-4P; 1-4 fixes keyboard slot.
      void AssignLocked()
      {
        for (auto &u : users_)
          u.clear();

        const std::string mode = Lower(sst::cvars::keyboard_player.Get());
        const bool separate = mode == "separate";
        const int fixed = mode.size() == 1 && mode[0] >= '1' && mode[0] <= '4' ? mode[0] - '1' : -1;
        std::vector<LightbarPad> pads;

        for (size_t i = 0; i < sources_.size(); ++i)
        {
          const Source &s = sources_[i];

          if (s.type == Source::kPad)
          {
            // Connection order
            const auto at = std::find(g_pad_order.begin(), g_pad_order.end(), s.key);
            const uint32_t ordinal = uint32_t(at - g_pad_order.begin());
            const uint32_t user = std::min<uint32_t>(ordinal + (separate ? 1 : 0), kPlayers - 1);
            users_[user].push_back(i);
            pads.push_back({s.pad.identity.vendor ? s.pad.identity.vendor : s.pad.info.vendor, s.pad.identity.product ? s.pad.identity.product : s.pad.info.product, user, user});
            continue;
          }

          users_[s.type == Source::kKeyboard && fixed >= 0 ? uint32_t(fixed) : 0].push_back(i);
        }

        // Swap the title screen Start device into profile slot 0
        if (const uint64_t title = g_title_device.load())
          for (uint32_t u = 1; u < kPlayers; ++u)
          {
            if (std::none_of(users_[u].begin(), users_[u].end(), [&](size_t i)
                             { return sources_[i].key == title; }))
              continue;

            std::swap(users_[0], users_[u]);

            for (LightbarPad &p : pads)
              p.slot = p.slot == u ? 0 : p.slot == 0 ? u
                                                     : p.slot;

            break;
          }

        std::string desc;

        for (uint32_t u = 0; u < kPlayers; ++u)
        {
          for (size_t i : users_[u])
            desc += std::format("{}{}P {}", desc.empty() ? "" : ", ", u + 1, sources_[i].pad.name);
        }

        if (desc != last_)
        {
          last_ = desc;
          REXLOG_INFO("[sst-input] players: {}", desc.empty() ? "none" : desc);
        }

        // Lightbars: starting player is 1P, remaining occupied slots follow
        std::vector<uint32_t> order;
        const int primary = g_primary_user.load();
        auto used = [&](uint32_t u, bool pads_only)
        { return std::any_of(users_[u].begin(), users_[u].end(), [&](size_t i)
                             { return !pads_only || sources_[i].type == Source::kPad; }); };

        // Before game start, number physical pads only
        if (primary >= 0 && primary < int(kPlayers) && used(uint32_t(primary), false))
          order.push_back(uint32_t(primary));

        for (uint32_t u = 0; u < kPlayers; ++u)
        {
          if (used(u, primary < 0) && std::find(order.begin(), order.end(), u) == order.end())
            order.push_back(u);
        }

        for (LightbarPad &p : pads)
          p.number = uint32_t(std::find(order.begin(), order.end(), p.slot) - order.begin());

        SetLightbars(pads);
      }

      // Track Esc, new button presses, prompts and title-device promotion with mutex_ held
      bool Watch(const Source &s, PadState &state)
      {
        std::lock_guard lock(g_mutex);
        bool promote = false;

        // Keyboard Esc: START in match, QUIT on main category list, B elsewhere
        if (s.type == Source::kKeyboard)
        {
          const bool down = WindowFocused() && KeyDown(kVkEscape);

          if (down && !esc_down_)
          {
            esc_mode_ = CurrentEscapeMode();

            if (esc_mode_ == EscapeMode::kMainMenu)
              g_escape_presses.fetch_add(1);

            g_confirm_presses.fetch_add(1); // Also skip intro
          }

          esc_down_ = down;

          if (down && esc_mode_ != EscapeMode::kMainMenu)
            state.buttons = uint16_t(state.buttons | (esc_mode_ == EscapeMode::kPause ? rex::hid::kPadStart : rex::hid::kPadB));
        }

        // Switch prompts only on neutral-to-active transitions to avoid flickering
        const bool active = !IsNeutral(state);
        const uint16_t buttons = state.buttons;
        bool &was = active_[s.key];
        uint16_t &held = buttons_[s.key];

        // New Start / A presses skip the intro
        if (buttons & ~held & (rex::hid::kPadStart | rex::hid::kPadA))
        {
          g_confirm_presses.fetch_add(1);
          g_last_confirm_device = s.key;

          // Promote the title device to slot 0 before forwarding Start / A to preserve profile saves
          if (g_title.load() && SlotOf(s.key) > 0)
          {
            promote = true;
            state.buttons = uint16_t(state.buttons & ~(rex::hid::kPadStart | rex::hid::kPadA));
          }
        }

        if (buttons & ~held & rex::hid::kPadY)
          g_y_presses.fetch_add(1);

        held = buttons;

        if (active && !was)
        {
          if (s.kind != Kind::kNone && g_last_used.exchange(uint32_t(s.kind)) != uint32_t(s.kind))
            Update();

          if (s.type == Source::kPad)
            touch::PadUsed();
        }

        was = active;
        return promote;
      }

      // Called with mutex_ held
      int SlotOf(uint64_t key) const
      {
        for (uint32_t u = 0; u < kPlayers; ++u)
        {
          for (size_t i : users_[u])
          {
            if (sources_[i].key == key)
              return int(u);
          }
        }

        return -1;
      }

      std::vector<std::unique_ptr<rex::hid::IInputDriver>> inner_;
      bool touch_ = false;
      mutable std::atomic<uint64_t> revision_{1};
      mutable std::atomic<bool> touch_active_{false}, keyboard_on_{true};
      std::mutex mutex_;
      std::vector<Source> sources_;
      std::array<std::vector<size_t>, kPlayers> users_;
      std::string last_;
      KeyboardPad keyboard_;

      // Per-device activity, buttons and Esc state (guarded by g_mutex)
      std::unordered_map<uint64_t, bool> active_;
      std::unordered_map<uint64_t, uint16_t> buttons_;
      bool esc_down_ = false;
      EscapeMode esc_mode_ = EscapeMode::kBack; // Keep the mode chosen at keydown while held
    };

    SstInputDriver *g_driver = nullptr;

    void PromoteDevice(uint64_t key)
    {
      if (g_title_device.exchange(key) == key || !g_driver)
        return;

      REXLOG_INFO("[sst-input] title screen: the device that pressed Start moves to player slot 1 (the profile's)");
      g_driver->Reassign();
    }

    std::unique_ptr<rex::IDriver> CreateDriver()
    {
      auto driver = std::make_unique<SstInputDriver>();
      g_driver = driver.get();
      return driver;
    }

    constexpr std::array<rex::DriverRegistration, 1> kDrivers = {rex::DriverRegistration{rex::DriverType::kInput, "sst", {}, &CreateDriver}};

    class SstInputModule final : public rex::IModule, public rex::IDriverModule
    {
    public:
      REX_MODULE_SERVES(::rex::IDriverModule)

      std::string_view GetName() const override { return "sst-input"; }
      std::span<const rex::InterfaceType> GetRequiredInterfaces() const override { return {}; }
      rex::Result<void> Connect(rex::IInterfaceFactory &) override { return {}; }

      void Disconnect() override
      {
        g_input = nullptr;
        g_factory = nullptr;
      }

      // Resolve input system and pad drivers after all modules connect
      rex::Result<void> Init() override
      {
        g_factory = rex::detail::GetAppInterfaceFactory();
        g_input = g_factory ? g_factory->Get<rex::hid::IInputSystem>() : nullptr;
        return {};
      }

      void Shutdown() override {}
      rex::IInterface *QueryInterface(std::string_view name, uint32_t version) override { return rex::FindModuleInterface<rex::IDriverModule>(*this, name, version); }
      std::span<const rex::DriverRegistration> GetDrivers() const override { return kDrivers; }
    };
  }

  rex::IModule &DriverModule()
  {
    static SstInputModule module;
    return module;
  }

  rex::hid::IInputSystem *InputSystem()
  {
    return g_input;
  }

  bool PhysicalPadConnected()
  {
    std::lock_guard lock(g_mutex);
    return !g_kinds.empty();
  }

  void ReassignPlayers()
  {
    if (g_driver)
      g_driver->Reassign();
  }

  void MarkGameStarted()
  {
    const int user = g_driver ? g_driver->UserOf(g_last_confirm_device.load()) : -1;

    if (user >= 0 && g_primary_user.exchange(user) != user)
    {
      REXLOG_INFO("[sst-input] the game was started from player slot {}: it is 1P", user + 1);

      if (g_driver)
        g_driver->Reassign();
    }
  }

  bool InMatch()
  {
    return g_in_match.load();
  }

  uint32_t YPresses()
  {
    return g_y_presses.load(std::memory_order_relaxed);
  }

  PromptStyle CurrentPromptStyle()
  {
    return PromptStyle(g_style.load(std::memory_order_relaxed));
  }

  uint32_t ConfirmPresses()
  {
    return g_confirm_presses.load(std::memory_order_relaxed);
  }

  void SetInMatch(bool in_match)
  {
    if (g_in_match.exchange(in_match) != in_match)
      REXLOG_INFO("[sst-input] Esc: {}", in_match ? "pause (match)" : "back (menus)");
  }

  void MainMenuFrame(bool category_list)
  {
    g_main_menu_beat = category_list ? NowMs() : 0;
  }

  void SetTitleScreen(bool up)
  {
    g_title = up;
  }

  bool TitleScreenUp()
  {
    return g_title.load();
  }

  bool PauseMenuUp()
  {
    const int64_t now = NowMs();
    const int64_t beat = g_pause_beat.load();

    if (!g_in_match.load())
      return false;

    // Restore controls when CONTINUE starts closing the menu
    if (const int64_t closing = g_pause_closing.load(); closing && closing >= beat && now - closing < 3000)
      return false;

    if (beat && now - beat < 250)
      return true;

    // Track pause opening / closing natives, excluding wait-loop calls
    const int64_t native = g_pause_native.load();
    return native && now - native < kPauseFadeMs;
  }

  void PauseMenuClosing()
  {
    g_pause_closing = NowMs();
  }

  void PauseMenuNative(uint32_t id)
  {
    // Ignore pausemenu_match wait loop (018d0: 10:200, 15:68, 10:241)
    if (id == 0xAC8 || id == 0xF44 || id == 0xAF1)
      return;

    g_pause_native = NowMs();
    g_pause_native_id = id;

    if (id == 0x402) // Opening native (4:2, 01938): reset closing state
      g_pause_closing = 0;
  }

  int64_t PauseMenuLastNativeMs()
  {
    return g_pause_native.load();
  }

  uint32_t PauseMenuLastNativeId()
  {
    return g_pause_native_id.load();
  }

  int64_t PauseMenuLastMs()
  {
    const int64_t native = g_pause_native.load(), beat = g_pause_beat.load(), closing = g_pause_closing.load();

    if (closing && closing >= beat && native - closing < 3000)
      return closing;

    return std::max(beat, native ? native + kPauseFadeMs : 0);
  }

  void PauseMenuFrame()
  {
    g_pause_beat = NowMs();
  }

  void SetDialogUp(bool up)
  {
    g_dialog_up = up;
  }

  uint32_t EscapePresses()
  {
    return g_escape_presses.load(std::memory_order_relaxed);
  }

  uint32_t PromptStyleGeneration()
  {
    return g_generation.load(std::memory_order_relaxed);
  }

  const char *PromptStyleName(PromptStyle style)
  {
    switch (style)
    {
    case PromptStyle::kPlayStation:
      return "PlayStation";

    case PromptStyle::kKeyboard:
      return "keyboard";

    default:
      return "Xbox";
    }
  }
}
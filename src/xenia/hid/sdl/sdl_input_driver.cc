/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/hid/sdl/sdl_input_driver.h"

#include <charconv>
#include <cstdio>
#include <cstring>
#include <limits>
#include <unordered_map>

#if XE_PLATFORM_WIN32
#include "xenia/base/platform_win.h"
#endif  // XE_PLATFORM_WIN32

#include "xenia/base/clock.h"
#include "xenia/base/cvar.h"
#include "xenia/base/logging.h"
#include "xenia/base/utf8.h"
#include "xenia/helper/sdl/sdl_helper.h"
#include "xenia/hid/hid_flags.h"
#include "xenia/ui/virtual_key.h"
#include "xenia/ui/window.h"
#include "xenia/ui/windowed_app_context.h"

// TODO(joellinn) make this path relative to the config folder.
DEFINE_path(mappings_file, "gamecontrollerdb.txt",
            "Filename of a database with custom game controller mappings.",
            "SDL");

DEFINE_string(
    controller_subtypes, "",
    "What kind of controller each slot is reported as, when the kind SDL "
    "reports is not what the title expects: a comma separated list of "
    "slot:kind, e.g. \"0:guitar\". Kinds: gamepad, guitar, guitar_bass, "
    "guitar_alternate, drums, wheel, arcade_stick, flight_stick, dance_pad, "
    "arcade_pad. Guitar Hero and Rock Band read this to decide whether they "
    "are being played on an instrument or on a pad. Empty, the default, "
    "leaves every slot as SDL reports it.",
    "HID");
DEFINE_string(
    guitar_whammy_on_stick, "",
    "Slots whose guitar sends its whammy bar as the left trigger, e.g. \"0\" "
    "or \"0,2\". The trigger is sent to the right stick's X instead, where "
    "titles read the whammy, and that axis's own input (a tilt sensor on some "
    "guitars) is dropped. Only for a slot reported as a guitar. Empty, the "
    "default, changes nothing.",
    "HID");

DEFINE_bool(
    controller_ports_by_first_use, true,
    "Controller ports go by which controller is used first: the first one to "
    "press a button is player 1, the next player 2, and so on, and "
    "controllers nobody has pressed anything on yet fill the ports after "
    "them. A controller that disconnects gets its port back when it returns. "
    "Off: ports follow the order Windows lists the controllers in, which "
    "often puts the controller in your hands on player 2 or 3.",
    "HID");

DEFINE_string(
    player1_controller, "",
    "Basically360: the controller that is always player 1 (port 1), as "
    "vendor:product:version in hex (e.g. 045E:0B13:0523) - the dashboard's "
    "controller 1, so the profile signed in on port 1 stays with it and games "
    "give it player 1's screen. It takes port 1 as soon as it connects, and "
    "no other controller takes port 1 by being used first while it's there "
    "(or away for a moment). Empty, the default, or more than one controller "
    "like it connected: ports by first use only.",
    "HID");

DEFINE_int32(
    controller_instance, 0,
    "For several copies of Xenia on one PC, one copy per player, each in its "
    "own window (like split screen): this copy's player number, 1 to 4. Each "
    "copy then takes one controller and ignores the others. A button press on "
    "a controller no copy has taken goes to the lowest-numbered copy still "
    "without one, so the players take their copies in order by pressing a "
    "button: the first press is copy 1's, the next copy 2's. The controller "
    "is player 1 in its copy. A controller that disconnects goes back to its "
    "copy when it returns, unless that copy has taken another. 0, the "
    "default: off, every controller works in this copy.",
    "HID");

DEFINE_bool(
    b360_sdl_directinput, false,
    "Basically360: let SDL look for DirectInput controllers (old USB gamepads, "
    "wheels and joysticks that aren't XInput). Off by default: on some PCs "
    "DirectInput's device scan waits on another USB device for up to a "
    "minute, and SDL runs it on Xenia's window thread at start and again "
    "whenever a device is plugged in, so the window freezes (\"Not "
    "Responding\"). Xbox, PlayStation and Switch controllers don't need it "
    "(XInput, HIDAPI and Raw Input find them).",
    "HID");

DEFINE_bool(
    split_screen, false,
    "Basically360, with controller_instance: live split screen on one "
    "monitor, one copy of Xenia per player started together in full screen. "
    "Copy 1 fills the screen; the other copies wait hidden (and slowed down "
    "after "
    "split_screen_pause_after seconds) until a player joins by pressing a "
    "button on a controller no copy has, which works while player 1's game "
    "lets players join (split_screen_join_address). Then every window moves: "
    "2 players get a top and a bottom strip, 3 players a top strip for player "
    "1 and two bottom quarters, 4 players quarters. A copy shown as a strip "
    "shows the part of the picture given by split_screen_strip_crop.",
    "HID");

namespace xe {
namespace hid {
namespace sdl {

namespace {

#if XE_PLATFORM_WIN32
size_t InstanceIndex() {
  return static_cast<size_t>(cvars::controller_instance - 1);
}

bool ProcessRunning(uint32_t pid) {
  if (!pid) {
    return false;
  }
  if (pid == GetCurrentProcessId()) {
    return true;
  }
  HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, pid);
  if (!process) {
    // Denied: it exists (another user's or an elevated process).
    return GetLastError() == ERROR_ACCESS_DENIED;
  }
  const bool running = WaitForSingleObject(process, 0) == WAIT_TIMEOUT;
  CloseHandle(process);
  return running;
}

class InstanceLock {
 public:
  explicit InstanceLock(void* mutex) : mutex_(mutex) {
    if (mutex_) {
      const DWORD wait = WaitForSingleObject(mutex_, 1000);
      locked_ = wait == WAIT_OBJECT_0 || wait == WAIT_ABANDONED;
    }
  }
  ~InstanceLock() {
    if (locked_) {
      ReleaseMutex(mutex_);
    }
  }
  bool locked() const { return locked_; }

 private:
  void* mutex_;
  bool locked_ = false;
};
#endif  // XE_PLATFORM_WIN32

}  // namespace

SDLInputDriver::SDLInputDriver(xe::ui::Window* window, size_t window_z_order)
    : InputDriver(window, window_z_order),
      sdl_events_initialized_(false),
      sdl_gamecontroller_initialized_(false),
      sdl_events_unflushed_(0),
      sdl_pumpevents_queued_(false),
      controllers_(),
      keystroke_states_(),
      port_reserved_() {}

SDLInputDriver::~SDLInputDriver() {
  CloseInstanceTable();
  // Make sure the CallInUIThread is executed before destroying the references.
  if (sdl_pumpevents_queued_) {
    window()->app_context().CallInUIThreadSynchronous([this]() {
      window()->app_context().ExecutePendingFunctionsFromUIThread();
    });
  }
  for (size_t i = 0; i < controllers_.size(); i++) {
    if (controllers_.at(i).sdl) {
      SDL_GameControllerClose(controllers_.at(i).sdl);
      controllers_.at(i) = {};
    }
  }
  if (sdl_events_initialized_) {
    SDL_QuitSubSystem(SDL_INIT_EVENTS);
    sdl_events_initialized_ = false;
  }
  if (sdl_gamecontroller_initialized_) {
    SDL_QuitSubSystem(SDL_INIT_GAMECONTROLLER);
    sdl_gamecontroller_initialized_ = false;
  }
}

X_STATUS SDLInputDriver::Setup() {
  if (!TestSDLVersion()) {
    return X_STATUS_UNSUCCESSFUL;
  }

  // SDL_PumpEvents should only be run in the thread that initialized SDL - we
  // are hijacking the UI thread for that. If this function fails to be queued,
  // the "initialized" variables will be false - that's handled safely.
  window()->app_context().CallInUIThreadSynchronous([this]() {
    if (!xe::helper::sdl::SDLHelper::Prepare()) {
      return;
    }
    if (InstanceMode()) {
      // The players' copies sit side by side and only one window can have the
      // focus: every copy keeps reading its controller. (Windows.Gaming.Input
      // reads nothing for a process in the background; Raw Input and XInput
      // do.)
      SDL_SetHint("SDL_JOYSTICK_ALLOW_BACKGROUND_EVENTS", "1");
      SDL_SetHint("SDL_JOYSTICK_WGI", "0");
      OpenInstanceTable();
    }
    // Basically360: DirectInput's device scan can hang the window thread
    // (see b360_sdl_directinput). Must be set before the joystick subsystem.
    SDL_SetHint("SDL_DIRECTINPUT_ENABLED",
                cvars::b360_sdl_directinput ? "1" : "0");
    // Initialize the event system early, so we catch device events for already
    // connected controllers.
    if (SDL_InitSubSystem(SDL_INIT_EVENTS) < 0) {
      return;
    }
    sdl_events_initialized_ = true;

    // With an event watch we will always get notified, even if the event queue
    // is full, which can happen if another subsystem does not clear its events.
    SDL_AddEventWatch(
        [](void* userdata, SDL_Event* event) -> int {
          if (!userdata || !event) {
            assert_always();
            return 0;
          }

          const auto type = event->type;
          if (type < SDL_JOYAXISMOTION || type >= SDL_FINGERDOWN) {
            return 0;
          }

          // If another part of xenia uses another SDL subsystem that generates
          // events, this may seem like a bad idea. They will however not
          // subscribe to controller events so we get away with that.
          const auto driver = static_cast<SDLInputDriver*>(userdata);
          driver->HandleEvent(*event);

          return 0;
        },
        this);

    if (SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER) < 0) {
      return;
    }

    sdl_gamecontroller_initialized_ = true;

    LoadGameControllerDB();
  });

  return (sdl_events_initialized_ && sdl_gamecontroller_initialized_)
             ? X_STATUS_SUCCESS
             : X_STATUS_UNSUCCESSFUL;
}

void SDLInputDriver::LoadGameControllerDB() {
  if (cvars::mappings_file.empty()) {
    return;
  }

  if (!std::filesystem::exists(cvars::mappings_file)) {
    XELOGW("SDL GameControllerDB: file '{}' does not exist.",
           cvars::mappings_file);
    return;
  }

  XELOGI("SDL GameControllerDB: Loading {}", cvars::mappings_file);

  uint32_t updated_mappings = 0;
  uint32_t added_mappings = 0;

  rapidcsv::Document mappings(
      xe::path_to_utf8(cvars::mappings_file), rapidcsv::LabelParams(-1, -1),
      rapidcsv::SeparatorParams(), rapidcsv::ConverterParams(),
      rapidcsv::LineReaderParams(true /* pSkipCommentLines */,
                                 '#' /* pCommentPrefix */,
                                 true /* pSkipEmptyLines */));

  for (size_t i = 0; i < mappings.GetRowCount(); i++) {
    std::vector<std::string> row = mappings.GetRow<std::string>(i);

    if (row.size() < 2) {
      continue;
    }

    std::string guid = row[0];
    std::string controller_name = row[1];

    auto format = [](std::string ss, const std::string& s) {
      return ss.empty() ? s : ss + "," + s;
    };

    std::string mapping_str =
        std::accumulate(row.begin(), row.end(), std::string{}, format);

    int updated = SDL_GameControllerAddMapping(mapping_str.c_str());

    switch (updated) {
      case 0: {
        XELOGI("SDL GameControllerDB: Updated {}, {}", controller_name, guid);
        updated_mappings++;
      } break;
      case 1: {
        added_mappings++;
      } break;
      default:
        XELOGW("SDL GameControllerDB: error loading mapping '{}'", mapping_str);
        break;
    }
  }

  for (uint32_t i = 0; i < HID_SDL_USER_COUNT; i++) {
    auto controller = GetControllerState(i);

    if (controller) {
      XELOGI("SDL Controller {}: {}", i,
             SDL_GameControllerMapping(controller->sdl));
    }
  }

  XELOGI("SDL GameControllerDB: Updated {} mappings.", updated_mappings);
  XELOGI("SDL GameControllerDB: Added {} mappings.", added_mappings);
}

X_RESULT SDLInputDriver::GetCapabilities(uint32_t user_index, uint32_t flags,
                                         X_INPUT_CAPABILITIES* out_caps) {
  assert(sdl_events_initialized_ && sdl_gamecontroller_initialized_);
  if (user_index >= HID_SDL_USER_COUNT || !out_caps) {
    return X_ERROR_BAD_ARGUMENTS;
  }

  QueueControllerUpdate();

  auto controller = GetControllerState(user_index);
  if (!controller) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }

  // Unfortunately drivers can't present all information immediately (e.g.
  // battery information) so this needs to be refreshed every time.
  UpdateXCapabilities(*controller, user_index);

  std::memcpy(out_caps, &controller->caps, sizeof(*out_caps));

  return X_ERROR_SUCCESS;
}

X_RESULT SDLInputDriver::GetState(uint32_t user_index,
                                  X_INPUT_STATE* out_state) {
  assert(sdl_events_initialized_ && sdl_gamecontroller_initialized_);
  if (user_index >= HID_SDL_USER_COUNT) {
    return X_ERROR_BAD_ARGUMENTS;
  }

  QueueControllerUpdate();

  auto controller = GetControllerState(user_index);
  if (!controller) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }

  if (controller->state_changed) {
    controller->state.packet_number++;
    controller->state_changed = false;
  }
  std::memcpy(out_state, &controller->state, sizeof(*out_state));
  return X_ERROR_SUCCESS;
}

X_RESULT SDLInputDriver::SetState(uint32_t user_index,
                                  X_INPUT_VIBRATION* vibration) {
  assert(sdl_events_initialized_ && sdl_gamecontroller_initialized_);
  if (user_index >= HID_SDL_USER_COUNT) {
    return X_ERROR_BAD_ARGUMENTS;
  }

  QueueControllerUpdate();

  auto controller = GetControllerState(user_index);
  if (!controller) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }

#if SDL_VERSION_ATLEAST(2, 0, 9)
  if (SDL_GameControllerRumble(controller->sdl, vibration->left_motor_speed,
                               vibration->right_motor_speed, 0)) {
    return X_ERROR_FUNCTION_FAILED;
  } else {
    return X_ERROR_SUCCESS;
  }
#else
  return X_ERROR_SUCCESS;
#endif
}

X_RESULT SDLInputDriver::GetKeystroke(uint32_t users, uint32_t flags,
                                      X_INPUT_KEYSTROKE* out_keystroke) {
  // TODO(JoelLinn): Figure out the flags
  // https://github.com/evilC/UCR/blob/0489929e2a8e39caa3484c67f3993d3fba39e46f/Libraries/XInput.ahk#L85-L98
  assert(sdl_events_initialized_ && sdl_gamecontroller_initialized_);
  bool user_any = users == XUserIndexAny;
  if (users >= HID_SDL_USER_COUNT && !user_any) {
    return X_ERROR_BAD_ARGUMENTS;
  }
  if (!out_keystroke) {
    return X_ERROR_BAD_ARGUMENTS;
  }

  // The order of this list is also the order in which events are send if
  // multiple buttons change at once.
  static_assert(sizeof(X_INPUT_GAMEPAD::buttons) == 2);
  static constexpr std::array<ui::VirtualKey, 35> kVkLookup = {
      // 00 - True buttons from xinput button field
      ui::VirtualKey::kXInputPadDpadUp,
      ui::VirtualKey::kXInputPadDpadDown,
      ui::VirtualKey::kXInputPadDpadLeft,
      ui::VirtualKey::kXInputPadDpadRight,
      ui::VirtualKey::kXInputPadStart,
      ui::VirtualKey::kXInputPadBack,
      ui::VirtualKey::kXInputPadLThumbPress,
      ui::VirtualKey::kXInputPadRThumbPress,
      ui::VirtualKey::kXInputPadLShoulder,
      ui::VirtualKey::kXInputPadRShoulder,
      // Guide has no VK (kNone), however using kXInputPadGuide.
      ui::VirtualKey::kXInputPadGuide,
      ui::VirtualKey::kNone, /* Unknown */
      ui::VirtualKey::kXInputPadA,
      ui::VirtualKey::kXInputPadB,
      ui::VirtualKey::kXInputPadX,
      ui::VirtualKey::kXInputPadY,
      // 16 - Fake buttons generated from analog inputs
      ui::VirtualKey::kXInputPadLTrigger,
      ui::VirtualKey::kXInputPadRTrigger,
      // 18
      ui::VirtualKey::kXInputPadLThumbUp,
      ui::VirtualKey::kXInputPadLThumbDown,
      ui::VirtualKey::kXInputPadLThumbRight,
      ui::VirtualKey::kXInputPadLThumbLeft,
      ui::VirtualKey::kXInputPadLThumbUpLeft,
      ui::VirtualKey::kXInputPadLThumbUpRight,
      ui::VirtualKey::kXInputPadLThumbDownRight,
      ui::VirtualKey::kXInputPadLThumbDownLeft,
      // 26
      ui::VirtualKey::kXInputPadRThumbUp,
      ui::VirtualKey::kXInputPadRThumbDown,
      ui::VirtualKey::kXInputPadRThumbRight,
      ui::VirtualKey::kXInputPadRThumbLeft,
      ui::VirtualKey::kXInputPadRThumbUpLeft,
      ui::VirtualKey::kXInputPadRThumbUpRight,
      ui::VirtualKey::kXInputPadRThumbDownRight,
      ui::VirtualKey::kXInputPadRThumbDownLeft,
  };

  QueueControllerUpdate();

  for (uint32_t user_index = (user_any ? 0 : users);
       user_index < (user_any ? HID_SDL_USER_COUNT : users + 1); user_index++) {
    auto controller = GetControllerState(user_index);
    if (!controller) {
      if (user_any) {
        continue;
      } else {
        return X_ERROR_DEVICE_NOT_CONNECTED;
      }
    }

    // If input is not active (e.g. due to a dialog overlay), force buttons to
    // "unpressed". The algorithm will automatically send UP events when
    // `is_active()` goes low and DOWN events when it goes high again.
    const uint64_t curr_butts = controller->state.gamepad.buttons |
                                AnalogToKeyfield(controller->state.gamepad);
    KeystrokeState& last = keystroke_states_.at(user_index);

    // Handle repeating
    auto guest_now = Clock::QueryGuestUptimeMillis();
    static_assert(HID_SDL_REPEAT_DELAY >= HID_SDL_REPEAT_RATE);
    if (last.repeat_state == RepeatState::Waiting &&
        (last.repeat_time + HID_SDL_REPEAT_DELAY < guest_now)) {
      last.repeat_state = RepeatState::Repeating;
    }
    if (last.repeat_state == RepeatState::Repeating &&
        (last.repeat_time + HID_SDL_REPEAT_RATE < guest_now)) {
      last.repeat_time = guest_now;
      ui::VirtualKey vk = kVkLookup.at(last.repeat_butt_idx);
      assert_true(vk != ui::VirtualKey::kNone);
      out_keystroke->virtual_key = uint16_t(vk);
      out_keystroke->unicode = 0;
      out_keystroke->user_index = user_index;
      out_keystroke->hid_code = 0;
      out_keystroke->flags =
          X_INPUT_KEYSTROKE_KEYDOWN | X_INPUT_KEYSTROKE_REPEAT;
      return X_ERROR_SUCCESS;
    }

    auto butts_changed = curr_butts ^ last.buttons;
    if (!butts_changed) {
      continue;
    }

    // First try to clear buttons with up events. This is to match xinput
    // behaviour when transitioning thumb sticks, e.g. so that THUMB_UPLEFT is
    // up before THUMB_LEFT is down.
    for (auto [clear_pass, i] = std::tuple{true, 0}; i < 2;
         clear_pass = false, i++) {
      for (uint8_t i = 0; i < uint8_t(std::size(kVkLookup)); i++) {
        auto fbutton = uint64_t(1) << i;
        if (!(butts_changed & fbutton)) {
          continue;
        }
        ui::VirtualKey vk = kVkLookup.at(i);
        if (vk == ui::VirtualKey::kNone) {
          continue;
        }

        out_keystroke->virtual_key = uint16_t(vk);
        out_keystroke->unicode = 0;
        out_keystroke->user_index = user_index;
        out_keystroke->hid_code = 0;

        bool is_pressed = curr_butts & fbutton;
        if (clear_pass && !is_pressed) {
          // up
          out_keystroke->flags = X_INPUT_KEYSTROKE_KEYUP;
          last.buttons &= ~fbutton;
          last.repeat_state = RepeatState::Idle;
          return X_ERROR_SUCCESS;
        }
        if (!clear_pass && is_pressed) {
          // down
          out_keystroke->flags = X_INPUT_KEYSTROKE_KEYDOWN;
          last.buttons |= fbutton;
          last.repeat_state = RepeatState::Waiting;
          last.repeat_butt_idx = i;
          last.repeat_time = guest_now;
          return X_ERROR_SUCCESS;
        }
      }
    }
  }
  return X_ERROR_EMPTY;
}

InputType SDLInputDriver::GetInputType() const { return InputType::Controller; }

void SDLInputDriver::HandleEvent(const SDL_Event& event) {
  // This callback will likely run on the thread that posts the event, which
  // may be a dedicated thread SDL has created for the joystick subsystem.

  // Event queue should never be (this) full
  assert(SDL_PeepEvents(nullptr, 0, SDL_PEEKEVENT, SDL_FIRSTEVENT,
                        SDL_LASTEVENT) < 0xFFFF);

  // The queue could grow up to 3.5MB since it is never polled.
  if (++sdl_events_unflushed_ > 64) {
    SDL_FlushEvents(SDL_JOYAXISMOTION, SDL_FINGERDOWN - 1);
    sdl_events_unflushed_ = 0;
  }
  switch (event.type) {
    case SDL_CONTROLLERDEVICEADDED:
      OnControllerDeviceAdded(event);
      break;
    case SDL_CONTROLLERDEVICEREMOVED:
      OnControllerDeviceRemoved(event);
      break;
    case SDL_CONTROLLERAXISMOTION:
      OnControllerDeviceAxisMotion(event);
      break;
    case SDL_CONTROLLERBUTTONDOWN:
    case SDL_CONTROLLERBUTTONUP:
      OnControllerDeviceButtonChanged(event);
      break;
    default:
      break;
  }
  return;
}

void SDLInputDriver::OnControllerDeviceAdded(const SDL_Event& event) {
  // Open the controller.
  const auto controller = SDL_GameControllerOpen(event.cdevice.which);
  if (!controller) {
    assert_always();
    return;
  }

  char guid_str[33];

  SDL_JoystickGetGUIDString(
      SDL_JoystickGetGUID(SDL_GameControllerGetJoystick(controller)), guid_str,
      33);

  XELOGI(
      "SDL OnControllerDeviceAdded: \"{}\", "
      "JoystickType({}), "
      "GameControllerType({}), "
      "VendorID(0x{:04X}), "
      "ProductID(0x{:04X}), "
      "GUID({})",
      SDL_GameControllerName(controller),
      static_cast<uint32_t>(
          SDL_JoystickGetType(SDL_GameControllerGetJoystick(controller))),
#if SDL_VERSION_ATLEAST(2, 0, 12)
      static_cast<uint32_t>(SDL_GameControllerGetType(controller)),
#else
      "?",
#endif
#if SDL_VERSION_ATLEAST(2, 0, 6)
      SDL_GameControllerGetVendor(controller),
      SDL_GameControllerGetProduct(controller),
#else
      "?", "?",
#endif
      guid_str);
  int user_id = -1;
#if SDL_VERSION_ATLEAST(2, 0, 9)
  // Check if the controller has a player index LED. (With ports by first use
  // this is not asked: Windows' XInput slot order is not the order the players
  // picked their controllers up.)
  if (!cvars::controller_ports_by_first_use) {
    user_id = SDL_GameControllerGetPlayerIndex(controller);
  }
  // Is that id already taken?
  if (user_id < 0 || user_id >= controllers_.size() ||
      controllers_.at(user_id).sdl) {
    user_id = -1;
  }
#endif
  // No player index or already taken, just take the first free slot.
  if (user_id < 0) {
    for (size_t i = 0; i < controllers_.size(); i++) {
      if (!controllers_.at(i).sdl) {
        user_id = static_cast<int>(i);
#if SDL_VERSION_ATLEAST(2, 0, 12)
        SDL_GameControllerSetPlayerIndex(controller, user_id);
#endif
        break;
      }
    }
  }
  if (user_id >= 0) {
    auto& state = controllers_.at(user_id);
    state = {controller, {}};
    state.device_key = DeviceKey(controller);
    port_reserved_.at(user_id) = false;
    // XInput seems to start with packet_number = 1 .
    state.state_changed = true;
    UpdateXCapabilities(state, static_cast<size_t>(user_id));

    XELOGI("SDL OnControllerDeviceAdded: Added at index {} ({}).", user_id,
           state.device_key);
    XELOGI("SDL Controller {}: {}", user_id,
           SDL_GameControllerMapping(controller));
    // player1_controller: it goes to port 1 (index 0), whoever was there
    // moving to its place.
    if (user_id != 0 && IsPlayer1Controller(controller)) {
      SwapPorts(static_cast<size_t>(user_id), 0);
      user_id = 0;
      XELOGI(
          "SDL: \"{}\" is player 1's controller (player1_controller): port 1",
          SDL_GameControllerName(controller));
    }
    if (user_id == 0 && IsPlayer1Controller(controller)) {
      player1_away_ = false;
    }
    // controller_instance: this copy's controller is back.
    if (InstanceMode() && !instance_port_ && !instance_last_key_.empty() &&
        state.device_key == instance_last_key_ &&
        ClaimForInstance(state.device_key, true)) {
      TakeInstanceController(static_cast<size_t>(user_id));
    }
  } else {
    // No more controllers needed, close it.
    SDL_GameControllerClose(controller);
    XELOGW("SDL OnControllerDeviceAdded: Ignored. No free slots.");
  }
}

void SDLInputDriver::OnControllerDeviceRemoved(const SDL_Event& event) {
  // Find the disconnected gamecontroller and close it.
  auto idx = GetControllerIndexFromInstanceID(event.cdevice.which);
  if (idx) {
    if (instance_port_ && *instance_port_ == *idx) {
      // Its copy waits for it to return, or for a press on a free controller.
      instance_last_key_ = controllers_.at(*idx).device_key;
      instance_port_.reset();
      ReleaseInstanceClaim();
      keystroke_states_.at(0) = {};
      XELOGI("SDL: this copy's controller disconnected.");
    }
    // A player's controller keeps its port while it is away (a wireless pad
    // that fell asleep); it is the lowest free port when it comes back.
    port_reserved_.at(*idx) = controllers_.at(*idx).used;
    if (*idx == 0 && IsPlayer1Controller(controllers_.at(*idx).sdl)) {
      player1_away_ = true;  // port 1 stays its until it's back
    }
    SDL_GameControllerClose(controllers_.at(*idx).sdl);
    controllers_.at(*idx) = {};
    keystroke_states_.at(*idx) = {};
    XELOGI("SDL OnControllerDeviceRemoved: Removed at player index {}.", *idx);
  } else {
    // Can happen in case all slots where full previously.
    XELOGW("SDL OnControllerDeviceRemoved: Ignored. Unused device.");
  }
}

void SDLInputDriver::OnControllerDeviceAxisMotion(const SDL_Event& event) {
  auto idx = GetControllerIndexFromInstanceID(event.caxis.which);
  assert(idx);
  auto& pad = controllers_.at(*idx).state.gamepad;
  switch (event.caxis.axis) {
    case SDL_CONTROLLER_AXIS_LEFTX:
      pad.thumb_lx = event.caxis.value;
      break;
    case SDL_CONTROLLER_AXIS_LEFTY:
      pad.thumb_ly = ~event.caxis.value;
      break;
    case SDL_CONTROLLER_AXIS_RIGHTX:
      if (WhammyOnStick(*idx)) {
        // The trigger drives this axis; what arrives here is the tilt sensor.
        break;
      }
      if (controllers_.at(*idx).guitar) {
        controllers_.at(*idx).whammy_seen = true;
      }
      pad.thumb_rx = event.caxis.value;
      break;
    case SDL_CONTROLLER_AXIS_RIGHTY:
      pad.thumb_ry = ~event.caxis.value;
      break;
    case SDL_CONTROLLER_AXIS_TRIGGERLEFT:
      if (WhammyOnStick(*idx)) {
        // A trigger is 0 to 32767; spread it over the whole stick, since a
        // title reads the middle as the bar held half down.
        pad.thumb_rx =
            static_cast<int16_t>(int32_t(event.caxis.value) * 2 - 32768);
        controllers_.at(*idx).whammy_seen = true;
        break;
      }
      pad.left_trigger = static_cast<uint8_t>(event.caxis.value >> 7);
      break;
    case SDL_CONTROLLER_AXIS_TRIGGERRIGHT:
      pad.right_trigger = static_cast<uint8_t>(event.caxis.value >> 7);
      break;
    default:
      assert_always();
      break;
  }
  controllers_.at(*idx).state_changed = true;
}

void SDLInputDriver::OnControllerDeviceButtonChanged(const SDL_Event& event) {
  // Define a lookup table to map between SDL and XInput button codes.
  // These need to be in the order of the SDL_GameControllerButton enum.
  static constexpr std::array<
      std::underlying_type<X_INPUT_GAMEPAD_BUTTON>::type, 21>
      xbutton_lookup = {
          // Standard buttons:
          X_INPUT_GAMEPAD_A,
          X_INPUT_GAMEPAD_B,
          X_INPUT_GAMEPAD_X,
          X_INPUT_GAMEPAD_Y,
          X_INPUT_GAMEPAD_BACK,
          X_INPUT_GAMEPAD_GUIDE,
          X_INPUT_GAMEPAD_START,
          X_INPUT_GAMEPAD_LEFT_THUMB,
          X_INPUT_GAMEPAD_RIGHT_THUMB,
          X_INPUT_GAMEPAD_LEFT_SHOULDER,
          X_INPUT_GAMEPAD_RIGHT_SHOULDER,
          X_INPUT_GAMEPAD_DPAD_UP,
          X_INPUT_GAMEPAD_DPAD_DOWN,
          X_INPUT_GAMEPAD_DPAD_LEFT,
          X_INPUT_GAMEPAD_DPAD_RIGHT,
          // There are additional buttons only available on some controllers.
          // For now just assign sensible defaults
          // Misc:
          X_INPUT_GAMEPAD_GUIDE,
          // Xbox Elite paddles:
          X_INPUT_GAMEPAD_Y,
          X_INPUT_GAMEPAD_B,
          X_INPUT_GAMEPAD_X,
          X_INPUT_GAMEPAD_A,
          // PS touchpad button
          X_INPUT_GAMEPAD_GUIDE,
      };
  static_assert(SDL_CONTROLLER_BUTTON_A == 0);
  static_assert(SDL_CONTROLLER_BUTTON_DPAD_RIGHT == 14);

  auto idx = GetControllerIndexFromInstanceID(event.cbutton.which);
  assert(idx);

  // Lookup the XInput button code.
  if (event.cbutton.button >= xbutton_lookup.size()) {
    // A newer SDL Version may have added new buttons.
    XELOGI("SDL HID: Unknown button was pressed: {}.", event.cbutton.button);
    return;
  }
  auto xbutton = xbutton_lookup.at(event.cbutton.button);
  // The Guide button wakes a controller up and opens the dashboard's guide,
  // so it does not count as picking the controller up to play.
  if (InstanceMode()) {
    if (!instance_port_ || *instance_port_ != *idx) {
      // Not this copy's controller: a press may make it so.
      if (event.cbutton.state == SDL_PRESSED &&
          xbutton != X_INPUT_GAMEPAD_GUIDE && cvars::split_screen &&
          instance_port_) {
        // split_screen: this copy has its controller; a press on one nobody
        // has lets the next player waiting join (their copy may be paused).
        OfferJoin(controllers_.at(*idx).device_key);
      }
      if (instance_port_ || event.cbutton.state != SDL_PRESSED ||
          xbutton == X_INPUT_GAMEPAD_GUIDE ||
          !ClaimForInstance(controllers_.at(*idx).device_key, false)) {
        return;
      }
      TakeInstanceController(*idx);
    }
  } else if (event.cbutton.state == SDL_PRESSED &&
             xbutton != X_INPUT_GAMEPAD_GUIDE && !controllers_.at(*idx).used) {
    idx = ClaimPortOnFirstUse(*idx);
  }
  auto& controller = controllers_.at(*idx);

  uint16_t xbuttons = controller.state.gamepad.buttons;
  // Pressed or released?
  if (event.cbutton.state == SDL_PRESSED) {
    if (xbutton == X_INPUT_GAMEPAD_GUIDE && !cvars::guide_button) {
      return;
    }
    xbuttons |= xbutton;
  } else {
    xbuttons &= ~xbutton;
  }
  controller.state.gamepad.buttons = xbuttons;
  controller.state_changed = true;
}

// player1_controller: whether this is the controller that is always player 1.
bool SDLInputDriver::IsPlayer1Controller(SDL_GameController* controller) const {
  if (!controller || cvars::player1_controller.empty() || InstanceMode()) {
    return false;
  }
#if SDL_VERSION_ATLEAST(2, 0, 6)
  unsigned vendor = 0, product = 0, version = 0;
  if (std::sscanf(cvars::player1_controller.c_str(), "%x:%x:%x", &vendor,
                  &product, &version) != 3) {
    return false;
  }
  SDL_Joystick* joystick = SDL_GameControllerGetJoystick(controller);
  if (SDL_JoystickGetVendor(joystick) != vendor ||
      SDL_JoystickGetProduct(joystick) != product ||
      SDL_JoystickGetProductVersion(joystick) != version) {
    return false;
  }
  // Two controllers alike (the same make and firmware): can't tell which.
  int alike = 0;
  for (const auto& state : controllers_) {
    if (!state.sdl || state.sdl == controller) {
      continue;
    }
    SDL_Joystick* j = SDL_GameControllerGetJoystick(state.sdl);
    if (SDL_JoystickGetVendor(j) == vendor &&
        SDL_JoystickGetProduct(j) == product &&
        SDL_JoystickGetProductVersion(j) == version) {
      ++alike;
    }
  }
  return alike == 0;
#else
  return false;
#endif
}

// Moves the controller on port `from` to port `to` (swapping), as
// ClaimPortOnFirstUse does.
void SDLInputDriver::SwapPorts(size_t from, size_t to) {
  std::swap(controllers_.at(to), controllers_.at(from));
  std::swap(port_reserved_.at(to), port_reserved_.at(from));
  keystroke_states_.at(to) = {};
  keystroke_states_.at(from) = {};
  for (size_t i : {to, from}) {
    auto& state = controllers_.at(i);
    if (!state.sdl) {
      continue;
    }
    state.state_changed = true;
    UpdateXCapabilities(state, i);
#if SDL_VERSION_ATLEAST(2, 0, 12)
    SDL_GameControllerSetPlayerIndex(state.sdl, static_cast<int>(i));
#endif
  }
}

size_t SDLInputDriver::ClaimPortOnFirstUse(size_t user_index) {
  controllers_.at(user_index).used = true;
  if (!cvars::controller_ports_by_first_use) {
    return user_index;
  }
  for (size_t port = 0; port < user_index; port++) {
    const auto& other = controllers_.at(port);
    bool free = other.sdl ? !other.used : !port_reserved_.at(port);
    if (port == 0 && (player1_away_ || IsPlayer1Controller(other.sdl))) {
      free = false;  // player1_controller's port
    }
    if (!free) {
      continue;
    }
    std::swap(controllers_.at(port), controllers_.at(user_index));
    // Neither had a key down for the game yet; the press that moved this
    // controller arrives as a fresh key down on its new port.
    keystroke_states_.at(port) = {};
    keystroke_states_.at(user_index) = {};
    for (size_t i : {port, user_index}) {
      auto& state = controllers_.at(i);
      if (!state.sdl) {
        continue;
      }
      state.state_changed = true;
      UpdateXCapabilities(state, i);
#if SDL_VERSION_ATLEAST(2, 0, 12)
      SDL_GameControllerSetPlayerIndex(state.sdl, static_cast<int>(i));
#endif
    }
    XELOGI(
        "SDL: \"{}\" was the next controller used, so it is now player {} "
        "(was on port {}).",
        SDL_GameControllerName(controllers_.at(port).sdl), port + 1,
        user_index + 1);
    return port;
  }
  return user_index;
}

bool SDLInputDriver::InstanceMode() {
  return cvars::controller_instance >= 1 &&
         cvars::controller_instance <= HID_SDL_USER_COUNT;
}

void SDLInputDriver::OpenInstanceTable() {
#if XE_PLATFORM_WIN32
  if (instance_table_) {
    return;
  }
  instance_mutex_ =
      CreateMutexW(nullptr, FALSE, XE_CONTROLLER_INSTANCE_LOCK_NAME);
  HANDLE mapping =
      CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                         static_cast<DWORD>(sizeof(InstanceTable)),
                         XE_CONTROLLER_INSTANCE_TABLE_NAME);
  if (!instance_mutex_ || !mapping) {
    XELOGW("SDL controller_instance: could not open the shared table ({}).",
           GetLastError());
    if (mapping) {
      CloseHandle(mapping);
    }
    return;
  }
  auto table = static_cast<InstanceTable*>(
      MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(InstanceTable)));
  if (!table) {
    CloseHandle(mapping);
    return;
  }
  instance_mapping_ = mapping;
  instance_table_ = table;
  InstanceLock lock(instance_mutex_);
  if (table->magic != InstanceTable::kMagic) {
    std::memset(table, 0, sizeof(*table));
    table->magic = InstanceTable::kMagic;
  }
  const size_t me = InstanceIndex();
  if (table->pid[me] && table->pid[me] != GetCurrentProcessId() &&
      ProcessRunning(table->pid[me])) {
    XELOGW(
        "SDL controller_instance: another copy (process {}) is already player "
        "{}; this one takes its place.",
        table->pid[me], me + 1);
  }
  table->pid[me] = GetCurrentProcessId();
  table->key[me][0] = '\0';
  table->joined[me] = 0;
  table->join_requested[me] = 0;
  table->assigned_key[me][0] = '\0';
#endif  // XE_PLATFORM_WIN32
  XELOGI(
      "SDL controller_instance: this copy is player {}; it takes the next "
      "controller pressed.",
      cvars::controller_instance);
}

void SDLInputDriver::CloseInstanceTable() {
#if XE_PLATFORM_WIN32
  if (instance_table_) {
    {
      InstanceLock lock(instance_mutex_);
      const size_t me = InstanceIndex();
      if (instance_table_->pid[me] == GetCurrentProcessId()) {
        instance_table_->pid[me] = 0;
        instance_table_->key[me][0] = '\0';
        instance_table_->joined[me] = 0;
        instance_table_->join_requested[me] = 0;
        instance_table_->assigned_key[me][0] = '\0';
      }
    }
    UnmapViewOfFile(instance_table_);
    instance_table_ = nullptr;
  }
  if (instance_mapping_) {
    CloseHandle(instance_mapping_);
    instance_mapping_ = nullptr;
  }
  if (instance_mutex_) {
    CloseHandle(instance_mutex_);
    instance_mutex_ = nullptr;
  }
#endif  // XE_PLATFORM_WIN32
}

bool SDLInputDriver::ClaimForInstance(const std::string& device_key,
                                      bool returning) {
  if (!InstanceMode() || instance_port_) {
    return false;
  }
#if XE_PLATFORM_WIN32
  if (instance_table_) {
    InstanceLock lock(instance_mutex_);
    if (!lock.locked()) {
      return false;
    }
    auto& table = *instance_table_;
    const size_t me = InstanceIndex();
    std::optional<size_t> waiting;
    // split_screen: a player other than player 1 joins only while player 1's
    // game lets them (in a match).
    if (cvars::split_screen && me != 0 && !table.joined[me] &&
        !table.join_open) {
      return false;
    }
    for (size_t i = 0; i < HID_SDL_USER_COUNT; i++) {
      if (i != me && !ProcessRunning(table.pid[i])) {
        // That copy has closed: its controller is free.
        table.pid[i] = 0;
        table.key[i][0] = '\0';
        table.joined[i] = 0;
        continue;
      }
      if (i != me && device_key == table.key[i]) {
        return false;  // another copy's controller
      }
      if (!waiting && !table.key[i][0]) {
        waiting = i;
      }
    }
    if (!returning && waiting != me) {
      return false;  // a lower-numbered copy takes this one
    }
    table.pid[me] = GetCurrentProcessId();
    table.joined[me] = 1;
    table.assigned_key[me][0] = '\0';
    std::strncpy(table.key[me], device_key.c_str(),
                 InstanceTable::kKeySize - 1);
    table.key[me][InstanceTable::kKeySize - 1] = '\0';
    return true;
  }
#endif          // XE_PLATFORM_WIN32
  return true;  // no table: this copy takes the first controller pressed
}

void SDLInputDriver::OfferJoin(const std::string& device_key) {
#if XE_PLATFORM_WIN32
  if (!instance_table_) {
    return;
  }
  InstanceLock lock(instance_mutex_);
  if (!lock.locked()) {
    return;
  }
  auto& table = *instance_table_;
  if (!table.join_open) {
    return;
  }
  for (size_t i = 0; i < HID_SDL_USER_COUNT; i++) {
    if (device_key == table.key[i] || device_key == table.assigned_key[i]) {
      return;  // already a copy's
    }
  }
  for (size_t i = 0; i < HID_SDL_USER_COUNT; i++) {
    // Player 1's copy (0) never waits to join.
    if (i == 0 || !ProcessRunning(table.pid[i]) || table.joined[i] ||
        table.key[i][0] || table.assigned_key[i][0]) {
      continue;
    }
    std::strncpy(table.assigned_key[i], device_key.c_str(),
                 InstanceTable::kKeySize - 1);
    table.assigned_key[i][InstanceTable::kKeySize - 1] = '\0';
    table.join_requested[i] = 1;
    XELOGI("SDL split_screen: {} joins as player {}", device_key, i + 1);
    return;
  }
#endif  // XE_PLATFORM_WIN32
}

void SDLInputDriver::TakeAssignedController() {
#if XE_PLATFORM_WIN32
  if (!instance_table_ || instance_port_) {
    return;
  }
  const auto now = std::chrono::steady_clock::now();
  if (now - instance_assigned_check_ < std::chrono::milliseconds(250)) {
    return;
  }
  instance_assigned_check_ = now;
  std::string assigned;
  {
    InstanceLock lock(instance_mutex_);
    if (!lock.locked()) {
      return;
    }
    assigned = instance_table_->assigned_key[InstanceIndex()];
  }
  if (assigned.empty()) {
    return;
  }
  for (size_t i = 0; i < controllers_.size(); i++) {
    if (controllers_.at(i).sdl && controllers_.at(i).device_key == assigned &&
        ClaimForInstance(assigned, true)) {
      TakeInstanceController(i);
      return;
    }
  }
#endif  // XE_PLATFORM_WIN32
}

void SDLInputDriver::ReleaseInstanceClaim() {
#if XE_PLATFORM_WIN32
  if (instance_table_) {
    InstanceLock lock(instance_mutex_);
    const size_t me = InstanceIndex();
    if (instance_table_->pid[me] == GetCurrentProcessId()) {
      instance_table_->key[me][0] = '\0';
    }
  }
#endif  // XE_PLATFORM_WIN32
}

void SDLInputDriver::TakeInstanceController(size_t port) {
  instance_port_ = port;
  auto& state = controllers_.at(port);
  instance_last_key_ = state.device_key;
  state.used = true;
  state.state_changed = true;
  keystroke_states_.at(0) = {};
  UpdateXCapabilities(state, 0);
#if SDL_VERSION_ATLEAST(2, 0, 12)
  SDL_GameControllerSetPlayerIndex(state.sdl, cvars::controller_instance - 1);
#endif
  XELOGI("SDL: \"{}\" ({}) is this copy's controller (player {}'s copy).",
         SDL_GameControllerName(state.sdl), state.device_key,
         cvars::controller_instance);
}

std::string SDLInputDriver::DeviceKey(SDL_GameController* controller) const {
  auto joystick = SDL_GameControllerGetJoystick(controller);
  std::string base;
#if SDL_VERSION_ATLEAST(2, 24, 0)
  if (const char* path = SDL_JoystickPath(joystick)) {
    base = path;
  }
#endif
  if (base.empty()) {
    char guid[33];
    SDL_JoystickGetGUIDString(SDL_JoystickGetGUID(joystick), guid,
                              sizeof(guid));
    base = guid;
#if SDL_VERSION_ATLEAST(2, 0, 14)
    if (const char* serial = SDL_JoystickGetSerial(joystick)) {
      base += "/";
      base += serial;
    }
#endif
  }
  // Two devices can look the same (no path, the same model): number them.
  for (size_t n = 0;; n++) {
    std::string key = base + "#" + std::to_string(n);
    bool taken = false;
    for (const auto& other : controllers_) {
      if (other.sdl && other.sdl != controller && other.device_key == key) {
        taken = true;
        break;
      }
    }
    if (!taken) {
      return key;
    }
  }
}

std::optional<size_t> SDLInputDriver::GetControllerIndexFromInstanceID(
    SDL_JoystickID instance_id) {
  // Loop through our controllers and try to match the given ID.
  for (size_t i = 0; i < controllers_.size(); i++) {
    auto controller = controllers_.at(i).sdl;
    if (!controller) {
      continue;
    }
    auto joystick = SDL_GameControllerGetJoystick(controller);
    assert(joystick);
    auto joy_instance_id = SDL_JoystickInstanceID(joystick);
    assert(joy_instance_id >= 0);
    if (joy_instance_id == instance_id) {
      return i;
    }
  }
  return std::nullopt;
}

SDLInputDriver::ControllerState* SDLInputDriver::GetControllerState(
    uint32_t user_index) {
  if (user_index >= controllers_.size()) {
    return nullptr;
  }
  if (InstanceMode()) {
    // Only this copy's controller, as player 1.
    if (user_index != 0 || !instance_port_) {
      return nullptr;
    }
    user_index = static_cast<uint32_t>(*instance_port_);
  }
  auto controller = &controllers_.at(user_index);
  if (!controller->sdl) {
    return nullptr;
  }
  return controller;
}

bool SDLInputDriver::TestSDLVersion() const {
#if SDL_VERSION_ATLEAST(2, 0, 9)
  // SDL 2.0.9 or newer is required for simple rumble support and player
  // index.
  constexpr Uint8 min_patchlevel = 9;
#else
  // SDL 2.0.4 or newer is required to read game controller mappings from
  // file.
  constexpr Uint8 min_patchlevel = 4;
#endif

  SDL_version ver = {};
  SDL_GetVersion(&ver);
  if ((ver.major < 2) ||
      (ver.major == 2 && ver.minor == 0 && ver.patch < min_patchlevel)) {
    return false;
  }
  return true;
}

bool SDLInputDriver::IsGuitarSubtype(uint8_t sub_type) {
  return sub_type == XINPUT_DEVSUBTYPE_GUITAR ||
         sub_type == XINPUT_DEVSUBTYPE_GUITAR_ALTERNATE ||
         sub_type == XINPUT_DEVSUBTYPE_GUITAR_BASS;
}

bool SDLInputDriver::WhammyOnStick(size_t user_index) const {
  const auto& state = controllers_.at(user_index);
  if (!state.guitar || !state.whammy_on_trigger ||
      cvars::guitar_whammy_on_stick.empty()) {
    return false;
  }
  for (const auto& entry :
       xe::utf8::split(cvars::guitar_whammy_on_stick, ", ")) {
    size_t slot = 0;
    const auto parsed =
        std::from_chars(entry.data(), entry.data() + entry.size(), slot);
    if (parsed.ec == std::errc() && parsed.ptr == entry.data() + entry.size() &&
        slot == user_index) {
      return true;
    }
  }
  return false;
}

std::optional<uint8_t> SDLInputDriver::ForcedSubtypeForSlot(size_t user_index) {
  if (cvars::controller_subtypes.empty()) {
    return std::nullopt;
  }
  static const std::unordered_map<std::string, uint8_t> kinds = {
      {"gamepad", XINPUT_DEVSUBTYPE_GAMEPAD},
      {"guitar", XINPUT_DEVSUBTYPE_GUITAR},
      {"guitar_alternate", XINPUT_DEVSUBTYPE_GUITAR_ALTERNATE},
      {"guitar_bass", XINPUT_DEVSUBTYPE_GUITAR_BASS},
      {"drums", XINPUT_DEVSUBTYPE_DRUM_KIT},
      {"wheel", XINPUT_DEVSUBTYPE_WHEEL},
      {"arcade_stick", XINPUT_DEVSUBTYPE_ARCADE_STICK},
      {"arcade_pad", XINPUT_DEVSUBTYPE_ARCADE_PAD},
      {"flight_stick", XINPUT_DEVSUBTYPE_FLIGHT_STICK},
      {"dance_pad", XINPUT_DEVSUBTYPE_DANCE_PAD},
  };
  for (const auto& entry : xe::utf8::split(cvars::controller_subtypes, ",")) {
    const size_t colon = entry.find(':');
    if (colon == std::string_view::npos) {
      continue;
    }
    const auto trim = [](std::string_view value) {
      const size_t first = value.find_first_not_of(" \t");
      if (first == std::string_view::npos) {
        return std::string_view();
      }
      return value.substr(first, value.find_last_not_of(" \t") - first + 1);
    };
    const auto slot = trim(entry.substr(0, colon));
    const auto kind = trim(entry.substr(colon + 1));
    size_t slot_index = 0;
    const auto parsed =
        std::from_chars(slot.data(), slot.data() + slot.size(), slot_index);
    if (kind.empty() || parsed.ec != std::errc() ||
        parsed.ptr != slot.data() + slot.size() || slot_index != user_index) {
      continue;
    }
    const auto it = kinds.find(xe::utf8::lower_ascii(kind));
    if (it == kinds.end()) {
      XELOGW("SDL controller_subtypes: '{}' is not a known kind.", kind);
      return std::nullopt;
    }
    return it->second;
  }
  return std::nullopt;
}

void SDLInputDriver::UpdateXCapabilities(ControllerState& state,
                                         size_t user_index) {
  assert(state.sdl);
  uint16_t cap_flags = 0x0;

  // The RAWINPUT driver combines and enhances input from different APIs. For
  // details, see `SDL_rawinputjoystick.c`. This correlation however has latency
  // which might confuse games calling `GetCapabilities()` (The power level is
  // only available after the controller has been "touched"). Generally that
  // should not be a problem, when in doubt disable the RAWINPUT driver via hint
  // (env var).

  // Guess if we are wireless
  auto power_level =
      SDL_JoystickCurrentPowerLevel(SDL_GameControllerGetJoystick(state.sdl));
  if (power_level >= SDL_JOYSTICK_POWER_EMPTY &&
      power_level <= SDL_JOYSTICK_POWER_FULL) {
    cap_flags |= X_INPUT_CAPS_WIRELESS;
  }

  // Check if all navigational buttons are present
  static constexpr std::array<SDL_GameControllerButton, 6> nav_buttons = {
      SDL_CONTROLLER_BUTTON_START,     SDL_CONTROLLER_BUTTON_BACK,
      SDL_CONTROLLER_BUTTON_DPAD_UP,   SDL_CONTROLLER_BUTTON_DPAD_DOWN,
      SDL_CONTROLLER_BUTTON_DPAD_LEFT, SDL_CONTROLLER_BUTTON_DPAD_RIGHT,
  };
  for (auto it = nav_buttons.begin(); it < nav_buttons.end(); it++) {
    auto bind = SDL_GameControllerGetBindForButton(state.sdl, *it);
    if (bind.bindType == SDL_CONTROLLER_BINDTYPE_NONE) {
      cap_flags |= X_INPUT_CAPS_NO_NAVIGATION;
      break;
    }
  }

  auto& c = state.caps;
  c.type = 0x01;  // XINPUT_DEVTYPE_GAMEPAD
  // SDL's joystick types match the XInput subtypes up to the guitar.
  switch (SDL_JoystickGetType(SDL_GameControllerGetJoystick(state.sdl))) {
    case SDL_JOYSTICK_TYPE_GAMECONTROLLER:
      c.sub_type = XINPUT_DEVSUBTYPE_GAMEPAD;
      break;
    case SDL_JOYSTICK_TYPE_WHEEL:
      c.sub_type = XINPUT_DEVSUBTYPE_WHEEL;
      break;
    case SDL_JOYSTICK_TYPE_ARCADE_STICK:
      c.sub_type = XINPUT_DEVSUBTYPE_ARCADE_STICK;
      break;
    case SDL_JOYSTICK_TYPE_FLIGHT_STICK:
      c.sub_type = XINPUT_DEVSUBTYPE_FLIGHT_STICK;
      break;
    case SDL_JOYSTICK_TYPE_DANCE_PAD:
      c.sub_type = XINPUT_DEVSUBTYPE_DANCE_PAD;
      break;
    case SDL_JOYSTICK_TYPE_GUITAR:
      c.sub_type = XINPUT_DEVSUBTYPE_GUITAR;
      break;
    case SDL_JOYSTICK_TYPE_DRUM_KIT:
      c.sub_type = XINPUT_DEVSUBTYPE_DRUM_KIT;
      break;
    case SDL_JOYSTICK_TYPE_ARCADE_PAD:
      c.sub_type = XINPUT_DEVSUBTYPE_ARCADE_PAD;
      break;
    default:
      c.sub_type = XINPUT_DEVSUBTYPE_USB_KEYBOARD;  // XINPUT_DEVSUBTYPE_UNKNOWN
      break;
  }
  // SDL calls a guitar it does not recognise a game controller.
  if (const auto forced = ForcedSubtypeForSlot(user_index)) {
    c.sub_type = *forced;
  }
  state.guitar = IsGuitarSubtype(c.sub_type);
  state.whammy_on_trigger = SDL_GameControllerGetBindForAxis(
                                state.sdl, SDL_CONTROLLER_AXIS_TRIGGERLEFT)
                                .bindType != SDL_CONTROLLER_BINDTYPE_NONE;
  if (state.guitar && !state.whammy_seen) {
    // An untouched axis reads as the middle, which is the whammy held half
    // down. Start it where the bar rests.
    const int16_t resting = std::numeric_limits<int16_t>::min();
    if (state.state.gamepad.thumb_rx != resting) {
      state.state.gamepad.thumb_rx = resting;
      state.state_changed = true;
    }
  }
  c.flags = cap_flags;
  c.gamepad.buttons =
      0xF3FF | (cvars::guide_button ? X_INPUT_GAMEPAD_GUIDE : 0x0);
  c.gamepad.left_trigger = 0xFF;
  c.gamepad.right_trigger = 0xFF;
  c.gamepad.thumb_lx = static_cast<int16_t>(0xFFFFu);
  c.gamepad.thumb_ly = static_cast<int16_t>(0xFFFFu);
  c.gamepad.thumb_rx = static_cast<int16_t>(0xFFFFu);
  c.gamepad.thumb_ry = static_cast<int16_t>(0xFFFFu);
  c.vibration.left_motor_speed = 0xFFFFu;
  c.vibration.right_motor_speed = 0xFFFFu;
}

void SDLInputDriver::QueueControllerUpdate() {
  // To minimize consecutive event pumps do not queue before previous pump is
  // finished.
  bool is_queued = false;
  sdl_pumpevents_queued_.compare_exchange_strong(is_queued, true);
  if (!is_queued) {
    window()->app_context().CallInUIThread([this]() {
      SDL_PumpEvents();
      if (cvars::split_screen && InstanceMode()) {
        // A player who joined with a press seen by another copy.
        TakeAssignedController();
      }
      sdl_pumpevents_queued_ = false;
    });
  }
}

// Check if the analog inputs exceed their thresholds to become a button press
// and build the bitfield.
inline uint64_t SDLInputDriver::AnalogToKeyfield(
    const X_INPUT_GAMEPAD& gamepad) const {
  uint64_t f = 0;

  f |= static_cast<uint64_t>(gamepad.left_trigger > HID_SDL_TRIGG_THRES) << 16;
  f |= static_cast<uint64_t>(gamepad.right_trigger > HID_SDL_TRIGG_THRES) << 17;

  auto thumb_x = gamepad.thumb_lx;
  auto thumb_y = gamepad.thumb_ly;
  for (size_t i = 0; i <= 8; i = i + 8) {
    uint64_t u = thumb_y > HID_SDL_THUMB_THRES;
    uint64_t d = thumb_y < ~HID_SDL_THUMB_THRES;
    uint64_t r = thumb_x > HID_SDL_THUMB_THRES;
    uint64_t l = thumb_x < ~HID_SDL_THUMB_THRES;
    if (u && l) {
      u = l = 0;
      f |= uint64_t(1) << (22 + i);
    }
    if (u && r) {
      u = r = 0;
      f |= uint64_t(1) << (23 + i);
    }
    if (d && r) {
      d = r = 0;
      f |= uint64_t(1) << (24 + i);
    }
    if (d && l) {
      d = l = 0;
      f |= uint64_t(1) << (25 + i);
    }
    f |= u << (18 + i);
    f |= d << (19 + i);
    f |= r << (20 + i);
    f |= l << (21 + i);

    thumb_x = gamepad.thumb_rx;
    thumb_y = gamepad.thumb_ry;
  }
  return f;
}

}  // namespace sdl
}  // namespace hid
}  // namespace xe

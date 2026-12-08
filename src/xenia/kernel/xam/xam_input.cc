/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include <atomic>

#include "xenia/base/logging.h"
#include "xenia/emulator.h"
#include "xenia/hid/input.h"
#include "xenia/hid/input_system.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/util/shim_utils.h"
#include "xenia/kernel/xam/b360_bridge.h"
#include "xenia/kernel/xam/b360_xamlle.h"
#include "xenia/kernel/xam/xam_private.h"
#include "xenia/xbox.h"

DECLARE_bool(allow_mic_initialization);

namespace xe {
namespace kernel {
namespace xam {

using xe::hid::X_INPUT_CAPABILITIES;
using xe::hid::X_INPUT_CAPABILITIES_EX;
using xe::hid::X_INPUT_FLAG;
using xe::hid::X_INPUT_KEYSTROKE;
using xe::hid::X_INPUT_STATE;
using xe::hid::X_INPUT_VIBRATION;
using xe::hid::X_USER_DEVICE_CLASS;
using xe::hid::X_USER_DEVICE_TYPE;

dword_result_t XAutomationpUnbindController_entry(dword_t user_index) {
  if (user_index >= XUserMaxUserCount) {
    return 0;
  }

  return 1;
}
DECLARE_XAM_EXPORT1(XAutomationpUnbindController, kInput, kStub);

void XamResetInactivity_entry() {
  // Do we need to do anything?
}
DECLARE_XAM_EXPORT1(XamResetInactivity, kInput, kStub);

dword_result_t XamEnableInactivityProcessing_entry(dword_t inactivity_index,
                                                   dword_t enable) {
  // Enables/disables screen saver and auto shutoff
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamEnableInactivityProcessing, kInput, kStub);

dword_result_t XamInputGetCapabilitiesEx_entry(
    dword_t unk, dword_t user_index, dword_t flags,
    pointer_t<X_INPUT_CAPABILITIES_EX> caps) {
  if (unk > 1) {
    return X_ERROR_NOT_SUPPORTED;
  }

  // Fail-safe check
  if (!caps) {
    return X_ERROR_BAD_ARGUMENTS;
  }

  caps.Zero();

  if ((flags & X_INPUT_FLAG::X_INPUT_FLAG_ANY_USER) != 0) {
    // should trap
  }

  if ((flags & 4) != 0) {
    // should trap
  }

  uint32_t actual_user_index = user_index;
  if ((actual_user_index & XUserIndexAny) == XUserIndexAny ||
      (flags & X_INPUT_FLAG::X_INPUT_FLAG_ANY_USER)) {
    // Always pin user to 0.
    actual_user_index = 0;
  }

  uint32_t actual_flags = flags;
  if (!flags) {
    actual_flags = X_INPUT_FLAG::X_INPUT_FLAG_GAMEPAD |
                   X_INPUT_FLAG::X_INPUT_FLAG_KEYBOARD;
  }

  auto input_system = kernel_state()->emulator()->input_system();
  auto lock = input_system->lock();
  X_RESULT result =
      input_system->GetCapabilities(actual_user_index, actual_flags, caps);
  // Basically360 --b360_test_input: player 1's controller is there.
  if (result != X_ERROR_SUCCESS && actual_user_index == 0 &&
      b360::XamLleTestInputActive()) {
    caps.Zero();
    caps->type = 1;      // XINPUT_DEVTYPE_GAMEPAD
    caps->sub_type = 1;  // XINPUT_DEVSUBTYPE_GAMEPAD
    result = X_ERROR_SUCCESS;
  }
  return result;
}
DECLARE_XAM_EXPORT1(XamInputGetCapabilitiesEx, kInput, kSketchy);

// https://learn.microsoft.com/en-gb/windows/win32/api/xinput/nf-xinput-xinputgetcapabilities
dword_result_t XamInputGetCapabilities_entry(
    dword_t user_index, dword_t flags, pointer_t<X_INPUT_CAPABILITIES> caps) {
  X_HRESULT result;
  memset(caps, 0x0, sizeof(X_INPUT_CAPABILITIES));
  X_INPUT_CAPABILITIES_EX caps_ex = {};
  result = XamInputGetCapabilitiesEx_entry(1, user_index, flags, &caps_ex);
  if (!result) {
    std::memcpy(caps, &caps_ex, sizeof(X_INPUT_CAPABILITIES));
  }
  return result;
}
DECLARE_XAM_EXPORT1(XamInputGetCapabilities, kInput, kSketchy);

// https://msdn.microsoft.com/en-us/library/windows/desktop/microsoft.directx_sdk.reference.xinputgetstate(v=vs.85).aspx
dword_result_t XamInputGetState_entry(dword_t user_index, dword_t flags,
                                      pointer_t<X_INPUT_STATE> input_state) {
  if (input_state) {
    memset((void*)input_state.host_address(), 0, sizeof(X_INPUT_STATE));
  }
  if (user_index >= XUserMaxUserCount) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }

  // The Basically360 Guide up over the game: the game keeps running behind
  // it but doesn't get the presses meant for the Guide (as on the console).
  // Buttons still held when it closes (the A that answered it) stay hidden
  // from the game until they're let go - else the game sees them pressed
  // anew (Minecraft Store: A on a Marketplace window chose the pack again,
  // and the window came back, over and over).
  static std::atomic<uint16_t> held_from_guide[XUserMaxUserCount] = {};
  // Basically360: the Guide button opens the console's own Guide (with the
  // real xam.xex loaded) - seen here, on any controller read.
  static std::atomic<bool> guide_down[XUserMaxUserCount] = {};
  auto observe_guide = [&](uint16_t buttons) {
    const bool down = (buttons & 0x0400) != 0;
    if (down && !guide_down[user_index].exchange(true)) {
      b360::XamLleGuideButton(user_index);
    } else if (!down) {
      guide_down[user_index] = false;
    }
  };
  // (Basically360: the console's own xam.xex and its system apps read the
  // controllers through here too - they always get them, and while one of
  // their screens is up the title doesn't.)
  const bool system_caller = b360::XamLleCallerIsSystem();
  if (!system_caller && (kernel_state()->xam_state()->IsUIActive() ||
                         b360::GuideOpen() || b360::XamLleUiActive())) {
    // 58410A24
    X_INPUT_STATE discarded_state = {};
    auto input_system = kernel_state()->emulator()->input_system();
    auto lock = input_system->lock();
    X_RESULT r = input_system->GetState(
        user_index, !flags ? X_INPUT_FLAG::X_INPUT_FLAG_GAMEPAD : flags,
        &discarded_state);
    if (r == X_ERROR_SUCCESS) {
      observe_guide(discarded_state.gamepad.buttons |
                    (user_index == 0 ? b360::XamLleTestButtons() : 0));
    }
    held_from_guide[user_index] = 0xFFFF;  // (everything, until seen let go)
    return r;
  }

  // Games call this with a NULL state ptr, probably as a query.

  uint32_t actual_user_index = user_index;
  // chrispy: change this, logic is not right
  if ((actual_user_index & XUserIndexAny) == XUserIndexAny ||
      (flags & X_INPUT_FLAG::X_INPUT_FLAG_ANY_USER)) {
    // Always pin user to 0.
    actual_user_index = 0;
  }

  X_RESULT result;
  auto input_system = kernel_state()->emulator()->input_system();
  {
    auto lock = input_system->lock();
    result = input_system->GetState(
        user_index, !flags ? X_INPUT_FLAG::X_INPUT_FLAG_GAMEPAD : flags,
        input_state);
  }

  // Basically360 --b360_test_input: the scripted presses, as player 1's.
  if (actual_user_index == 0 && b360::XamLleTestInputActive()) {
    if (result != X_ERROR_SUCCESS && input_state) {
      memset((void*)input_state.host_address(), 0, sizeof(X_INPUT_STATE));
    }
    result = X_ERROR_SUCCESS;
    if (input_state) {
      static std::atomic<uint32_t> packet{1};
      const uint16_t test = b360::XamLleTestButtons();
      if (test) {
        input_state->gamepad.buttons = input_state->gamepad.buttons | test;
        input_state->packet_number = packet.fetch_add(1);
      }
    }
  }

  if (input_state && result == X_ERROR_SUCCESS) {
    observe_guide(input_state->gamepad.buttons);
    if (uint16_t held = held_from_guide[user_index].load()) {
      const uint16_t now_down = input_state->gamepad.buttons;
      held &= now_down;  // let go since: the game may have it again
      held_from_guide[user_index] = held;
      input_state->gamepad.buttons = now_down & ~held;
    }
    if (auto patch = kernel_state()->xmp_volume_patch()) {
      patch->OnInputPoll(input_state->packet_number);
    }
  }

  return result;
}
DECLARE_XAM_EXPORT2(XamInputGetState, kInput, kImplemented, kHighFrequency);

// https://msdn.microsoft.com/en-us/library/windows/desktop/microsoft.directx_sdk.reference.xinputsetstate(v=vs.85).aspx
dword_result_t XamInputSetState_entry(
    dword_t user_index,
    dword_t flags, /* flags, as far as i can see, is not used*/
    pointer_t<X_INPUT_VIBRATION> vibration) {
  if (user_index >= XUserMaxUserCount) {
    return X_E_DEVICE_NOT_CONNECTED;
  }
  if (!vibration) {
    return X_ERROR_BAD_ARGUMENTS;
  }

  auto input_system = kernel_state()->emulator()->input_system();
  auto lock = input_system->lock();
  return input_system->SetState(user_index, vibration);
}
DECLARE_XAM_EXPORT1(XamInputSetState, kInput, kImplemented);

// https://learn.microsoft.com/en-gb/windows/win32/api/xinput/nf-xinput-xinputgetkeystroke
// Same as non-ex, just takes a pointer to user index.
dword_result_t XamInputGetKeystrokeEx_entry(
    lpdword_t user_index_ptr, dword_t flags,
    pointer_t<X_INPUT_KEYSTROKE> keystroke) {
  // user index = index or XUSER_INDEX_ANY
  // flags = XINPUT_FLAG_GAMEPAD (| _ANYUSER | _ANYDEVICE)

  if (!keystroke) {
    return X_ERROR_BAD_ARGUMENTS;
  }

  keystroke.Zero();

  // (Basically360: the console's own xam.xex and its system apps always get
  // the keys; while one of their screens is up the title doesn't.)
  const bool system_caller = b360::XamLleCallerIsSystem();
  if (!system_caller && kernel_state()->xam_state()->IsUIActive()) {
    return X_ERROR_SUCCESS;
  }

  if (!system_caller && (b360::GuideOpen() || b360::XamLleUiActive())) {
    // Read and dropped, so the Guide's presses don't reach the game once it's
    // closed.
    auto input_system = kernel_state()->emulator()->input_system();
    auto lock = input_system->lock();
    for (uint32_t i = 0; i < XUserMaxUserCount; i++) {
      while (input_system->GetKeystroke(i, flags, keystroke) ==
             X_ERROR_SUCCESS) {
      }
    }
    keystroke.Zero();
    return X_ERROR_EMPTY;
  }

  uint32_t user_index = *user_index_ptr;
  // Basically360 --b360_test_input: the scripted presses, as player 1's.
  {
    uint16_t vk = 0, key_flags = 0;
    if (((user_index & XUserIndexAny) == XUserIndexAny || user_index == 0 ||
         (flags & X_INPUT_FLAG::X_INPUT_FLAG_ANY_USER)) &&
        b360::XamLleTestKeystroke(&vk, &key_flags)) {
      keystroke->virtual_key = vk;
      keystroke->flags = key_flags;
      keystroke->user_index = 0;
      *user_index_ptr = 0;
      return X_ERROR_SUCCESS;
    }
  }
  auto input_system = kernel_state()->emulator()->input_system();
  auto lock = input_system->lock();
  bool any_user = (flags & X_INPUT_FLAG::X_INPUT_FLAG_ANY_USER) != 0;
  if ((user_index & XUserIndexAny) == XUserIndexAny) {
    // XUSER_INDEX_ANY: a key from whichever controller has one, as on the
    // console (the keyboard may be standing in for a controller other than
    // the first).
    any_user = true;
    user_index = 0;
  }

  if (any_user) {
    // That flag means we should iterate over every connected controller and
    // check which one have pending request.
    X_RESULT result = X_ERROR_DEVICE_NOT_CONNECTED;
    for (uint32_t i = 0; i < XUserMaxUserCount; i++) {
      X_RESULT user_result = input_system->GetKeystroke(i, flags, keystroke);

      // Return result from first user that have pending request
      if (user_result == X_ERROR_SUCCESS) {
        *user_index_ptr = keystroke->user_index;
        return user_result;
      }
      // Connected but nothing pressed: "empty", not "no controller".
      if (user_result == X_ERROR_EMPTY) {
        result = X_ERROR_EMPTY;
      }
    }
    return result;
  }

  auto result = input_system->GetKeystroke(user_index, flags, keystroke);

  if (XSUCCEEDED(result)) {
    *user_index_ptr = keystroke->user_index;
  }
  return result;
}
DECLARE_XAM_EXPORT1(XamInputGetKeystrokeEx, kInput, kImplemented);

dword_result_t XamInputGetKeystroke_entry(
    dword_t user_index, dword_t flags, pointer_t<X_INPUT_KEYSTROKE> keystroke) {
  uint32_t actual_user_index = user_index;
  return XamInputGetKeystrokeEx_entry(&actual_user_index, flags, keystroke);
}
DECLARE_XAM_EXPORT1(XamInputGetKeystroke, kInput, kImplemented);

X_HRESULT_result_t XamUserGetDeviceContext_entry(dword_t user_index,
                                                 dword_t device_type,
                                                 lpdword_t out_ptr) {
  // Games check the result - usually with some masking.
  // If this function fails they assume zero, so let's fail AND
  // set zero just to be safe.
  *out_ptr = 0;
  if (kernel_state()->xam_state()->IsUserSignedIn(user_index) ||
      (user_index & XUserIndexAny) == XUserIndexAny) {
    if (device_type == X_USER_DEVICE_CLASS::DEVICE_CLASS_MIC &&
        cvars::allow_mic_initialization) {  // Microphone
      *out_ptr = X_USER_DEVICE_TYPE::DEVICE_TYPE_MIC_2;
    } else {
      *out_ptr = (uint32_t)user_index;
    }
    return X_E_SUCCESS;
  } else {
    return X_E_DEVICE_NOT_CONNECTED;
  }
}
DECLARE_XAM_EXPORT1(XamUserGetDeviceContext, kInput, kStub);

X_HRESULT_result_t XamInputNonControllerGetRawEx_entry(
    dword_t device_id, lpdword_t buffer_ptr, lpdword_t buffer_length_ptr,
    lpword_t state_ptr) {
  if (device_id != 5 && device_id != 6) {
    return X_ERROR_INVALID_PARAMETER;
  }
  if (!state_ptr || !buffer_length_ptr || !buffer_ptr) {
    return X_ERROR_INVALID_PARAMETER;
  }

  if (*buffer_length_ptr == 0 || *buffer_length_ptr > hid::kPortalBufferSize) {
    return X_ERROR_INVALID_PARAMETER;
  }

  auto portal = kernel_state()->emulator()->input_system()->GetPortal();
  if (!portal) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }

  uint32_t bytes_read = *buffer_length_ptr;
  uint16_t state = 0;

  const auto result = portal->Read(
      {kernel_memory()->TranslateVirtual(buffer_ptr.guest_address()),
       *buffer_length_ptr},
      bytes_read, state);

  if (XSUCCEEDED(result)) {
    *buffer_length_ptr = bytes_read;
    *state_ptr = state;
  }
  return result;
}
DECLARE_XAM_EXPORT1(XamInputNonControllerGetRawEx, kInput, kSketchy);

X_HRESULT_result_t XamInputNonControllerSetRawEx_entry(dword_t device_id,
                                                       lpdword_t buffer_ptr,
                                                       dword_t buffer_length) {
  if (device_id != 5 && device_id != 6) {
    return X_ERROR_INVALID_PARAMETER;
  }
  if (!buffer_ptr || !buffer_length || buffer_length > hid::kPortalBufferSize) {
    return X_ERROR_INVALID_PARAMETER;
  }

  auto portal = kernel_state()->emulator()->input_system()->GetPortal();
  if (!portal) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }

  return portal->Write(
      {kernel_memory()->TranslateVirtual(buffer_ptr.guest_address()),
       buffer_length});
}
DECLARE_XAM_EXPORT1(XamInputNonControllerSetRawEx, kInput, kSketchy);

X_HRESULT_result_t XamInputNonControllerGetRaw_entry(
    lpword_t state_ptr, lpdword_t buffer_length_ptr, lpdword_t buffer_ptr) {
  return XamInputNonControllerGetRawEx_entry(5, buffer_ptr, buffer_length_ptr,
                                             state_ptr);
}
DECLARE_XAM_EXPORT1(XamInputNonControllerGetRaw, kInput, kSketchy);

X_HRESULT_result_t XamInputNonControllerSetRaw_entry(dword_t buffer_length,
                                                     lpdword_t buffer_ptr) {
  // Normally there are handled separatelly with different first param, but
  // whatever.
  return XamInputNonControllerSetRawEx_entry(5, buffer_ptr, buffer_length);
}
DECLARE_XAM_EXPORT1(XamInputNonControllerSetRaw, kInput, kSketchy);

}  // namespace xam
}  // namespace kernel
}  // namespace xe

DECLARE_XAM_EMPTY_REGISTER_EXPORTS(Input);

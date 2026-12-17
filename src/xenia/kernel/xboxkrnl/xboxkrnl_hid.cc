/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/emulator.h"
#include "xenia/hid/input_system.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/util/shim_utils.h"
#include "xenia/kernel/xboxkrnl/xboxkrnl_private.h"

namespace xe {
namespace kernel {
namespace xboxkrnl {

dword_result_t HidReadKeys_entry(dword_t unk1, unknown_t unk2, unknown_t unk3) {
  /* TODO(gibbed):
   * Games check for the following errors:
   *   0xC000009D - translated to 0x48F  - ERROR_DEVICE_NOT_CONNECTED
   *   0x103      - translated to 0x10D2 - ERROR_EMPTY
   * Other errors appear to be ignored?
   *
   * unk1 is 0
   * unk2 is a pointer to &unk3[2], possibly a 6-byte buffer
   * unk3 is a pointer to a 20-byte buffer
   */
  return 0xC000009D;
}
DECLARE_XBOXKRNL_EXPORT1(HidReadKeys, kInput, kStub);

// Basically360: when a controller was last used (interrupt time, 100 ns
// since boot). xam's screen dimmer asks for it (with each player's pad and
// its own record of input) to tell whether anyone's played lately - without
// it the dimmer read whatever was on its stack, and the screen went dim at
// random, with or without input, and stayed dim.
dword_result_t HidGetLastInputTime_entry(lpqword_t time_ptr) {
  if (!time_ptr) {
    return X_STATUS_INVALID_PARAMETER;
  }
  auto input_system = kernel_state()->emulator()->input_system();
  *time_ptr = input_system ? input_system->last_input_interrupt_time() : 0;
  return X_STATUS_SUCCESS;
}
DECLARE_XBOXKRNL_EXPORT1(HidGetLastInputTime, kInput, kImplemented);

// A chatpad's last keystroke: there's none (xam then goes by the rest).
dword_result_t XInputdGetLastTextInputTime_entry(dword_t user_index,
                                                 lpqword_t time_ptr) {
  return 0xC000009D;  // STATUS_DEVICE_NOT_CONNECTED
}
DECLARE_XBOXKRNL_EXPORT1(XInputdGetLastTextInputTime, kInput, kStub);

}  // namespace xboxkrnl
}  // namespace kernel
}  // namespace xe

DECLARE_XBOXKRNL_EMPTY_REGISTER_EXPORTS(Hid);

/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/base/cvar.h"
#include "xenia/base/logging.h"
#include "xenia/cpu/processor.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/util/shim_utils.h"
#include "xenia/kernel/xam/b360_messages.h"
#include "xenia/kernel/xam/b360_xamlle.h"
#include "xenia/kernel/xam/xam_private.h"
#include "xenia/kernel/xboxkrnl/xboxkrnl_error.h"
#include "xenia/kernel/xevent.h"
#include "xenia/kernel/xthread.h"
#include "xenia/xbox.h"

namespace xe {
namespace kernel {
namespace xam {

dword_result_t XMsgInProcessCall_entry(dword_t app, dword_t message,
                                       dword_t arg1, dword_t arg2) {
  // Basically360: Xenia's XMsgInProcessCall in place of the console's xam.xex's
  // (b360_xam_lle_hle_exports) - the console's own code (its Guide...) gets
  // Xenia's answer only for the Xbox Live logon state (b360_local_live: "the
  // logon is done", so its Guide is online as the dashboard is), its friends
  // and its messages; its other messages go to its own XMsgInProcessCall.
  // xam.xex itself gets the friends alone, for its gamer card (someone's
  // profile, or beside their message): the card looks for them in the friends
  // list first, and stayed blank when it couldn't have the list.
  if (const uint32_t own = b360::XamLleXMsgFallback()) {
    // (Only for its system apps - the HUD asks this for the Guide. Told
    // "connected", xam's own start-up stopped, waiting for a network it
    // doesn't have.)
    const bool answered =
        app == 0xFC &&
        (b360::XamLleCallerIsSysApp() ? b360msg::AnswersSystemApps(message)
                                      : b360msg::AnswersGamerCard(message));
    if (!answered && b360::XamLleCallerIsSystem()) {
      if (auto thread = XThread::GetCurrentThread()) {
        uint64_t args[] = {app.value(), message.value(), arg1.value(),
                           arg2.value()};
        return uint32_t(kernel_state()->processor()->Execute(
            thread->thread_state(), own, args, xe::countof(args)));
      }
    }
  }
  auto result = kernel_state()->app_manager()->DispatchMessageSync(app, message,
                                                                   arg1, arg2);
  if (result == X_ERROR_NOT_FOUND) {
    XELOGE("XMsgInProcessCall: app {:08X} undefined",
           static_cast<uint32_t>(app));
  }
  return result;
}
DECLARE_XAM_EXPORT1(XMsgInProcessCall, kNone, kImplemented);

dword_result_t XMsgSystemProcessCall_entry(dword_t app, dword_t message,
                                           dword_t buffer,
                                           dword_t buffer_length) {
  auto result = kernel_state()->app_manager()->DispatchMessageAsync(
      app, message, buffer, buffer_length);
  if (result == X_ERROR_NOT_FOUND) {
    XELOGE("XMsgSystemProcessCall: app {:08X} undefined",
           static_cast<uint32_t>(app));
  }
  return result;
}
DECLARE_XAM_EXPORT1(XMsgSystemProcessCall, kNone, kImplemented);

X_HRESULT xeXMsgStartIORequestEx(uint32_t app, uint32_t message,
                                 uint32_t overlapped_ptr, uint32_t buffer_ptr,
                                 uint32_t buffer_length,
                                 X_TASK_ARGS* xam_task_args_ptr) {
  auto result = kernel_state()->app_manager()->DispatchMessageAsync(
      app, message, buffer_ptr, buffer_length);
  if (result == X_E_NOTFOUND) {
    XELOGE("XMsgStartIORequestEx: app {:08X} undefined", app);
    result = X_E_INVALIDARG;
    XThread::SetLastError(X_ERROR_NOT_FOUND);
  }
  if (overlapped_ptr) {
    kernel_state()->CompleteOverlappedImmediate(overlapped_ptr, result);
    result = X_ERROR_IO_PENDING;
  }
  if (result == X_ERROR_SUCCESS || result == X_ERROR_IO_PENDING) {
    XThread::SetLastError(0);
  }
  return result;
}

dword_result_t XMsgStartIORequestEx_entry(
    dword_t app, dword_t message, pointer_t<XAM_OVERLAPPED> overlapped_ptr,
    dword_t buffer_ptr, dword_t buffer_length,
    pointer_t<X_TASK_ARGS> xam_task_args_ptr) {
  return xeXMsgStartIORequestEx(app, message, overlapped_ptr, buffer_ptr,
                                buffer_length, xam_task_args_ptr);
}
DECLARE_XAM_EXPORT1(XMsgStartIORequestEx, kNone, kImplemented);

dword_result_t XMsgStartIORequest_entry(
    dword_t app, dword_t message, pointer_t<XAM_OVERLAPPED> overlapped_ptr,
    dword_t buffer_ptr, dword_t buffer_length) {
  // Basically360: sending a message and adding, removing or answering a friend
  // go to the dashboard. The console's own system apps' other requests go to
  // its own xam, as if they had called it.
  if (app == 0xFC) {
    if (auto result = b360msg::StartRequest(message, buffer_ptr, buffer_length,
                                            overlapped_ptr.guest_address())) {
      return *result;
    }
  }
  if (b360::XamLleCallerIsSysApp()) {
    const uint32_t own = b360::XamLleExport(0x1F7);
    auto thread = XThread::GetCurrentThread();
    if (own && thread) {
      uint64_t args[] = {app.value(), message.value(),
                         overlapped_ptr.guest_address(), buffer_ptr.value(),
                         buffer_length.value()};
      return uint32_t(kernel_state()->processor()->Execute(
          thread->thread_state(), own, args, xe::countof(args)));
    }
  }
  return xeXMsgStartIORequestEx(app, message, overlapped_ptr, buffer_ptr,
                                buffer_length, nullptr);
}
DECLARE_XAM_EXPORT1(XMsgStartIORequest, kNone, kImplemented);

dword_result_t XMsgCancelIORequest_entry(
    pointer_t<XAM_OVERLAPPED> overlapped_ptr, dword_t wait) {
  if (!overlapped_ptr) {
    return X_ERROR_INVALID_PARAMETER;
  }
  // A request Xenia runs later (on its deferred queue) is really cancelled:
  // it won't run and write into buffers the title frees after this call.
  if (kernel_state()->CancelOverlappedDeferred(overlapped_ptr.guest_address(),
                                               wait != 0)) {
    return X_ERROR_SUCCESS;
  }
  X_HANDLE event_handle = XOverlappedGetEvent(overlapped_ptr);
  if (event_handle && wait) {
    auto ev =
        kernel_state()->object_table()->LookupObject<XEvent>(event_handle);
    if (ev) {
      ev->Wait(0, 0, true, nullptr);
    }
  }

  return 0;
}
DECLARE_XAM_EXPORT1(XMsgCancelIORequest, kNone, kImplemented);

dword_result_t XMsgCompleteIORequest_entry(
    pointer_t<XAM_OVERLAPPED> overlapped_ptr, dword_t result,
    dword_t extended_error, dword_t length) {
  kernel_state()->CompleteOverlappedImmediateEx(overlapped_ptr, result,
                                                extended_error, length);
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT2(XMsgCompleteIORequest, kNone, kImplemented, kSketchy);

dword_result_t XamGetOverlappedResult_entry(
    pointer_t<XAM_OVERLAPPED> overlapped_ptr, lpdword_t length_ptr,
    dword_t wait) {
  uint32_t result = X_STATUS_SUCCESS;

  if (overlapped_ptr->result != X_ERROR_IO_PENDING) {
    result = overlapped_ptr->result;
  } else if (wait && overlapped_ptr->event) {
    auto ev = kernel_state()->object_table()->LookupObject<XEvent>(
        overlapped_ptr->event);
    result = ev->Wait(3, 1, 0, nullptr);
  } else {
    result = X_STATUS_TIMEOUT;
  }

  if (result == X_STATUS_TIMEOUT) {
    return X_ERROR_IO_INCOMPLETE;
  }

  if (XFAILED(result)) {
    return XThread::GetLastError();
  }

  if (length_ptr) {
    *length_ptr = overlapped_ptr->length;
  }

  return result;
}
DECLARE_XAM_EXPORT2(XamGetOverlappedResult, kNone, kImplemented, kSketchy);

}  // namespace xam
}  // namespace kernel
}  // namespace xe

DECLARE_XAM_EMPTY_REGISTER_EXPORTS(Msg);

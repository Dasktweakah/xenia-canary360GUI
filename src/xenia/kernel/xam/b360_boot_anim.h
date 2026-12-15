/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Basically360: the console's boot animation before the dashboard.          *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XAM_B360_BOOT_ANIM_H_
#define XENIA_KERNEL_XAM_B360_BOOT_ANIM_H_

#include "xenia/kernel/user_module.h"
#include "xenia/kernel/xobject.h"
#include "xenia/kernel/xthread.h"

namespace xe {
namespace kernel {
namespace xam {
namespace b360 {

// As the console powers on: the boot animation of the dashboard's era
// (--b360_boot_animation) plays first, then the dashboard starts.
//
// bootanim.xex is a DLL with no entry point. Its export 1 (module handle)
// draws the animation and plays its sound, then holds the last pose until
// export 2 is called: export 2(0) lets it finish at the end of the animation,
// export 2(1) stops it at once. Export 1 then returns.
//
// Called by LaunchModule with the dashboard's main thread (created suspended,
// not yet resumed). If a boot animation is to play, it starts on its own
// thread and the dashboard starts loading beside it (or, without
// b360_boot_animation_overlap, is held with one more suspend); a host thread
// lets the animation finish. Returns whether the boot animation is playing.
bool StartBootAnimation(const object_ref<UserModule>& dash,
                        const object_ref<XThread>& dash_thread);

// Called first in the Vd* exports that would take the graphics over (engines,
// ring buffer, interrupt callback, display mode, swap): while the boot
// animation plays, a call that isn't from its own code waits until it's over
// - so the dashboard loads during the animation, then draws once it's done,
// as the console's kernel does.
void WaitForBootAnimation(const char* call);

}  // namespace b360
}  // namespace xam
}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XAM_B360_BOOT_ANIM_H_

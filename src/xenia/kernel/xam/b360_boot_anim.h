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
// thread, the dashboard's main thread gets one more suspend (so the launcher's
// Resume doesn't start it), and a host thread lets the animation finish and
// then resumes the dashboard. Returns whether the boot animation is playing.
bool StartBootAnimation(const object_ref<UserModule>& dash,
                        const object_ref<XThread>& dash_thread);

}  // namespace b360
}  // namespace xam
}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XAM_B360_BOOT_ANIM_H_

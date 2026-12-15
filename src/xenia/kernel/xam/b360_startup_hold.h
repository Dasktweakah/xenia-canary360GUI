/**
 ******************************************************************************
 * Basically360: the dashboard's loading screen after the boot animation.    *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XAM_B360_STARTUP_HOLD_H_
#define XENIA_KERNEL_XAM_B360_STARTUP_HOLD_H_

#include <cstdint>

namespace xe {
namespace kernel {
namespace xam {
namespace b360 {

// On the console the dashboard comes up while the profile is still signing
// in to Xbox LIVE: it shows its own loading screen until the sign-in is done,
// then Home. Xenia signs in at once, so the dashboard jumped straight to
// Home. With b360_startup_signin, the sign-in is held back from the time the
// dashboard starts (after the boot animation) until Basically360 says its
// start-up work is done (named event Local\Basically360StartupReady), for at
// least b360_startup_hold_min_ms and at most b360_startup_hold_max_ms.

// True while profiles show as signed in locally rather than to Xbox LIVE.
bool HoldingLiveSignIn();

// True if the profiles named in the config sign in after the hold instead of
// at boot (b360_startup_signin = profile); the profile manager hands them
// over with DeferSignIn.
bool DeferringProfileSignIn();
void DeferSignIn(uint8_t slot, uint64_t xuid);

// The dashboard starts now (the boot animation is over or there is none):
// the hold's clock starts.
void BeginStartupHold();
// Not the console's start-up (a game, a dashboard switch): no hold.
void SkipStartupHold();

}  // namespace b360
}  // namespace xam
}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XAM_B360_STARTUP_HOLD_H_

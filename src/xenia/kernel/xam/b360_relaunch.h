/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Basically360: the 360's own dashboard (dash.xex) starting a game and the  *
 * game going back to it - Xenia runs one title at a time, so it starts      *
 * itself again on the next one.                                             *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XAM_B360_RELAUNCH_H_
#define XENIA_KERNEL_XAM_B360_RELAUNCH_H_

#include <cstdint>
#include <string>
#include <vector>

namespace xe {
namespace kernel {
namespace xam {
namespace b360 {

// The title this Xenia was started on (its command line's target), "" if none.
std::string CommandLineTarget();

// Starts this Xenia again - the same program and options, the profiles signed
// in now on their controllers (in place of any the command line gave) - on
// target ("": none, so the title in the loader data runs), with
// --b360_return_to=return_to when that isn't "" (where to go back when the
// title asks for the dashboard). options ("--name=value") replace this one's
// options of the same name, or are added. The config is saved and this one
// closes. Returns only if the new one couldn't be started.
bool RelaunchXenia(const std::string& target, const std::string& return_to,
                   const std::vector<std::string>& options = {});

// RelaunchXenia for a dashboard switch, with no window closing and opening
// in view (the picture is already faded to black): this one pauses, starts
// the next one with --b360_fade_from_pid (it starts black), on the same spot
// (full screen or the same window placement), and waits for it to say its
// window is up (SignalHandOff) - up to a minute - before closing. Returns
// only if the next one couldn't be started or closed before taking over; this
// one is running again then.
bool HandOffXenia(const std::string& target,
                  const std::vector<std::string>& options);

// In the Xenia taking over: tells the one with process ID from_pid (waiting
// in HandOffXenia) that it may close, and brings this one's window to the
// front.
void SignalHandOff(uint32_t from_pid);

// (--b360_dash_resident) The 360's own dashboard starting a game: the game
// runs in a second Xenia (target "": the title in the loader data) set to just
// close when it's done (--b360_return_to=resident); this one hides its window
// and pauses until that one has closed, then comes back. Returns false if the
// second one couldn't be started.
bool RunGameBeside(const std::string& target);

}  // namespace b360
}  // namespace xam
}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XAM_B360_RELAUNCH_H_

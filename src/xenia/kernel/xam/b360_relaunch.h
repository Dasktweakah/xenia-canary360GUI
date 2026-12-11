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

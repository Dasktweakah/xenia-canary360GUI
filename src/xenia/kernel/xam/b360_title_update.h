/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Basically360: a game's update offered as the 360's own dashboard starts   *
 * it, in the console's own window.                                          *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XAM_B360_TITLE_UPDATE_H_
#define XENIA_KERNEL_XAM_B360_TITLE_UPDATE_H_

#include <cstdint>
#include <string>

namespace xe {
namespace kernel {
namespace xam {
namespace b360 {

// The resident 360 dashboard starting a game (the title in the loader data;
// title_id 0 when only its path is known). When the Basically360 dashboard has
// a newer update for it than the one Xenia has, the console asks first
// ("Update Required"), the dashboard goes on drawing behind the question, and
// the game starts once it's answered: updated, or as it is. Without one, or
// without the console's own windows, it's RunGameBeside. Returns false if the
// game couldn't be started.
bool StartGameFromDash(uint32_t title_id, const std::string& path);

// The game started once that question is answered, on the dashboard's own
// thread: RunGameBeside stops every other one for as long as the game runs.
// Called for each of the dashboard's frames (VdSwap).
void StartPendingGame();

}  // namespace b360
}  // namespace xam
}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XAM_B360_TITLE_UPDATE_H_

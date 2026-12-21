/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Basically360: logs where Xenia is stuck when its window stops answering.  *
 ******************************************************************************
 */

#ifndef XENIA_APP_B360_UI_WATCHDOG_H_
#define XENIA_APP_B360_UI_WATCHDOG_H_

namespace xe {
class Emulator;
namespace ui {
class WindowedAppContext;
}  // namespace ui
}  // namespace xe

namespace xe {
namespace app {
namespace b360 {

// --b360_ui_watchdog: a thread of its own asks the window's (UI) thread for a
// sign of life four times a second. When the UI thread hasn't answered for 2
// seconds - Windows calls the window "Not Responding" at 5 - it logs where
// the UI thread is (its host call stack) and where every emulator thread is,
// then how long the freeze lasted once the window answers again.
// Call from the UI thread (its handle is taken there). Windows only.
void StartUiWatchdog(ui::WindowedAppContext& app_context, Emulator* emulator);
void StopUiWatchdog();

}  // namespace b360
}  // namespace app
}  // namespace xe

#endif  // XENIA_APP_B360_UI_WATCHDOG_H_

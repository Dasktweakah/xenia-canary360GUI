/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Basically360: the fade to black and back around a dashboard switch.       *
 ******************************************************************************
 */

#ifndef XENIA_APP_B360_DASH_FADE_H_
#define XENIA_APP_B360_DASH_FADE_H_

#include "xenia/ui/immediate_drawer.h"
#include "xenia/ui/presenter.h"
#include "xenia/ui/ui_drawer.h"

namespace xe {
namespace app {

// Switching dashboards from the Dashboard screen: the Xenia switching away
// fades its picture to black, and the next one (which takes the same window
// over) starts black and fades in once the new dashboard draws. This drawer
// lays black over the guest output (and xam's overlay) by
// kernel::xam::b360::DashFadeLevel(); Xenia's own dialogs stay on top.
class DashFadeDrawer final : public ui::UIDrawer {
 public:
  void SetImmediateDrawer(ui::ImmediateDrawer* immediate_drawer) {
    immediate_drawer_ = immediate_drawer;
  }

  void Draw(ui::UIDrawContext& context) override;

 private:
  ui::ImmediateDrawer* immediate_drawer_ = nullptr;
};

}  // namespace app
}  // namespace xe

#endif  // XENIA_APP_B360_DASH_FADE_H_

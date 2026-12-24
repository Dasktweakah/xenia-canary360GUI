/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Basically360: the console's own windows in the running dashboard's look.   *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XAM_B360_WINDOW_THEME_H_
#define XENIA_KERNEL_XAM_B360_WINDOW_THEME_H_

namespace xe {
namespace kernel {
class UserModule;
}  // namespace kernel
}  // namespace xe

namespace xe {
namespace kernel {
namespace xam {
namespace b360 {

// The console's system windows (the Guide, message boxes, Sign In, the
// keyboard, the gamer card...) are drawn by one xam.xex, 17559's, whichever
// dashboard runs, so on Blades, NXE and Kinect they came up in Metro's look and
// wording. With a window theme for the running dashboard's family
// (<b360_window_themes>\Blades, \NXE, \Kinect, \MetroV1, \Metro - laid out as
// ReLIVE's Themes folder is: theme.ini and a package, res.xzp), xam's XUI is
// handed the theme's file in place of its own as it opens each one: the skin,
// the scenes theme.ini's [Hooks] lists, and pictures and sounds by name.
// xam.xex and its apps aren't changed on disk.
//
// Called once the console's xam is loaded and patched, before any of its code
// runs (it loads its skin as it starts). Does nothing without a theme.
void ApplyWindowTheme(UserModule* xam);

}  // namespace b360
}  // namespace xam
}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XAM_B360_WINDOW_THEME_H_

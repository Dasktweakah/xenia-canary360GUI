/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Basically360: a game in the 360's disc tray for the dashboard. The real   *
 * dashboards (NXE, Kinect, Metro) read \Device\Cdrom0\default.xex for the   *
 * disc's title, name and icon, and the disc's NXEArt package for the "Play  *
 * Game" tile picture (nxeslot.jpg) and background (nxebg.jpg).              *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XAM_B360_DISC_TRAY_H_
#define XENIA_KERNEL_XAM_B360_DISC_TRAY_H_

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "xenia/xbox.h"

namespace xe {
namespace kernel {
namespace xam {
namespace b360 {

// With --b360_disc set and no disc already mounted (a title started from a
// folder, like the dashboard), mounts that game as the disc in the tray
// (\Device\Cdrom0) and closes the tray. Call before the title starts.
void PutDiscInTray();

// The pretend disc is mounted (whether or not the tray is closed).
bool DiscMounted();

// The pretend disc is mounted and the tray is closed on it.
bool DiscInTray();

// The title ID of the pretend disc's default.xex (0 if unknown).
uint32_t DiscTitleId();

// For starting the disc's game from the dashboard: the host path to give the
// next Xenia (the package, image or default.xex), and the path inside it.
// False if the pretend disc isn't in the tray or launch_path isn't on it.
bool DiscLaunchTarget(std::string_view launch_path, std::string* host_path,
                      std::string* path_inside);

// Xbox LIVE's picture of a game for the dashboards' "Play Game" tile, asked
// for as /global/<title ID>/<locale>/discintray.jpg (NXE, Kinect: en-US;
// Metro: zz-zz): discintray.jpg, else nxeslot.jpg, from that title's Disc
// art folder (b360_disc_art, or "b360\Disc art\<Title ID>" beside
// xenia_canary.exe). False if the path isn't one or there's no picture.
bool DiscTrayPicture(std::string_view path, std::filesystem::path* file,
                     std::vector<uint8_t>* body);

// XamContentOpenFileInternal: opens the package (or folder) at guest path as
// root_name ("NXEART" -> NXEART:\). Returns a Win32 error.
uint32_t OpenContentFile(std::string_view root_name, std::string_view path);

// XamContentClose for a root OpenContentFile opened. False if it isn't one.
bool CloseContentFile(std::string_view root_name);

}  // namespace b360
}  // namespace xam
}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XAM_B360_DISC_TRAY_H_

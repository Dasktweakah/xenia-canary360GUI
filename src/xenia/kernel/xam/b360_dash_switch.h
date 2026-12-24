/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Basically360: switching between the 360's own dashboards (Blades, NXE,    *
 * Kinect, Metro) from a Dashboard screen inside their own settings.         *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XAM_B360_DASH_SWITCH_H_
#define XENIA_KERNEL_XAM_B360_DASH_SWITCH_H_

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace xe {
namespace kernel {
class UserModule;
}  // namespace kernel
}  // namespace xe

namespace xe {
namespace kernel {
namespace xam {
namespace b360 {

// The build of the 360 dashboard running now (6770, 9199, 13604, 17502...),
// from its dash.xex's own version; 0 when the title isn't the dashboard.
uint32_t DashBuild();

// The first dashboard that opens a page when it's told to while it runs
// (notification 0x80040016, see XamLoaderRebootToDash): no Blades (1888 to
// 6770) knows it, every NXE, Kinect and Metro (7258 to 17559) does.
constexpr uint32_t kFirstDashWithCommands = 7258;

// A package (XUIZ) of the dashboard's dash.xex, asked for by name through
// XexGetModuleSection: when <b360_dash_patches>\<build>\<name>.xzp is there,
// a copy of that file in guest memory (its size in *size), made once and
// given every time after; otherwise address, unchanged. The dashboard's own
// files are never changed.
uint32_t PatchDashSection(const std::string& name, uint32_t address,
                          uint32_t* size);

// Blades before 6683 (1888 to 5787) take their gamer card from xam's
// "gamercrd" section, but run on 17559's xam, whose gamer card is a newer
// package (XUIZ 3, XUIB 8 scenes) their XUI can't read: the signed-in Games
// blade is never built and the dash crashes (1888 is only guarded).
// A section of xam's that the dashboard asks for, from
//   <b360_dash_patches>/<build>/xam/<name>.xzp, or for those Blades
//   <b360_dash_patches>/xam before 6683/<name>.xzp
// (for gamercrd: Blades 6770's own "gamercar" section, XUIZ 1 with XUIB 5
// scenes), in guest memory; otherwise address, unchanged.
constexpr uint32_t kFirstDashWithOwnGamercard = 6683;
uint32_t PatchXamSection(const std::string& name, uint32_t address,
                         uint32_t* size);

// A path the dashboard opened (NtCreateFile/NtOpenFile). The patched
// Dashboard screen's rows point at file://game:/b360switch/<build>.xur: such a
// path starts Xenia again on that dashboard (b360_dashboards says where its
// dash.xex is) and returns true - the open then fails as not found. Any other
// path returns false.
bool CheckDashSwitch(std::string_view guest_path);

// A module xam asked to load (XexLoadExecutable). While the dashboard runs,
// the console's own xam starts the dashboard again by loading
// \SystemRoot\dash.xex (Guide > Xbox Home > Yes). Xenia can't load a second
// dash.xex over the running one (the new image's code crashed reading memory
// that isn't there), so that starts Xenia again on the dash.xex it runs now,
// faded over like a dashboard switch, and returns true (doesn't return if the
// new Xenia took over). Anything else, or if Xenia couldn't start again,
// returns false.
bool CheckDashReload(std::string_view module_path);

// Starts Xenia again on target (a dash.xex, or the Avatar Editor) with options
// added to this one's command line: faded over (b360_dash_fade_ms) or a plain
// restart. Doesn't return when that works; false if it couldn't start (still
// running here).
bool StartFaded(const std::string& target,
                const std::vector<std::string>& options);

// Starts Xenia again on the dash.xex it runs now, faded over like a dashboard
// switch - with the launch data set now (the page to open) if
// keep_launch_data. Returns false if it couldn't, true if a switch is already
// on its way; otherwise it doesn't return.
bool RestartDash(bool keep_launch_data);

// Called as each module finishes loading. For a Kinect (13604) or Metro
// (17502) dash.xex with a patched consoles package set up, changes its code in
// memory (its file is never changed): System Settings greys out Initial Setup
// by its place in the list (7th row on Kinect, 8th on Metro); the Dashboard
// row now sits above it, so that place moves one row down, and the Dashboard
// screens (the same scene class, other lists) are left alone. A few
// instructions go in the image's .reloc section, which Xenia never reads.
void PatchDashCode(UserModule* module);

// The fade to black around a switch, for the window's fade drawer: 0 clear, 1
// black. The Xenia switching away fades out (b360_dash_fade_ms), then hands
// its window over to the next one, which starts black and fades in once the
// new dashboard has drawn (b360_dash_fade_hold_ms after its first frame).
// Called on the UI thread as each frame is painted.
float DashFadeLevel();

// The fade drawer painted its first frame (black) in a Xenia taking over from
// another (b360_fade_from_pid): the one handing over may close now.
void DashFadeFirstPaint();

}  // namespace b360
}  // namespace xam
}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XAM_B360_DASH_SWITCH_H_

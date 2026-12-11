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

namespace xe {
namespace kernel {
namespace xam {
namespace b360 {

// The build of the 360 dashboard running now (6770, 9199, 13604, 17502...),
// from its dash.xex's own version; 0 when the title isn't the dashboard.
uint32_t DashBuild();

// A package (XUIZ) of the dashboard's dash.xex, asked for by name through
// XexGetModuleSection: when <b360_dash_patches>\<build>\<name>.xzp is there,
// a copy of that file in guest memory (its size in *size), made once and
// given every time after; otherwise address, unchanged. The dashboard's own
// files are never changed.
uint32_t PatchDashSection(const std::string& name, uint32_t address,
                          uint32_t* size);

// A path the dashboard opened (NtCreateFile/NtOpenFile). The patched
// Dashboard screen's rows point at file://game:/b360switch/<build>.xur: such a
// path starts Xenia again on that dashboard (b360_dashboards says where its
// dash.xex is) and returns true - the open then fails as not found. Any other
// path returns false.
bool CheckDashSwitch(std::string_view guest_path);

}  // namespace b360
}  // namespace xam
}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XAM_B360_DASH_SWITCH_H_

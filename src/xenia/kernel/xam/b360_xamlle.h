/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Basically360: the console's own xam.xex code, run for its system screens. *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XAM_B360_XAMLLE_H_
#define XENIA_KERNEL_XAM_B360_XAMLLE_H_

#include <cstdint>

namespace xe {
namespace kernel {
namespace xam {
namespace b360 {

// With --b360_xam_lle: the user's own xam.xex (17559) loaded at its own
// address (0x815F0000) as a module whose startup isn't run, the words of
// --b360_xam_lle_patches written into it, then the routines of
// --b360_xam_lle_calls called one by one on a system-process thread (the
// console's xam runs as the system process: its Direct3D then uses the
// system's device), each one's result logged. Called once, before the title's
// main thread starts. Returns whether xam.xex is loaded.
bool StartXamLle();

// Whether the real xam.xex is loaded (StartXamLle succeeded).
bool XamLleLoaded();

// Whether a module is that xam.xex: its DllMain is never called by Xenia (it
// would start the whole of the console's xam) - the harness calls what it
// wants of it.
bool IsXamLleModule(const void* user_module);

// The real xam.xex's own export for an ordinal (0 if it isn't loaded or has no
// such export).
uint32_t XamLleExport(uint16_t ordinal);

}  // namespace b360
}  // namespace xam
}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XAM_B360_XAMLLE_H_

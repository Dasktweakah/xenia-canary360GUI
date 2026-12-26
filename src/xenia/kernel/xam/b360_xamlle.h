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
#include <functional>
#include <string_view>

namespace xe {
namespace cpu {
class XexModule;
}  // namespace cpu
namespace kernel {
namespace xam {
namespace b360 {

// With --b360_xam_lle: the user's own xam.xex (17559) loaded at its own
// address (0x815F0000) as a module whose startup isn't run (named "xam", so
// Xenia treats it as already started: threads get only its DLL_THREAD_ATTACH,
// which records its module handle), the words of
// --b360_xam_lle_patches written into it, then the routines of
// --b360_xam_lle_calls called one by one on a system-process thread (the
// console's xam runs as the system process: its Direct3D then uses the
// system's device), each one's result logged. Called once, before the title's
// main thread starts. Returns whether xam.xex is loaded.
bool StartXamLle();

// --b360_console_windows: turns the settings above on (called first thing in
// Emulator::Setup, before guest memory is set up).
void ApplyConsoleWindowsPreset();

// Just the loading part of StartXamLle (it calls this itself when needed):
// called before the title's module loads, so the title's imports can be
// pointed at the real xam.xex (b360_xam_lle_forward).
bool LoadXamLle();

// With --b360_xam_lle_forward: the real xam.xex's export for an ordinal the
// title imports, when it's in b360_xam_lle_forward_ordinals (its system
// screens) or, for the dashboard (title_id FFFE07D1),
// b360_xam_lle_forward_dash_ordinals; 0 otherwise (and always for payment,
// Marketplace and Gold screens).
uint32_t XamLleTitleImport(uint16_t ordinal, uint32_t title_id);

// Whether the real xam.xex is loaded (StartXamLle succeeded).
bool XamLleLoaded();

// Whether the real xam.xex has a system screen up (its own XamIsUIActive).
bool XamLleUiActive();

// Whether the current guest call came from the real xam.xex or one of the
// console's system apps (by its return address).
bool XamLleCallerIsSystem();

// The real xam.xex's own export for an ordinal (0 if it isn't loaded or has no
// such export).
uint32_t XamLleExport(uint16_t ordinal);

// For a system app's xam import (a module bound to \Device\Flash\ or loaded
// as $flash_<name>, between 0x90000000 and the dashboard): the real xam.xex's
// export for the ordinal, so hud.xex, signin.xex... run against the console's
// own xam. 0 when the import stays on Xenia's xam (not such a module,
// b360_xam_lle off, or the ordinal listed in b360_xam_lle_hle_imports).
uint32_t XamLleSysAppImport(uint32_t module_base, std::string_view bound_path,
                            uint16_t ordinal);

// With --b360_xam_lle_hooks: patches the listed routines of a system app
// that's just been loaded (its imports set up, before it runs) so each entry
// is logged. Called by the loader for every module.
void XamLleHookModule(cpu::XexModule* module);

// With --b360_xam_lle_guide: the Guide button was pressed on a controller -
// opens the console's own Guide (on its own thread).
void XamLleGuideButton(uint32_t user_index);

// --b360_test_input: scripted presses for player 1 (testing without a
// controller). Whether any are set; the next keystroke (KEYDOWN, then its
// KEYUP on the following call) if one is due; the buttons held right now.
bool XamLleTestInputActive();

// With XamEnumerate (250) among b360_xam_lle_hle_exports: a copy of the real
// xam's XamEnumerate start (then on into the rest of it) - Xenia's
// XamEnumerate calls it for handles that aren't its own enumerators (xam's
// own, made by its code). 0 when there's none.
uint32_t XamLleEnumerateFallback();
// The real xam's XamShowMessageBoxUI (or Ex) the title's message boxes with
// buttons go to, 0 when they stay with Xenia (b360_xam_lle_forward).
uint32_t XamLleMessageBox(bool ex);

// With XMsgInProcessCall (1F4) in b360_xam_lle_hle_exports: the console's own
// XMsgInProcessCall, for its own code's messages Xenia leaves to it (all but
// the Xbox Live logon state, with b360_local_live); 0 if not there.
uint32_t XamLleXMsgFallback();

// Runs guest code (the real xam's, through Processor::Execute) on a new thread
// of the system process, never holding up the title's.
void XamLleRunAsync(const char* name, std::function<void()> work);

// Tells everything that listens for notifications: the titles and system apps
// that listen through Xenia, and those that listen through the console's own
// xam (its Guide pages). From a thread that can run guest code.
void XamLleBroadcast(uint32_t id, uint32_t data);

// Whether the caller is one of the console's system apps (hud.xex...), not
// xam.xex itself - by its return address.
bool XamLleCallerIsSysApp();
// The avatar asset pack is mounted as AvatarAssetPack: (b360_online.cc,
// MountSysExt): the dashboard's avatar calls go to the console's own xam,
// whose built-in avatar app (avatarcore, app F2) reads the pack from there.
void XamLleUseConsoleAvatars();
bool XamLleTestKeystroke(uint16_t* virtual_key, uint16_t* flags);
uint16_t XamLleTestButtons();

}  // namespace b360
}  // namespace xam
}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XAM_B360_XAMLLE_H_

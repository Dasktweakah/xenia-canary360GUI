/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Basically360: the 360 dashboard's online modules (dash.social.lex ...)    *
 * from the user's own console's System Auxiliary partition ("online"),      *
 * read at run time.                                                         *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XAM_B360_ONLINE_H_
#define XENIA_KERNEL_XAM_B360_ONLINE_H_

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

namespace xe {
namespace kernel {
namespace xam {
namespace b360 {

// The folder with the online modules (--b360_online_dir, or online\20449700
// beside the title's xex), empty if there's none. Mounted as ONLINE: the
// first time it's asked for.
std::filesystem::path OnlineDir();

// A module's guest path ("ONLINE:\dash.social.lex") if it's there, else "".
std::string OnlineModulePath(const std::string& name);

// Whether a module (by its file name) is one of the online modules the
// console's xam loads itself, as one of its system apps - the Guide's Friends
// and Messages (Guide.Friends.xex). Only that one: the payment, sign-up and
// multiplayer ones are never loaded.
bool IsOnlineSystemApp(std::string_view name);

// The 360 dashboard's own "epix" section asked for: its offline home layout
// (dashhome-offline.xml) gets the online Social channel (Dash.Social.lex) in
// place of the offline one when dash.social.lex is there. The section itself
// is read-only (it's part of the dashboard's image), so the patched layout is
// a copy: its guest address is returned, made once and given every time after
// (the section's own address when there's nothing to patch).
uint32_t PatchDashHome(uint32_t section_address, uint32_t section_size);

// The same swap in a home layout served as the Xbox LIVE one (dashhome.xml,
// see b360_live_web.cc). Metro V2 (16091-17559) leaves the offline Social
// channel out of a LIVE layout, so without it there's no "social" tab. False
// (the layout as it was) without dash.social.lex or an offline Social channel.
bool UseOnlineSocial(std::string* layout);

// The user's own copy of their console's System Extended partition
// (--b360_sysext_dir: system.manifest, 20449700\, Content\0000000000000000\
// FFFE07DF\00008000\FFFE07DF00000002 - the avatar asset pack...), mounted
// read-only as \Device\Harddisk0\SystemExtPartition (SysExt:) before the title
// loads, as the console's kernel mounts it. Nothing when the setting is empty.
void MountSysExt();

}  // namespace b360
}  // namespace xam
}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XAM_B360_ONLINE_H_

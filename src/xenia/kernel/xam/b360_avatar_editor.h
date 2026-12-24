/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Basically360: the console's own Avatar Editor (AvatarEditor.xex), opened   *
 * from any of the 360's dashboards and going back to it.                     *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XAM_B360_AVATAR_EDITOR_H_
#define XENIA_KERNEL_XAM_B360_AVATAR_EDITOR_H_

#include <cstdint>
#include <filesystem>
#include <string_view>

namespace xe {
namespace kernel {
class UserModule;
namespace xam {
namespace b360 {

// The user's own copy of the console's AvatarEditor.xex: in the System
// Extended partition copy (b360_sysext_dir), 20449700\AvatarEditor.xex. Empty
// when it isn't there.
std::filesystem::path AvatarEditorPath();

// The file name (no folder, any case) is AvatarEditor.xex.
bool IsAvatarEditorName(std::string_view name);

// The title running now is the Avatar Editor.
bool AvatarEditorRunning();

// Customize Avatar: starts Xenia again on AvatarEditor.xex, set to come back to
// the title running now (the dashboard), faded over like a dashboard switch.
// The launch data the dashboard set goes with it. Doesn't return when that
// works; false if there's no editor or it couldn't start.
bool LaunchAvatarEditor();

// The same, with the launch data XamLaunchAvatarEditor makes: the controller,
// a page number (0) and where to start: "" the editor's own menu,
// "storelist:storefront" the Avatar Store.
bool LaunchAvatarEditorAt(uint32_t user_index, uint32_t page,
                          std::u16string_view place);

// The Avatar Editor going back to the dashboard it was opened from
// (b360_return_to), with the launch data it set if keep_launch_data. Doesn't
// return when that works; false when the title isn't the editor or wasn't
// opened from a dashboard.
bool LeaveAvatarEditor(bool keep_launch_data);

// NXE and Kinect dashboards ask XamPackageManagerGetExperienceMode just before
// opening the editor and only go on with flag 2 (the avatar experience is
// installed), else they ask for a system update. True when the code after
// return_address goes on to AvatarEditor.xex and the editor is there. (Flag 2
// for every caller would also start Kinect's hand cursor.)
bool AsksForAvatarEditor(uint32_t return_address);

// The editor's question to Xbox LIVE (XLiveBase service 0x12B) before a photo
// of the avatar becomes the gamer picture: whether it's the avatar LIVE has.
// The answer is yes. (block = the packed call, as in b360_title_storage.cc.)
// False when it's another question.
bool AnswerAvatarCheck(uint32_t message, uint32_t buffer_ptr,
                       uint32_t buffer_length);

// Called when a title's module has loaded, before it runs: the editor gets a
// guard against a race between two of its own threads. Nothing for others.
void PatchAvatarEditor(UserModule* module);

}  // namespace b360
}  // namespace xam
}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XAM_B360_AVATAR_EDITOR_H_

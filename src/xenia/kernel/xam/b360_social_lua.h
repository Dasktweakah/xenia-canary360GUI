/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Basically360: the Friends and Avatar Store tiles on the Metro dashboards'  *
 * built-in Social page.                                                      *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XAM_B360_SOCIAL_LUA_H_
#define XENIA_KERNEL_XAM_B360_SOCIAL_LUA_H_

#include <cstdint>
#include <string>
#include <vector>

namespace xe {
namespace kernel {
namespace xam {
namespace b360 {

// The tiles call the Avatar Editor with these for the controller, which stand
// for "in the Avatar Store" and "the Friends page" (XamLaunchAvatarEditor).
// They're the 360's own numbers for no user and any user; the dashboard's Lua
// only lets 0 to 3, 0xFE and 0xFF through.
constexpr uint32_t kAvatarStoreUser = 0xFE;
constexpr uint32_t kFriendsPageUser = 0xFF;

// The dashboard's own copy of its Social page (section "soclua": compiled Lua
// in a XUIZ package) is the one for consoles that aren't on Xbox LIVE. Its
// Friends and Avatar Store tiles are only invitations to join LIVE, which here
// restart the dashboard. The later Metro dashboards get their online Social
// page instead (UseOnlineSocial), but the first ones have only this one.
//
// This makes the tiles buttons that call the page's own
// Social.LaunchAvatarEditor, like Customize Avatar on the avatar's page. The
// page has no call of its own for the console's Friends page.
// package = the whole section; false (and unchanged) if it has neither tile.
bool AddSocialButtons(std::vector<uint8_t>* package, bool friends, bool store);

// XexGetModuleSection for the dashboard's own sections: a copy of soclua with
// those buttons, for the Friends page and Avatar Editor that are there. Any
// other section as it is.
uint32_t PatchSocialSection(const std::string& name, uint32_t address,
                            uint32_t* size);

}  // namespace b360
}  // namespace xam
}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XAM_B360_SOCIAL_LUA_H_

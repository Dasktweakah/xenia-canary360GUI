/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Basically360: the Avatar Store tile on the Metro dashboards' built-in      *
 * Social page.                                                               *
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

// The tile opens the Avatar Editor with this for the controller, which stands
// for "in the Avatar Store" (XamLaunchAvatarEditor). It's the 360's own number
// for no user; the dashboard's Lua only lets 0 to 3, 0xFE and 0xFF through.
constexpr uint32_t kAvatarStoreUser = 0xFE;

// The dashboard's own copy of its Social page (section "soclua": compiled Lua
// in a XUIZ package) is the one for consoles that aren't on Xbox LIVE. Its
// Avatar Store tile is only an invitation to join LIVE, which here restarts the
// dashboard. The later Metro dashboards get their online Social page instead
// (UseOnlineSocial), but the first ones have only this one.
//
// This makes the tile a button that calls the page's own
// Social.LaunchAvatarEditor, like Customize Avatar on the avatar's page.
// package = the whole section; false (and unchanged) if it hasn't that tile.
bool AddAvatarStoreButton(std::vector<uint8_t>* package);

// XexGetModuleSection for the dashboard's own sections: a copy of soclua with
// that button, when the Avatar Editor is there. Any other section as it is.
uint32_t PatchSocialSection(const std::string& name, uint32_t address,
                            uint32_t* size);

}  // namespace b360
}  // namespace xam
}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XAM_B360_SOCIAL_LUA_H_

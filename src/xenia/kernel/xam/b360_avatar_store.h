/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Basically360: the Avatar Editor's Avatar Store, open again with the user's *
 * own collection of avatar items (b360_avatar_items.h).                      *
 ******************************************************************************
 * AvatarEditor.xex asks Xbox LIVE for the store's front page, then its       *
 * catalog for games, stores and offers, and xam.xex downloads the items      *
 * themselves to try them on. All of it is answered here from the collection. *
 * Nothing reaches the network, and "buying" costs nothing: it puts the item  *
 * on the console's hard drive.                                               *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XAM_B360_AVATAR_STORE_H_
#define XENIA_KERNEL_XAM_B360_AVATAR_STORE_H_

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace xe {
namespace cpu {
class XexModule;
}  // namespace cpu
namespace kernel {
namespace xam {
namespace b360store {

// There's a collection to sell from (b360_avatar_items_dir).
bool Enabled();

// The store's Xbox LIVE settings, for the Avatar Editor.
std::optional<std::string> HiveValue(const std::string& name);

// The purchase history's host, which has no folder in the web folder.
bool ServesHost(const std::string& host);

// Answers a request to the pretend web host if it's one of the store's.
bool Serve(const std::string& host, const std::string& object,
           const std::string& request_body, std::vector<uint8_t>* body,
           std::string* content_type);

// Buying an offer, for the title's thread that asked: the console's own box
// asks first, then the item goes in the closet (b360_avatar_closet.h). False
// when there's no such item or no box.
bool Buy(uint32_t user_index, uint64_t offer_id);

// xam.xex's downloads of avatar items and their pictures (from the collection,
// or the closet) and its list of the items in the closet.
void ApplyXam(cpu::XexModule* xam);

}  // namespace b360store
}  // namespace xam
}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XAM_B360_AVATAR_STORE_H_

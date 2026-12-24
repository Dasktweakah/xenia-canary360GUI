/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Basically360: the avatar items the user owns, on the console's hard drive. *
 ******************************************************************************
 * As on the console, an owned avatar item is a package of type 00009000 in   *
 * the content folder, named by its asset ID:                                 *
 *   0000000000000000/<title ID>/00009000/<32 digits>                         *
 * either the console's own file (copied from its hard drive) or a folder     *
 * with asset_V2.bin and icon.png in it, which is what buying from the Avatar *
 * Store makes (b360_avatar_store.h). The Avatar Editor lists them all under  *
 * Change My Style, and any title can draw an avatar that wears them.         *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XAM_B360_AVATAR_CLOSET_H_
#define XENIA_KERNEL_XAM_B360_AVATAR_CLOSET_H_

#include <array>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "xenia/kernel/xam/b360_avatar_items.h"

namespace xe {
namespace kernel {
namespace xam {
namespace b360closet {

struct Owned {
  std::array<uint8_t, 16> id{};
  std::u16string name;
  uint32_t sub_category = 0;  // what kind of shirt, hat...
  bool colourable = false;    // it comes in several colours
  uint8_t skeletons = 0;      // the avatar bodies it's made for (2: all since
                              // the 2010 system update)
  std::filesystem::path path;

  uint32_t mask() const;  // the parts of the avatar it goes on
  uint32_t body() const;  // 1 male, 2 female, 3 both
};

// Every owned item, by name.
std::vector<Owned> All();

// The asset ID (8-4-4-4-12 digits) is of an owned item.
bool Owns(std::string_view id);

// Puts an item of the collection in the closet. False if it can't be read or
// written.
bool Add(const b360items::Collection& items, const b360items::Item& item);

// An owned item's model, or its picture (PNG).
bool Read(std::string_view id, bool picture, std::vector<uint8_t>* out);

}  // namespace b360closet
}  // namespace xam
}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XAM_B360_AVATAR_CLOSET_H_

/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Basically360: the user's own collection of avatar items, for the Avatar    *
 * Store (b360_avatar_store.h).                                               *
 ******************************************************************************
 * The collection is a folder (b360_avatar_items_dir) of                      *
 *   <game or brand>\<item>\<asset ID>.bin    the item as Xbox LIVE sent it   *
 *                          <asset ID>.xml    its page in the store           *
 *                          thumbm.png, boxartlg.jpg...  the page's pictures  *
 * Many items have only the .bin. A list of it all is kept in                 *
 * b360\Avatar Store beside the program, so only new folders are read again.  *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XAM_B360_AVATAR_ITEMS_H_
#define XENIA_KERNEL_XAM_B360_AVATAR_ITEMS_H_

#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace xe {
namespace kernel {
namespace xam {
namespace b360items {

struct Item {
  std::string id;      // the asset ID: 8-4-4-4-12 digits, lower case
  std::string shelf;   // the game's or brand's folder
  std::string folder;  // the item's folder in it
  std::string title;
  std::string description;
  uint64_t offer_id = 0;
  uint32_t price = 0;    // Microsoft Points
  uint32_t ratings = 0;  // how many people rated it
  uint32_t rating_id = 0;
  std::string start_date;  // YYYY-MM-DDTHH:MM:SS
  std::string product_id;  // the product instance (another GUID)
  std::string content_id;  // base64 of its package's 20-byte ID
  bool has_page = false;   // it has the .xml
  bool package = false;    // it's a console package, not a .bin
  // The ways to it: kind (13150 costumes... with 13209 hoodies in it), stores
  // (every level, 14001 at the top) and games (title IDs).
  std::vector<uint32_t> kinds;
  std::vector<uint32_t> stores;
  std::vector<uint32_t> games;
  // Files in its folder ("" when there's none).
  std::string picture;            // 128x128
  std::string box;                // a game's or brand's box, 219x300
  uint32_t box_title = 0;         // whose box it is
  std::string second_box;         // another one
  uint32_t second_box_title = 0;  //

  uint32_t title_id() const;
  // The parts of the avatar it goes on (8 shirt, 0x10 trousers, 0x40 hat...).
  uint32_t mask() const;
  // 1 male, 2 female, 3 both.
  uint32_t body() const;
  // It's earned in a game, not sold.
  bool is_award() const;
};

struct Category {
  uint32_t parent = 0;
  std::string name;
};

struct Collection {
  std::vector<Item> items;                       // what the store sells
  std::unordered_map<std::string, Item> awards;  // by ID
  std::unordered_map<std::string, size_t> by_id;
  std::unordered_map<uint64_t, size_t> by_offer;
  std::map<uint32_t, Category> stores;                // the 14000 system
  std::map<uint32_t, Category> kinds;                 // the 13000 system
  std::map<uint32_t, std::string> games;              // title ID -> name
  std::map<uint32_t, std::pair<size_t, bool>> boxes;  // title ID -> an item
                                                      // (second = second_box)

  const Item* Find(std::string_view id) const;
  const Item* FindOffer(uint64_t offer_id) const;
};

// The store with everything in it ("Life Style").
constexpr uint32_t kAllStores = 14001;
constexpr uint32_t kAllKinds = 13001;

// The collection's folder, or empty.
std::filesystem::path Root();

// What's known of the collection now (never null). The first call reads the
// kept list, and starts looking through the folder for what isn't in it on a
// thread of its own - always in the Avatar Editor, else only when an earlier
// look was never finished.
std::shared_ptr<const Collection> Get(bool look_again);

// A file of an item's.
std::filesystem::path FileOf(const Item& item, std::string_view name);
// Its model (what xam wears).
bool ReadAsset(const Item& item, std::vector<uint8_t>* out);

bool ReadFile(const std::filesystem::path& path, std::vector<uint8_t>* out);
// A file inside a console package (STFS).
bool ReadPackageFile(const std::filesystem::path& path, std::string_view name,
                     std::vector<uint8_t>* out);
// The names of a package's model and picture.
constexpr char kAssetName[] = "asset_V2.bin";
constexpr char kPictureName[] = "icon.png";

// An item's picture (PNG, 128x128, or 300x300 when there's one that big and
// large is asked for), or one of the part of the avatar it goes on.
std::vector<uint8_t> PictureOf(const Item& item, bool large);
std::vector<uint8_t> PartPicture(uint32_t mask);

}  // namespace b360items
}  // namespace xam
}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XAM_B360_AVATAR_ITEMS_H_

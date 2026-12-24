/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Basically360: the user's own collection of avatar items.                   *
 ******************************************************************************
 */

#include "xenia/kernel/xam/b360_avatar_items.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <set>
#include <thread>

#include "xenia/base/cvar.h"
#include "xenia/base/filesystem.h"
#include "xenia/base/logging.h"
#include "xenia/base/string.h"
#include "xenia/base/threading.h"
#include "xenia/base/utf8.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/util/shim_utils.h"
#include "xenia/kernel/xam/content_manager.h"
#include "xenia/kernel/xam/xcontent/xcontent_package.h"
#include "xenia/vfs/device.h"
#include "xenia/vfs/entry.h"
#include "xenia/vfs/file.h"

DEFINE_path(
    b360_avatar_items_dir, "",
    "Basically360: your folder of avatar items for the Avatar Store (its "
    "\"Items\" folder: <game or brand>/<item>/<asset ID>.bin, with the .xml "
    "and pictures beside it when there are any). Empty: the store is closed.",
    "Live");

namespace xe {
namespace kernel {
namespace xam {
namespace b360items {

namespace {

#include "xenia/kernel/xam/b360_avatar_part_pictures.inc"

// The kept list's first line: another version is read again from the folder.
constexpr char kListHeader[] = "Basically360 avatar items 2";

// An item's folder as last read.
struct Folder {
  int64_t stamp = 0;  // when it last changed
  std::vector<Item> items;
};

using Shelf = std::map<std::string, Folder>;  // item folder -> its items

struct Known {
  std::map<std::string, Shelf> shelves;  // game or brand folder -> its items
  std::map<uint32_t, Category> stores;
  std::map<uint32_t, Category> kinds;
  std::map<uint32_t, std::string> games;
  bool finished = false;  // a look through the folder got to its end
};

std::mutex mutex_;
std::shared_ptr<const Collection> now_ = std::make_shared<Collection>();
bool loaded_ = false;
bool looking_ = false;

std::filesystem::path ListPath() {
  return xe::filesystem::GetExecutableFolder() / "b360" / "Avatar Store" /
         "items.txt";
}

int64_t StampOf(const std::filesystem::directory_entry& entry) {
  std::error_code ec;
  const auto time = entry.last_write_time(ec);
  return ec ? 0 : int64_t(time.time_since_epoch().count());
}

// The text of a page's element ("" if it isn't there), and where it ended.
std::string_view Element(std::string_view xml, std::string_view name,
                         size_t* at = nullptr) {
  const std::string open = "<" + std::string(name) + ">";
  const std::string close = "</" + std::string(name) + ">";
  const size_t from = xml.find(open, at ? *at : 0);
  if (from == std::string_view::npos) {
    return {};
  }
  const size_t begin = from + open.size();
  const size_t end = xml.find(close, begin);
  if (end == std::string_view::npos) {
    return {};
  }
  if (at) {
    *at = end + close.size();
  }
  return xml.substr(begin, end - begin);
}

std::string Text(std::string_view xml) {
  static const std::pair<std::string_view, std::string_view> kNames[] = {
      {"&amp;", "&"},
      {"&lt;", "<"},
      {"&gt;", ">"},
      {"&quot;", "\""},
      {"&apos;", "'"}};
  std::string out;
  for (size_t i = 0; i < xml.size();) {
    if (xml[i] == '&') {
      bool named = false;
      for (const auto& [name, value] : kNames) {
        if (xml.substr(i, name.size()) == name) {
          out += value;
          i += name.size();
          named = true;
          break;
        }
      }
      if (named) {
        continue;
      }
    }
    // (tabs and line ends would break the kept list)
    out += uint8_t(xml[i]) < 0x20 ? ' ' : xml[i];
    ++i;
  }
  return out;
}

uint32_t Number(std::string_view text) {
  return uint32_t(std::strtoul(std::string(text).c_str(), nullptr, 10));
}

uint32_t Hex(std::string_view text) {
  return uint32_t(std::strtoul(std::string(text).c_str(), nullptr, 16));
}

bool IsAssetId(std::string_view id) {
  if (id.size() != 36) {
    return false;
  }
  for (size_t i = 0; i < id.size(); ++i) {
    const bool dash = i == 8 || i == 13 || i == 18 || i == 23;
    if (dash ? id[i] != '-' : !std::isxdigit(uint8_t(id[i]))) {
      return false;
    }
  }
  return true;
}

void AddOnce(std::vector<uint32_t>* list, uint32_t value) {
  if (value && std::find(list->begin(), list->end(), value) == list->end()) {
    list->push_back(value);
  }
}

// The title ID in a box picture's address
// (.../66acd000-77fe-1000-9115-d802<title ID>/1033/boxartlg.jpg).
uint32_t BoxTitle(std::string_view url) {
  const size_t name = url.find("/1033/");
  return name != std::string_view::npos && name >= 8
             ? Hex(url.substr(name - 8, 8))
             : 0;
}

// An item's page in the store, as Xbox LIVE's catalog sent it.
void ReadPage(const std::string& xml, Item* item, Known* known) {
  const size_t entry = xml.find("<a:entry");
  if (entry == std::string::npos) {
    return;
  }
  const std::string_view page = std::string_view(xml).substr(entry);
  std::string title = Text(Element(page, "fullTitle"));
  if (title.empty()) {
    title = Text(Element(page, "a:title"));
  }
  if (!title.empty()) {
    item->title = title;
  }
  item->description = Text(Element(page, "fullDescription"));
  std::string_view offer = Element(page, "hexOfferId");
  if (offer.substr(0, 2) == "0x") {
    item->offer_id =
        std::strtoull(std::string(offer.substr(2)).c_str(), nullptr, 16);
  }
  item->price = Number(Element(page, "price"));
  item->ratings = Number(Element(page, "numberOfRatings"));
  item->rating_id = Number(Element(page, "ratingId"));
  item->start_date = std::string(Element(page, "startDate").substr(0, 19));
  item->product_id = std::string(Element(page, "productInstanceId"));
  item->content_id = std::string(Element(page, "contentId"));
  item->has_page = true;

  size_t at = 0;
  for (std::string_view url; !(url = Element(page, "fileUrl", &at)).empty();) {
    if (url.ends_with("/boxartlg.jpg")) {
      if (!item->box_title) {
        item->box_title = BoxTitle(url);
      } else {
        item->second_box_title = BoxTitle(url);
      }
    }
  }
  at = 0;
  for (std::string_view part;
       !(part = Element(page, "parentProduct", &at)).empty();) {
    const std::string_view id = Element(part, "parentProductId");
    const std::string name = Text(Element(part, "parentReducedTitle"));
    if (id.size() == 36 && !name.empty()) {
      const uint32_t title_id = Hex(id.substr(28));
      known->games.try_emplace(title_id, name);
      AddOnce(&item->games, title_id);
    }
  }
  at = 0;
  for (std::string_view part;
       !(part = Element(page, "category", &at)).empty();) {
    const uint32_t id = Number(Element(part, "categoryId"));
    const uint32_t system = Number(Element(part, "categorySystemId"));
    if (!id || (system != 13000 && system != 14000)) {
      continue;
    }
    const Category category = {Number(Element(part, "parentCategoryId")),
                               Text(Element(part, "categoryName"))};
    if (system == 13000) {
      known->kinds.try_emplace(id, category);
      AddOnce(&item->kinds, id);
    } else {
      known->stores.try_emplace(id, category);
      AddOnce(&item->stores, id);
    }
  }
}

// The kind of an item that has no page, from the parts of the avatar it's on.
uint32_t KindOf(uint32_t mask) {
  if (mask & 0x1000) {
    return 13650;  // props
  }
  if ((mask & 0x18) == 0x18) {
    return 13150;  // costumes
  }
  static constexpr std::pair<uint32_t, uint32_t> kKinds[] = {
      {0x8, 13200},   {0x10, 13250},  {0x40, 13350},
      {0x20, 13300},  {0x80, 13400},  {0x100, 13450},
      {0x400, 13550}, {0x200, 13500}, {0x800, 13600}};
  for (const auto& [part, kind] : kKinds) {
    if (mask & part) {
      return kind;
    }
  }
  return kAllKinds;
}

// The asset ID a console package is named after (its 32 digits, and nothing
// else), or empty.
std::string PackageId(const std::string& name) {
  if (name.size() != 32) {
    return "";
  }
  const std::string id = name.substr(0, 8) + '-' + name.substr(8, 4) + '-' +
                         name.substr(12, 4) + '-' + name.substr(16, 4) + '-' +
                         name.substr(20);
  return IsAssetId(id) ? id : "";
}

// A console package's own name and description.
void ReadPackageNames(const std::filesystem::path& path, Item* item) {
  auto header = std::make_unique<XContentContainerHeader>();
  std::ifstream in(path, std::ios::binary);
  if (!in.read(reinterpret_cast<char*>(header.get()), sizeof(*header)) ||
      !header->content_header.is_magic_valid()) {
    return;
  }
  const auto line = [](const std::u16string& text) {
    std::string out = xe::to_utf8(text);
    std::replace_if(
        out.begin(), out.end(), [](char c) { return uint8_t(c) < 0x20; }, ' ');
    // Remade packages say "/Fez".
    return out.starts_with('/') ? out.substr(1) : out;
  };
  const auto& metadata = header->content_metadata;
  if (auto title = line(metadata.display_name(XLanguage::kEnglish));
      !title.empty()) {
    item->title = std::move(title);
  }
  // (Often only the name again.)
  if (auto text = line(metadata.description(XLanguage::kEnglish));
      text != item->title) {
    item->description = std::move(text);
  }
}

// Everything in a folder; false when it (or its drive, partway) can't be read.
bool List(const std::filesystem::path& path,
          std::vector<std::filesystem::directory_entry>* entries) {
  std::error_code ec;
  std::filesystem::directory_iterator it(path, ec);
  while (!ec && it != std::filesystem::directory_iterator()) {
    entries->push_back(*it);
    it.increment(ec);
  }
  return !ec;
}

// Reads one item folder.
Folder ReadFolder(const std::filesystem::path& path, const std::string& shelf,
                  const std::string& name, int64_t stamp, Known* known) {
  struct File {
    std::string name;
    int64_t time;
  };
  Folder folder;
  folder.stamp = stamp;
  std::vector<File> assets, pictures, boxes;
  std::set<std::string> pages;
  std::vector<std::filesystem::directory_entry> files;
  List(path, &files);
  for (const auto& entry : files) {
    const std::string file = xe::path_to_utf8(entry.path().filename());
    const std::string lower = utf8::lower_ascii(file);
    if (const std::string id = PackageId(lower); !id.empty()) {
      Item item;
      item.id = id;
      item.shelf = shelf;
      item.folder = name;
      item.title = name;
      item.package = true;
      item.picture = file;
      ReadPackageNames(entry.path(), &item);
      folder.items.push_back(std::move(item));
    } else if (lower.ends_with(".bin") && IsAssetId(lower.substr(0, 36))) {
      assets.push_back({lower.substr(0, 36), StampOf(entry)});
    } else if (lower.ends_with(".xml") && IsAssetId(lower.substr(0, 36))) {
      pages.insert(lower.substr(0, 36));
    } else if (lower.starts_with("thumbm") && lower.ends_with(".png")) {
      pictures.push_back({file, StampOf(entry)});
    } else if (lower.starts_with("boxartlg") && lower.ends_with(".jpg")) {
      boxes.push_back({file, StampOf(entry)});
    }
  }
  const auto by_time = [](const File& a, const File& b) {
    return a.time != b.time ? a.time < b.time : a.name < b.name;
  };
  std::sort(assets.begin(), assets.end(), by_time);
  std::sort(pictures.begin(), pictures.end(), by_time);
  std::sort(boxes.begin(), boxes.end(),
            [](const File& a, const File& b) { return a.name < b.name; });
  // An item's own pictures were saved right after it. (Two items of one name,
  // for him and for her, share the folder: the second one's are
  // "thumbm_2.png", and a third one's took their place.)
  std::map<std::string, std::string> own;
  for (const auto& picture : pictures) {
    const File* owner = nullptr;
    for (const auto& asset : assets) {
      if (asset.time <= picture.time) {
        owner = &asset;
      }
    }
    if (owner) {
      own[owner->name] = picture.name;
    }
  }
  for (const auto& asset : assets) {
    Item item;
    item.id = asset.name;
    item.shelf = shelf;
    item.folder = name;
    item.title = name;
    if (pages.count(asset.name)) {
      std::vector<uint8_t> page;
      if (ReadFile(path / (asset.name + ".xml"), &page)) {
        ReadPage(std::string(page.begin(), page.end()), &item, known);
      }
    }
    if (auto it = own.find(asset.name); it != own.end()) {
      item.picture = it->second;
    } else {
      for (const auto& other : assets) {
        auto it2 = own.find(other.name);
        if (it2 != own.end() &&
            (item.picture.empty() || other.name[17] == asset.name[17])) {
          item.picture = it2->second;
        }
      }
      if (item.picture.empty() && !pictures.empty()) {
        item.picture = pictures.front().name;
      }
    }
    // (boxartlg.jpg, then boxartlg_2.jpg: '.' sorts before '_')
    if (!boxes.empty()) {
      item.box = boxes.front().name;
      if (!item.box_title) {
        item.box_title = item.title_id();
      }
    }
    if (boxes.size() > 1) {
      item.second_box = boxes.back().name;
    }
    folder.items.push_back(std::move(item));
  }
  return folder;
}

std::string Join(const std::vector<uint32_t>& numbers) {
  std::string out;
  for (uint32_t n : numbers) {
    if (!out.empty()) {
      out += ',';
    }
    out += std::to_string(n);
  }
  return out;
}

std::vector<uint32_t> Split(const std::string& text) {
  std::vector<uint32_t> out;
  size_t from = 0;
  while (from < text.size()) {
    size_t end = text.find(',', from);
    if (end == std::string::npos) {
      end = text.size();
    }
    out.push_back(Number(std::string_view(text).substr(from, end - from)));
    from = end + 1;
  }
  return out;
}

void Save(const Known& known) {
  const auto path = ListPath();
  std::error_code ec;
  std::filesystem::create_directories(path.parent_path(), ec);
  // (Xenia starts again to go from the dashboard to the editor: for a moment
  // two of them could be here)
  auto fresh = path;
  fresh += fmt::format(
      ".{:x}", std::chrono::steady_clock::now().time_since_epoch().count());
  {
    std::ofstream out(fresh, std::ios::binary);
    if (!out) {
      XELOGW("Basically360 avatar items: can't write {}",
             xe::path_to_utf8(path));
      return;
    }
    out << kListHeader << '\n'
        << "R\t" << xe::path_to_utf8(Root()) << '\t' << (known.finished ? 1 : 0)
        << '\n';
    for (const auto& [id, category] : known.stores) {
      out << "S\t" << id << '\t' << category.parent << '\t' << category.name
          << '\n';
    }
    for (const auto& [id, category] : known.kinds) {
      out << "K\t" << id << '\t' << category.parent << '\t' << category.name
          << '\n';
    }
    for (const auto& [id, name] : known.games) {
      out << "G\t" << id << '\t' << name << '\n';
    }
    for (const auto& [shelf, folders] : known.shelves) {
      for (const auto& [name, folder] : folders) {
        out << "F\t" << shelf << '\t' << name << '\t' << folder.stamp << '\n';
        for (const auto& item : folder.items) {
          out << "I\t" << item.id << '\t' << item.title << '\t'
              << item.description << '\t' << item.offer_id << '\t' << item.price
              << '\t' << item.ratings << '\t' << item.rating_id << '\t'
              << item.start_date << '\t' << item.product_id << '\t'
              << item.content_id << '\t' << (item.has_page ? 1 : 0) << '\t'
              << Join(item.kinds) << '\t' << Join(item.stores) << '\t'
              << Join(item.games) << '\t' << item.picture << '\t' << item.box
              << '\t' << item.box_title << '\t' << item.second_box << '\t'
              << item.second_box_title << '\t' << (item.package ? 1 : 0)
              << '\n';
        }
      }
    }
    if (!out) {
      return;
    }
  }
  std::filesystem::rename(fresh, path, ec);
  if (ec) {
    std::filesystem::remove(fresh, ec);
  }
}

Known Load() {
  Known known;
  std::ifstream in(ListPath(), std::ios::binary);
  std::string line;
  if (!in || !std::getline(in, line) || line != kListHeader) {
    return known;
  }
  std::vector<std::string> f;
  Folder* folder = nullptr;
  std::string shelf, name;
  while (std::getline(in, line)) {
    f.clear();
    size_t from = 0;
    while (true) {
      const size_t tab = line.find('\t', from);
      f.push_back(line.substr(from, tab - from));
      if (tab == std::string::npos) {
        break;
      }
      from = tab + 1;
    }
    if (f[0] == "R" && f.size() == 3) {
      if (f[1] != xe::path_to_utf8(Root())) {
        return Known();  // another folder's list
      }
      known.finished = f[2] == "1";
    } else if (f[0] == "S" && f.size() == 4) {
      known.stores[Number(f[1])] = {Number(f[2]), f[3]};
    } else if (f[0] == "K" && f.size() == 4) {
      known.kinds[Number(f[1])] = {Number(f[2]), f[3]};
    } else if (f[0] == "G" && f.size() == 3) {
      known.games[Number(f[1])] = f[2];
    } else if (f[0] == "F" && f.size() == 4) {
      shelf = f[1];
      name = f[2];
      folder = &known.shelves[shelf][name];
      folder->stamp = std::strtoll(f[3].c_str(), nullptr, 10);
    } else if (f[0] == "I" && f.size() == 21 && folder) {
      Item item;
      item.id = f[1];
      item.shelf = shelf;
      item.folder = name;
      item.title = f[2];
      item.description = f[3];
      item.offer_id = std::strtoull(f[4].c_str(), nullptr, 10);
      item.price = Number(f[5]);
      item.ratings = Number(f[6]);
      item.rating_id = Number(f[7]);
      item.start_date = f[8];
      item.product_id = f[9];
      item.content_id = f[10];
      item.has_page = f[11] == "1";
      item.kinds = Split(f[12]);
      item.stores = Split(f[13]);
      item.games = Split(f[14]);
      item.picture = f[15];
      item.box = f[16];
      item.box_title = Number(f[17]);
      item.second_box = f[18];
      item.second_box_title = Number(f[19]);
      item.package = f[20] == "1";
      if (IsAssetId(item.id)) {
        folder->items.push_back(std::move(item));
      }
    }
  }
  return known;
}

uint32_t HashOf(std::string_view text) {
  uint32_t hash = 2166136261u;
  for (char c : text) {
    hash = (hash ^ uint8_t(c)) * 16777619u;
  }
  return hash;
}

// A title ID of a brand's or a special collection's, not of a game's.
bool IsBrandTitle(uint32_t title_id) {
  return (title_id >> 16) == 0x5858 || (title_id >> 16) == 0x584D;
}

// Puts it all together, with what the items without a page need filled in from
// the others of their game or brand.
std::shared_ptr<const Collection> Build(const Known& known) {
  auto out = std::make_shared<Collection>();
  out->stores = known.stores;
  out->kinds = known.kinds;
  out->games = known.games;
  out->stores.try_emplace(kAllStores, Category{0, "Life Style"});
  // The games' names, where only their folder has one: everything in it (or
  // near enough) is the game's own.
  const auto title_of = [](const auto& folders) {
    std::map<uint32_t, size_t> titles;
    size_t items = 0;
    for (const auto& [name, folder] : folders) {
      for (const auto& item : folder.items) {
        ++titles[item.title_id()];
        ++items;
      }
    }
    for (const auto& [title, count] : titles) {
      if (count * 10 > items * 8) {
        return title;
      }
    }
    return 0u;
  };
  for (const auto& [shelf, folders] : known.shelves) {
    const uint32_t title = title_of(folders);
    if (title && !IsBrandTitle(title)) {
      out->games.try_emplace(title, shelf);
    }
  }
  for (const auto& [shelf, folders] : known.shelves) {
    // What most of this shelf's pages say.
    std::map<uint32_t, uint32_t> stores, games, prices;
    uint32_t pages = 0;
    for (const auto& [name, folder] : folders) {
      for (const auto& item : folder.items) {
        if (item.has_page) {
          ++pages;
          for (uint32_t id : item.stores) {
            ++stores[id];
          }
          for (uint32_t id : item.games) {
            ++games[id];
          }
          ++prices[item.price];
        }
      }
    }
    const auto most = [](const std::map<uint32_t, uint32_t>& counts) {
      uint32_t best = 0, count = 0;
      for (const auto& [id, n] : counts) {
        if (n > count) {
          best = id;
          count = n;
        }
      }
      return best;
    };
    std::vector<uint32_t> shelf_stores, shelf_games;
    for (const auto& [id, n] : stores) {
      if (n * 2 > pages) {
        shelf_stores.push_back(id);
      }
    }
    for (const auto& [id, n] : games) {
      if (n * 2 > pages) {
        shelf_games.push_back(id);
      }
    }
    const uint32_t title = title_of(folders);
    if (shelf_games.empty() && title && !IsBrandTitle(title)) {
      shelf_games.push_back(title);
    }
    // (its own store, when no page names one: a number of its own above all
    // of Xbox LIVE's)
    const uint32_t own_store = 9000000 + HashOf(shelf) % 900000;
    const uint32_t usual_price = most(prices);

    for (const auto& [name, folder] : folders) {
      for (const auto& read : folder.items) {
        Item item = read;
        if (item.is_award()) {
          out->awards.try_emplace(item.id, std::move(item));
          continue;
        }
        if (item.kinds.empty() ||
            (item.kinds.size() == 1 && item.kinds[0] == kAllKinds)) {
          AddOnce(&item.kinds, kAllKinds);
          AddOnce(&item.kinds, KindOf(item.mask()));
        }
        if (!item.has_page) {
          item.stores = shelf_stores;
          item.games = shelf_games;
          item.price = usual_price;
          if (!title && out->games.count(item.title_id())) {
            item.games = {item.title_id()};
          }
        }
        AddOnce(&item.stores, kAllStores);
        // (A folder of many games' items is a store as well.)
        if (item.stores.size() == 1 && (item.games.empty() || !title)) {
          out->stores.try_emplace(own_store, Category{kAllStores, shelf});
          item.stores.push_back(own_store);
        }
        if (!item.offer_id) {
          item.offer_id = (uint64_t(item.title_id()) << 32) |
                          (0x0B360000u ^ HashOf(item.id));
        }
        if (item.start_date.size() != 19) {
          item.start_date = "2010-01-01T00:00:00";
        }
        auto [it, added] = out->by_id.try_emplace(item.id, out->items.size());
        if (!added) {
          // In two places: the one that has its page.
          if (!item.has_page || out->items[it->second].has_page) {
            continue;
          }
          out->items[it->second] = std::move(item);
        } else {
          out->items.push_back(std::move(item));
        }
      }
    }
  }
  for (size_t i = 0; i < out->items.size(); ++i) {
    const auto& item = out->items[i];
    out->by_offer.try_emplace(item.offer_id, i);
    if (!item.box.empty()) {
      out->boxes.try_emplace(item.box_title, i, false);
    }
    if (!item.second_box.empty() && item.second_box_title) {
      out->boxes.try_emplace(item.second_box_title, i, true);
    }
  }
  return out;
}

void Publish(const Known& known) {
  auto built = Build(known);
  std::lock_guard<std::mutex> lock(mutex_);
  now_ = std::move(built);
}

// Looks through the folder for what's new since the kept list.
void Look(Known known) {
  xe::threading::set_name("Avatar items");
  const auto root = Root();
  const auto started = std::chrono::steady_clock::now();
  auto published = started, saved = started;
  size_t read = 0;
  bool changed = false;
  std::error_code ec;
  std::set<std::string> shelves;
  // (A drive that isn't there, or goes away: what the list says stays.)
  const auto give_up = [&](const std::filesystem::path& path) {
    XELOGW("Basically360 avatar items: can't read {}", xe::path_to_utf8(path));
    if (changed) {
      Publish(known);
      Save(known);
    }
    std::lock_guard<std::mutex> lock(mutex_);
    looking_ = false;
  };
  std::vector<std::filesystem::directory_entry> top;
  if (!List(root, &top)) {
    give_up(root);
    return;
  }
  for (const auto& shelf_entry : top) {
    if (!shelf_entry.is_directory(ec)) {
      continue;
    }
    const std::string shelf = xe::path_to_utf8(shelf_entry.path().filename());
    shelves.insert(shelf);
    auto& folders = known.shelves[shelf];
    std::set<std::string> names;
    std::vector<std::filesystem::directory_entry> entries;
    if (!List(shelf_entry.path(), &entries)) {
      give_up(shelf_entry.path());
      return;
    }
    for (const auto& entry : entries) {
      if (!entry.is_directory(ec)) {
        continue;
      }
      const std::string name = xe::path_to_utf8(entry.path().filename());
      names.insert(name);
      const int64_t stamp = StampOf(entry);
      auto it = folders.find(name);
      if (it != folders.end() && it->second.stamp == stamp) {
        continue;
      }
      folders[name] = ReadFolder(entry.path(), shelf, name, stamp, &known);
      ++read;
      changed = true;
      const auto now = std::chrono::steady_clock::now();
      if (now - published > std::chrono::seconds(3)) {
        Publish(known);
        published = std::chrono::steady_clock::now();
      }
      if (now - saved > std::chrono::seconds(30)) {
        Save(known);
        saved = std::chrono::steady_clock::now();
      }
    }
    changed |= std::erase_if(folders, [&](const auto& folder) {
                 return !names.count(folder.first);
               }) != 0;
  }
  changed |= std::erase_if(known.shelves, [&](const auto& shelf) {
               return !shelves.count(shelf.first);
             }) != 0;
  changed |= !known.finished;
  known.finished = true;
  if (changed) {
    Publish(known);
    Save(known);
  }
  std::lock_guard<std::mutex> lock(mutex_);
  looking_ = false;
  XELOGI(
      "Basically360 avatar items: {} items, {} games, {} stores ({} folders "
      "read, {} ms)",
      now_->items.size(), now_->games.size(), now_->stores.size(), read,
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now() - started)
          .count());
}

}  // namespace

uint32_t Item::title_id() const { return Hex(std::string_view(id).substr(28)); }
uint32_t Item::mask() const { return Hex(std::string_view(id).substr(0, 8)); }
uint32_t Item::body() const {
  const uint32_t body = Hex(std::string_view(id).substr(17, 1));
  return body == 1 || body == 2 ? body : 3;
}
bool Item::is_award() const {
  return Hex(std::string_view(id).substr(15, 1)) == 1;
}

const Item* Collection::Find(std::string_view id) const {
  const std::string key = utf8::lower_ascii(id);
  if (const auto it = by_id.find(key); it != by_id.end()) {
    return &items[it->second];
  }
  const auto award = awards.find(key);
  return award == awards.end() ? nullptr : &award->second;
}

const Item* Collection::FindOffer(uint64_t offer_id) const {
  const auto it = by_offer.find(offer_id);
  return it == by_offer.end() ? nullptr : &items[it->second];
}

std::filesystem::path Root() { return cvars::b360_avatar_items_dir; }

std::shared_ptr<const Collection> Get(bool look_again) {
  std::unique_lock<std::mutex> lock(mutex_);
  if (!loaded_) {
    loaded_ = true;
    if (Root().empty()) {
      return now_;
    }
    Known known = Load();
    now_ = Build(known);
    XELOGI("Basically360 avatar items: {} in the kept list{}",
           now_->items.size(), known.finished ? "" : " (not finished)");
    if (look_again || !known.finished) {
      looking_ = true;
      std::thread(Look, std::move(known)).detach();
    }
  }
  return now_;
}

std::filesystem::path FileOf(const Item& item, std::string_view name) {
  return Root() / xe::to_path(item.shelf) / xe::to_path(item.folder) /
         xe::to_path(name);
}

bool ReadAsset(const Item& item, std::vector<uint8_t>* out) {
  if (item.package) {
    return ReadPackageFile(FileOf(item, item.picture), kAssetName, out);
  }
  // (Xbox LIVE's signature and the asset ID come first.)
  constexpr size_t kHeader = 0x140;
  if (!ReadFile(FileOf(item, item.id + ".bin"), out) ||
      out->size() <= kHeader) {
    return false;
  }
  out->erase(out->begin(), out->begin() + kHeader);
  return true;
}

bool ReadFile(const std::filesystem::path& path, std::vector<uint8_t>* out) {
  std::ifstream in(path, std::ios::binary | std::ios::ate);
  if (!in) {
    return false;
  }
  const auto size = std::streamoff(in.tellg());
  if (size < 0 || size > 64 * 1024 * 1024) {
    return false;
  }
  out->resize(size_t(size));
  in.seekg(0);
  in.read(reinterpret_cast<char*>(out->data()), size);
  return bool(in);
}

bool ReadPackageFile(const std::filesystem::path& path, std::string_view name,
                     std::vector<uint8_t>* out) {
  auto package = kernel_state()->content_manager()->OpenPackage(path);
  auto device = package ? package->MountPackage() : nullptr;
  if (!device || !device->Initialize()) {
    return false;
  }
  vfs::Entry* entry = device->ResolvePath(name);
  vfs::File* file = nullptr;
  if (!entry || XFAILED(entry->Open(vfs::FileAccess::kGenericRead, &file)) ||
      !file) {
    return false;
  }
  out->resize(entry->size());
  size_t read = 0;
  const X_STATUS status = file->ReadSync(*out, 0, &read);
  file->Destroy();
  return XSUCCEEDED(status) && read == out->size();
}

std::vector<uint8_t> PictureOf(const Item& item, bool large) {
  std::vector<uint8_t> picture;
  if (item.package) {
    if (ReadPackageFile(FileOf(item, item.picture), kPictureName, &picture) &&
        !picture.empty()) {
      return picture;
    }
  } else if (!item.picture.empty()) {
    if (large && item.picture == "thumbm.png" &&
        ReadFile(FileOf(item, "thumblg.png"), &picture) && !picture.empty()) {
      return picture;
    }
    if (ReadFile(FileOf(item, item.picture), &picture) && !picture.empty()) {
      return picture;
    }
  }
  return PartPicture(item.mask());
}

std::vector<uint8_t> PartPicture(uint32_t mask) {
  const auto copy = [](const auto& picture) {
    return std::vector<uint8_t>(std::begin(picture), std::end(picture));
  };
  if ((mask & 0x18) == 0x18) {
    return copy(kCostumePicture);
  }
  if (mask & 0x8) {
    return copy(kShirtPicture);
  }
  if (mask & 0x10) {
    return copy(kTrousersPicture);
  }
  if (mask & 0x20) {
    return copy(kShoesPicture);
  }
  if (mask & 0x40) {
    return copy(kHatPicture);
  }
  if (mask & 0x80) {
    return copy(kGlovesPicture);
  }
  if (mask & 0x100) {
    return copy(kGlassesPicture);
  }
  if (mask & 0x200) {
    return copy(kWristPicture);
  }
  if (mask & 0x400) {
    return copy(kEarringsPicture);
  }
  return mask & 0x800 ? copy(kRingPicture) : copy(kPropPicture);
}

}  // namespace b360items
}  // namespace xam
}  // namespace kernel
}  // namespace xe

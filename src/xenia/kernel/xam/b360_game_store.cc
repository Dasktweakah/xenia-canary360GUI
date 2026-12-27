/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Basically360: the Kinect dashboards' own Game Marketplace.                 *
 ******************************************************************************
 */

#include "xenia/kernel/xam/b360_game_store.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <string_view>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

#include "third_party/fmt/include/fmt/format.h"
#include "xenia/base/filesystem.h"
#include "xenia/base/logging.h"
#include "xenia/base/memory.h"
#include "xenia/base/string.h"
#include "xenia/base/threading.h"
#include "xenia/base/utf8.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/util/shim_utils.h"
#include "xenia/kernel/xam/b360_bridge.h"
#include "xenia/kernel/xam/b360_catalog_query.h"
#include "xenia/kernel/xam/b360_console_box.h"
#include "xenia/kernel/xam/b360_dash_switch.h"
#include "xenia/kernel/xam/b360_live_web.h"
#include "xenia/kernel/xam/b360_title_storage.h"

namespace xe {
namespace kernel {
namespace xam {
namespace b360catalog {

namespace {

constexpr char kSlotsModule[] = "Dash.MP.EpixSlots.lex";
constexpr char kChannelPage[] = "gamemarketplace.xml";
constexpr char kPictureHost[] = "http://b360.live/";

// The catalog's media types.
constexpr uint32_t kXbox360Game = 1;
constexpr uint32_t kTrial = 5;
constexpr uint32_t kAddOn = 18;
constexpr uint32_t kDemo = 19;
constexpr uint32_t kTheme = 20;
constexpr uint32_t kXboxOriginal = 21;
constexpr uint32_t kGamerPictures = 22;
constexpr uint32_t kArcadeGame = 23;
constexpr uint32_t kAvatarItem = 47;
constexpr uint32_t kApp = 61;  // (Metro's: a Kinect store doesn't know it)
constexpr uint32_t kArcadeCategory = 4282;

// Its pictures: what one is of, and its size.
constexpr uint32_t kTile = 23;
constexpr uint32_t kBackground = 25;
constexpr uint32_t kBanner = 27;
constexpr uint32_t kBoxArt = 33;
constexpr uint32_t kSmallSize = 14;
constexpr uint32_t kBoxArtSize = 23;

bool IsFullGame(uint32_t type) {
  return type == kXbox360Game || type == kXboxOriginal || type == kArcadeGame ||
         type == 36 || type == 37 || type == 46;
}

struct Picture {
  uint32_t of;
  uint32_t size;
  uint32_t format;
  std::string url;
};

// A product of the catalog. The texts are as the catalog has them, ready to go
// in XML again.
struct Product {
  std::string id;  // lower case
  std::string title;
  std::string reduced_title;
  std::string reduced_description;
  std::string description;
  std::string developer;
  std::string publisher;
  std::string date;
  std::string rating_id;
  uint32_t type = 0;
  uint32_t title_id = 0;  // a retail game's demo has its own
  // The games it's for (itself for a game), with their titles.
  std::vector<std::pair<uint32_t, std::string>> games;
  double rating = 0;
  uint32_t ratings = 0;
  bool show_rating = true;
  bool free = false;         // for everyone, as the catalog has it
  uint64_t offer_id = 0;     // the free offer's
  std::string descriptors;   // of its rating
  std::string capabilities;  // elements, same names in both
  std::vector<uint32_t> category_ids;
  std::string categories;
  std::vector<Picture> pictures;
  std::vector<std::string> slides;
  std::string sort_title;
};

struct Game {
  Product look;
  std::vector<size_t> offers;  // into Catalog::products, itself first if free
  std::map<uint32_t, uint32_t> counts;  // of each media type
};

struct Catalog {
  std::vector<Product> products;
  std::vector<Game> games;
  std::unordered_map<uint32_t, size_t> by_title;
};

std::filesystem::path Folder() {
  return b360web::WebRoot() / "marketplacecatalog" / "v1" / "product" / "en-us";
}

std::string ReadFile(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  return std::string((std::istreambuf_iterator<char>(in)),
                     std::istreambuf_iterator<char>());
}

// ----------------------------------------------------------------------------
// Reading the catalog

// The inside of the next <tag> of xml at or after *from, which moves past it.
// (Attributes are allowed; an element isn't expected inside its own kind.)
bool Next(std::string_view xml, std::string_view tag, size_t* from,
          std::string_view* inside) {
  const std::string open = "<" + std::string(tag);
  const std::string close = "</" + std::string(tag) + ">";
  for (size_t at = *from; (at = xml.find(open, at)) != std::string_view::npos;
       at += open.size()) {
    const size_t name_end = at + open.size();
    if (name_end >= xml.size() ||
        (xml[name_end] != '>' && xml[name_end] != ' ')) {
      continue;
    }
    const size_t start = xml.find('>', name_end);
    if (start == std::string_view::npos || xml[start - 1] == '/') {
      continue;
    }
    const size_t end = xml.find(close, start);
    if (end == std::string_view::npos) {
      return false;
    }
    *inside = xml.substr(start + 1, end - start - 1);
    *from = end + close.size();
    return true;
  }
  return false;
}

std::string_view Inside(std::string_view xml, std::string_view tag) {
  size_t from = 0;
  std::string_view inside;
  return Next(xml, tag, &from, &inside) ? inside : std::string_view();
}
std::string Text(std::string_view xml, std::string_view tag) {
  return std::string(Inside(xml, tag));
}
uint32_t Number(std::string_view xml, std::string_view tag) {
  return uint32_t(std::strtoul(Text(xml, tag).c_str(), nullptr, 10));
}

// (urn:uuid:<id>, in lower case and without its prefix)
std::string Id(std::string_view text) {
  const size_t colon = text.rfind(':');
  return utf8::lower_ascii(
      colon == std::string_view::npos ? text : text.substr(colon + 1));
}

std::string Plain(std::string text) {
  static const std::pair<std::string_view, std::string_view> kEntities[] = {
      {"&quot;", "\""}, {"&#34;", "\""}, {"&#39;", "'"}, {"&apos;", "'"},
      {"&lt;", "<"},    {"&gt;", ">"},   {"&amp;", "&"},
  };
  for (const auto& [entity, plain] : kEntities) {
    for (size_t at = 0; (at = text.find(entity, at)) != std::string::npos;
         at += plain.size()) {
      text.replace(at, entity.size(), plain);
    }
  }
  return text;
}

std::string SortTitle(const std::string& title) {
  std::string plain = utf8::lower_ascii(Plain(title));
  const size_t start = plain.find_first_not_of(" \"'");
  return start == std::string::npos ? plain : plain.substr(start);
}

// An offer's own number, a title ID and the title's number for it, from its
// name in the catalog: 545407D40DD00000 for
// 0dd00000-0000-4000-8000-0000545407d4.
uint64_t OfferId(const std::string& id) {
  return id.size() == 36
             ? std::strtoull((id.substr(28) + id.substr(0, 8)).c_str(), nullptr,
                             16)
             : 0;
}

Product ReadProduct(std::string_view entry) {
  Product p;
  p.id = Id(Inside(entry, "a:id"));
  p.title = Text(entry, "a:title");
  p.reduced_title = Text(entry, "reducedTitle");
  p.reduced_description = Text(entry, "reducedDescription");
  p.description = Text(entry, "fullDescription");
  p.developer = Text(entry, "developerName");
  p.publisher = Text(entry, "publisherName");
  p.type = Number(entry, "productType");
  p.title_id = Number(entry, "effectiveTitleId");
  if (!p.title_id) {
    p.title_id = Number(entry, "titleId");
  }
  size_t from = 0;
  std::string_view one;
  const std::string_view parents = Inside(entry, "parentProducts");
  while (Next(parents, "parentProduct", &from, &one)) {
    // (a game's ID ends in its title ID)
    const std::string id = Id(Inside(one, "parentProductId"));
    const uint32_t title_id =
        id.size() == 36 ? uint32_t(std::strtoul(id.c_str() + 28, nullptr, 16))
                        : 0;
    if (title_id && id == utf8::lower_ascii(TitleMedia(title_id))) {
      p.games.emplace_back(title_id, Text(one, "parentReducedTitle"));
    }
  }
  if (p.games.empty() && p.title_id) {
    p.games.emplace_back(p.title_id, Text(entry, "gameReducedTitle"));
  }
  // (2008-01-01 is only when the catalog's own dates begin)
  for (const char* date : {"globalOriginalReleaseDate", "countryReleaseDate",
                           "visibilityDate", "a:updated"}) {
    p.date = Text(entry, date);
    if (!p.date.empty() && !p.date.starts_with("2008-01-01")) {
      break;
    }
  }
  p.rating_id = Text(entry, "ratingId");
  p.rating = std::strtod(Text(entry, "userRating").c_str(), nullptr);
  p.ratings = Number(entry, "numberOfRatings");
  p.show_rating = Inside(entry, "showRating") != "false";
  p.capabilities = Text(entry, "gameCapabilities");

  from = 0;
  const std::string_view descriptors = Inside(entry, "ratingDescriptors");
  while (Next(descriptors, "ratingDescriptor", &from, &one)) {
    p.descriptors += fmt::format(
        "<ratingDescriptor><ratingDescriptorId>{}</ratingDescriptorId>"
        "</ratingDescriptor>",
        one);
  }
  from = 0;
  const std::string_view categories = Inside(entry, "categories");
  while (Next(categories, "category", &from, &one)) {
    const uint32_t id = Number(one, "categoryId");
    p.category_ids.push_back(id);
    p.categories += fmt::format(
        "<category><system>{}</system><categoryId>{}</categoryId>"
        "<name>{}</name></category>",
        Number(one, "categorySystemId"), id, Inside(one, "categoryName"));
  }
  from = 0;
  const std::string_view offers = Inside(entry, "offerInstances");
  while (Next(offers, "offerInstance", &from, &one)) {
    const std::string price = Text(one, "price");
    if (!price.empty() && std::strtod(price.c_str(), nullptr) == 0) {
      p.free = true;
      p.offer_id = OfferId(Id(Inside(one, "offerId")));
    }
  }
  from = 0;
  const std::string_view pictures = Inside(entry, "images");
  while (Next(pictures, "image", &from, &one)) {
    p.pictures.push_back({Number(one, "relationshipType"), Number(one, "size"),
                          Number(one, "format"), Text(one, "fileUrl")});
  }
  from = 0;
  const std::string_view slides = Inside(entry, "slideShows");
  while (Next(slides, "image", &from, &one)) {
    p.slides.push_back(Text(one, "fileUrl"));
  }
  p.sort_title = SortTitle(p.title);
  return p;
}

// The page of a game that isn't in the catalog's own lists: from its own file
// when there's one (its price is left out: nothing here is for sale), else
// from the best of its free extras.
Product LookOf(uint32_t title_id, const std::string& title,
               const Product& extra) {
  const std::string id = utf8::lower_ascii(TitleMedia(title_id));
  const std::string own = ReadFile(Folder() / id / "q.xml");
  Product look = ReadProduct(Inside(own, "a:entry"));
  if (look.id == id && IsFullGame(look.type)) {
    look.free = false;
    return look;
  }
  look = Product();
  look.id = id;
  look.title = look.reduced_title = title;
  look.developer = extra.developer;
  look.publisher = extra.publisher;
  look.date = extra.date;
  look.rating_id = extra.rating_id;
  look.descriptors = extra.descriptors;
  look.title_id = title_id;
  look.games = {{title_id, title}};
  look.category_ids = extra.category_ids;
  look.categories = extra.categories;
  const auto& ids = extra.category_ids;
  look.type =
      title_id >> 16 == 0x5841 ||
              std::find(ids.begin(), ids.end(), kArcadeCategory) != ids.end()
          ? kArcadeGame
          : kXbox360Game;
  if (extra.type == kDemo || extra.type == kTrial) {
    look.reduced_description = extra.reduced_description;
    look.description = extra.description;
    look.rating = extra.rating;
    look.ratings = extra.ratings;
    look.slides = extra.slides;
  }
  // An extra's pictures are its game's box art, then its own.
  look.pictures = extra.pictures;
  std::stable_partition(
      look.pictures.begin(), look.pictures.end(), [&](const Picture& picture) {
        return utf8::lower_ascii(picture.url).find(id) != std::string::npos;
      });
  look.sort_title = SortTitle(look.title);
  return look;
}

// The order a game's extras come in, best first (and which one describes a
// game best).
uint32_t Rank(uint32_t type) {
  static const uint32_t kOrder[] = {kDemo,  kTrial,         kAddOn,
                                    kTheme, kGamerPictures, 34};
  const auto it = std::find(std::begin(kOrder), std::end(kOrder), type);
  return IsFullGame(type) ? 0 : uint32_t(it - std::begin(kOrder)) + 1;
}

std::shared_ptr<const Catalog> Read() {
  const auto start = std::chrono::steady_clock::now();
  auto catalog = std::make_shared<Catalog>();
  // The lists of each kind by name ("q orderby=1 pagenum=1 producttypes=18
  // .xml"; the others are the same products in another order, or not free),
  // and those of what's for one game, which can have more of them.
  std::error_code ec;
  std::vector<std::filesystem::path> files;
  for (const auto& entry : std::filesystem::directory_iterator(Folder(), ec)) {
    const std::string name =
        utf8::lower_ascii(xe::path_to_utf8(entry.path().filename()));
    if (name.starts_with("q orderby=1 pagenum=") &&
        name.find(" pagesize=") == std::string::npos) {
      files.insert(files.begin(), entry.path());
    } else if (name.starts_with("q parentproducts=")) {
      files.push_back(entry.path());
    }
  }
  std::unordered_set<std::string> seen;
  for (const auto& file : files) {
    const std::string xml = ReadFile(file);
    size_t from = 0;
    std::string_view entry;
    while (Next(xml, "a:entry", &from, &entry)) {
      if (!seen.insert(Id(Inside(entry, "a:id"))).second) {
        continue;
      }
      Product product = ReadProduct(entry);
      if (product.id.empty() || product.games.empty() || !product.free ||
          product.type == kApp || product.type == kAvatarItem) {
        continue;
      }
      catalog->products.push_back(std::move(product));
    }
  }
  std::map<uint32_t, std::vector<size_t>> titles;
  std::map<uint32_t, std::string> names;
  for (size_t i = 0; i < catalog->products.size(); ++i) {
    for (const auto& [title_id, title] : catalog->products[i].games) {
      titles[title_id].push_back(i);
      if (names[title_id].empty()) {
        names[title_id] = title;
      }
    }
  }
  for (auto& [title_id, offers] : titles) {
    std::sort(offers.begin(), offers.end(), [&](size_t a, size_t b) {
      const Product& x = catalog->products[a];
      const Product& y = catalog->products[b];
      return std::make_tuple(Rank(x.type), std::string_view(x.sort_title), a) <
             std::make_tuple(Rank(y.type), std::string_view(y.sort_title), b);
    });
    const Product& best = catalog->products[offers[0]];
    Game game;
    const bool listed = best.id == utf8::lower_ascii(TitleMedia(title_id)) &&
                        IsFullGame(best.type);
    game.look = listed ? best : LookOf(title_id, names[title_id], best);
    if (game.look.title.empty()) {
      continue;
    }
    for (size_t offer : offers) {
      ++game.counts[catalog->products[offer].type];
    }
    game.offers = std::move(offers);
    catalog->by_title[title_id] = catalog->games.size();
    catalog->games.push_back(std::move(game));
  }
  XELOGI(
      "Basically360 game store: {} games, {} free things for them ({} files, "
      "{} ms)",
      catalog->games.size(), catalog->products.size(), files.size(),
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now() - start)
          .count());
  return catalog;
}

// The catalog, read again when Basically360 has written it again: it does as
// Xenia starts, for up to a minute (so not more than once in a few seconds).
std::shared_ptr<const Catalog> Current() {
  static std::mutex mutex;
  static std::shared_ptr<const Catalog> catalog;
  static std::pair<std::filesystem::file_time_type,
                   std::filesystem::file_time_type>
      written;
  static std::chrono::steady_clock::time_point read;
  std::lock_guard<std::mutex> lock(mutex);
  std::error_code ec;
  const std::pair now(std::filesystem::last_write_time(Folder(), ec),
                      std::filesystem::last_write_time(Folder() / "q.xml", ec));
  const auto time = std::chrono::steady_clock::now();
  if (!catalog ||
      (now != written &&
       (catalog->games.empty() || time - read > std::chrono::seconds(10)))) {
    written = now;
    catalog = Read();
    read = std::chrono::steady_clock::now();
  }
  return catalog;
}

// ----------------------------------------------------------------------------
// Answering

bool Has(const std::vector<uint32_t>& list, uint32_t value) {
  return std::find(list.begin(), list.end(), value) != list.end();
}

// Whether a picture is in the web folder (true for another host's).
bool IsHere(const std::string& url) {
  if (!url.starts_with(kPictureHost)) {
    return !url.empty();
  }
  const std::string path =
      UrlDecoded(Plain(url.substr(sizeof(kPictureHost) - 1)));
  std::error_code ec;
  return path.find("..") == std::string::npos &&
         std::filesystem::is_regular_file(
             b360web::WebRoot() / xe::to_path(path), ec);
}

std::string PictureXml(const Picture& picture) {
  return fmt::format(
      "<image><relationshipType>{}</relationshipType><format>{}</format>"
      "<size>{}</size><fileUrl>{}</fileUrl></image>",
      picture.of, picture.format, picture.size, picture.url);
}

// The pictures asked for that are here, one of each kind. A list's thumbnail
// falls back to the box art.
std::string Pictures(const Product& product, const Question& question) {
  const auto sizes = question.Numbers("imagesizes");
  std::string out;
  std::vector<std::pair<uint32_t, uint32_t>> have;
  const auto add = [&](Picture picture) {
    const std::pair kind(picture.of, picture.size);
    if ((!sizes.empty() && !Has(sizes, picture.size)) ||
        std::find(have.begin(), have.end(), kind) != have.end() ||
        !IsHere(picture.url)) {
      return;
    }
    have.push_back(kind);
    out += PictureXml(picture);
  };
  for (const Picture& picture : product.pictures) {
    add(picture);
  }
  for (const Picture& picture : product.pictures) {
    if (picture.of == kBoxArt) {
      add({kTile, kSmallSize, picture.format, picture.url});
    }
  }
  return out;
}

std::string Entry(const Product& product, const Game* game, size_t number,
                  const Question& question) {
  std::string out = fmt::format(
      "<a:entry itemNum=\"{}\"><a:id>urn:uuid:{}</a:id><a:title>{}</a:title>"
      "<mediaId>urn:uuid:{}</mediaId>"
      "<gameTitleMediaId>urn:uuid:{}</gameTitleMediaId>"
      "<mediaType>{}</mediaType><titleId>{}</titleId>"
      "<effectiveTitleId>{}</effectiveTitleId>"
      "<reducedTitle>{}</reducedTitle>"
      "<reducedDescription>{}</reducedDescription>"
      "<ratingAggregate>{:.2f}</ratingAggregate>"
      "<numberOfRatings>{}</numberOfRatings><ratingId>{}</ratingId>"
      "<showRating>{}</showRating><images>{}</images>",
      number, product.id, product.title, product.id,
      TitleMedia(product.games[0].first), product.type, product.title_id,
      product.title_id, product.reduced_title, product.reduced_description,
      product.rating, product.ratings,
      product.rating_id.empty() ? "0" : product.rating_id, product.show_rating,
      Pictures(product, question));
  if (product.free) {
    // (free for a Silver and for a Gold member)
    out +=
        "<offerInstances><offerInstance><paymentType>1</paymentType>"
        "<price>0</price><priceText>0</priceText><taxType>0</taxType>"
        "<userTypes><userType>2</userType><userType>3</userType></userTypes>"
        "</offerInstance></offerInstances>";
  }
  if (question.Number("detailview") >= 5) {
    out += fmt::format(
        "<description>{}</description><developer>{}</developer>"
        "<publisher>{}</publisher><categories>{}</categories>"
        "<ratingDescriptors>{}</ratingDescriptors>"
        "<gameCapabilities>{}</gameCapabilities>"
        "<totalSubscriptionCount>0</totalSubscriptionCount>",
        product.description, product.developer, product.publisher,
        product.categories, product.descriptors, product.capabilities);
    std::string slides;
    for (const std::string& url : product.slides) {
      if (IsHere(url)) {
        slides += PictureXml({32, 27, 4, url});
      }
    }
    out += "<slideShows><slideShow>" + slides + "</slideShow></slideShows>";
  }
  if (game) {
    out += "<offerCounts>";
    for (const auto& [type, count] : game->counts) {
      out += fmt::format(
          "<offerCount><targetMediaType>{}</targetMediaType>"
          "<totalOfferCount>{}</totalOfferCount></offerCount>",
          type, count);
    }
    out += "</offerCounts>";
  }
  return out + "</a:entry>";
}

// Puts a list in the order asked for: by name unless it's by date (2, 21), by
// rating (7), by how many people have it (20, for which the number of ratings
// has to do) or the store's own (5: as the list is).
void Order(std::vector<std::pair<const Product*, const Game*>>* list,
           const Question& question) {
  const uint32_t by = question.Number("orderby", 1);
  if (by == 5) {
    return;
  }
  const bool down = question.Number("orderdirection", 1) == 2;
  const auto less = [by](const Product& a, const Product& b) {
    switch (by) {
      case 2:
      case 21:
        return a.date < b.date;
      case 7:
        return std::tie(a.rating, a.ratings) < std::tie(b.rating, b.ratings);
      case 20:
        return a.ratings < b.ratings;
      default:
        return a.sort_title < b.sort_title;
    }
  };
  std::stable_sort(list->begin(), list->end(),
                   [&](const auto& a, const auto& b) {
                     return a.first->sort_title < b.first->sort_title;
                   });
  std::stable_sort(
      list->begin(), list->end(), [&](const auto& a, const auto& b) {
        return down ? less(*b.first, *a.first) : less(*a.first, *b.first);
      });
}

std::string Answer(
    const std::vector<std::pair<const Product*, const Game*>>& list,
    const Question& question) {
  const Page page = PageOf(question, list.size());
  std::string entries;
  for (size_t i = page.from; i < page.to; ++i) {
    entries += Entry(*list[i].first, list[i].second, i + 1, question);
  }
  return Feed(entries, list.size(), page.to - page.from);
}

// The titles asked about, by their media IDs (or by one of an extra's own).
std::vector<std::string> AskedIds(const Question& question) {
  std::vector<std::string> ids;
  for (const std::string& id : question.All("mediaids")) {
    ids.push_back(Id(id));
  }
  return ids;
}

std::string FindGames(const Catalog& catalog, const Question& question) {
  const auto ids = AskedIds(question);
  const auto types = question.Numbers("mediatypes");
  const auto offers = question.Numbers("offertargetmediatypes");
  const auto categories = question.Numbers("categoryids");
  const auto& titles = question.All("titlefilters");
  std::vector<std::pair<const Product*, const Game*>> list;
  for (const Game& game : catalog.games) {
    const Product& look = game.look;
    if (!ids.empty() &&
        std::find(ids.begin(), ids.end(), look.id) == ids.end()) {
      continue;
    }
    if (!types.empty() && !Has(types, look.type)) {
      continue;
    }
    if (!offers.empty() &&
        std::none_of(game.counts.begin(), game.counts.end(),
                     [&](const auto& c) { return Has(offers, c.first); })) {
      continue;
    }
    if (!categories.empty() &&
        std::none_of(look.category_ids.begin(), look.category_ids.end(),
                     [&](uint32_t id) { return Has(categories, id); })) {
      continue;
    }
    if (!titles.empty() &&
        std::none_of(titles.begin(), titles.end(), [&](const auto& title) {
          return look.sort_title.starts_with(SortTitle(title));
        })) {
      continue;
    }
    list.emplace_back(&look, &game);
  }
  Order(&list, question);
  return Answer(list, question);
}

std::string FindGameOffers(const Catalog& catalog, const Question& question) {
  const auto ids = AskedIds(question);
  const auto types = question.Numbers("mediatypes");
  const auto targets = question.Numbers("offertargetmediatypes");
  std::vector<std::pair<const Product*, const Game*>> list;
  for (const Game& game : catalog.games) {
    // (Relations 2: what's for the game; otherwise the product itself)
    const bool all =
        std::find(ids.begin(), ids.end(), game.look.id) != ids.end();
    for (size_t offer : game.offers) {
      const Product& product = catalog.products[offer];
      if ((all || std::find(ids.begin(), ids.end(), product.id) != ids.end()) &&
          (types.empty() || Has(types, product.type)) &&
          (targets.empty() || Has(targets, product.type))) {
        list.emplace_back(&product, nullptr);
      }
    }
  }
  Order(&list, question);
  return Answer(list, question);
}

// ----------------------------------------------------------------------------
// The channel

// A tile with the box art of three games of a kind, that opens the list of
// them (SearchBrowse's livetitlelist: its title, and the media types of the
// games and of what they need to have).
struct Kind {
  const char* title;
  const char* games;
  const char* offers;
  const char* order;
};
constexpr char kAnyGame[] = "1,21,23,36";
constexpr Kind kKinds[] = {
    {"All Games", kAnyGame, "1,5,18,19,20,21,22,23,30,34", "20"},
    {"Free Full Games", kAnyGame, "1,21,23", "20"},
    {"Arcade Games", "23", "1,5,18,19,20,21,22,23,30,34", "20"},
    {"Game Demos", kAnyGame, "5,19", "20"},
    {"Game Add-ons", kAnyGame, "18", "20"},
    {"Themes and Gamer Pics", kAnyGame, "20,22", "20"},
    {"Game Videos", kAnyGame, "30,34", "20"},
};

// A slot of the channel. The module puts its own tile after each one, so the
// slot itself stays hidden.
std::string Slot(const std::string& name, const std::string& init,
                 const std::string& onclick) {
  return fmt::format(
      "  <slot>\n    <name>{0}</name>\n    <description>{0}</description>\n"
      "    <initdata>{1}</initdata>\n"
      "    <onclick>\n      <button>A</button>\n"
      "      <helptext>%EvResStr(IDS_SELECTSLOT)%</helptext>\n"
      "      <action>EpixCmd</action>\n{2}    </onclick>\n"
      "    <visible>no</visible>\n    <tracking>none</tracking>\n"
      "  </slot>\n",
      name, init, onclick);
}

std::string Query(const char* slot, uint32_t count, const char* scene,
                  const char* games, const char* offers, const char* order) {
  return fmt::format(
      "_SlotType={};_SlotCount={};_SceneType={};_MethodName=FindGames;"
      "_Param=[UserTypes,RatingIds];MediaTypes=[{}];DetailView=3;OrderBy={};"
      "OrderDirection=2;ImageFormats=4;ImageSizes=23;"
      "OfferTargetMediaTypes=[{}]",
      slot, count, scene, games, order, offers);
}

}  // namespace

bool Enabled() {
  const uint32_t build = b360::DashBuild();
  if (!build || b360storage::DashFamily(build) != 2 || !b360web::Enabled()) {
    return false;
  }
  std::error_code ec;
  return std::filesystem::is_directory(Folder(), ec) &&
         !b360storage::SystemFilePath(kSlotsModule).empty();
}

bool ServesHost(const std::string& host) {
  return host == kHistoryHost && Enabled();
}

bool Serve(const std::string& host, const std::string& object,
           const std::string& request_body, std::vector<uint8_t>* body,
           std::string* content_type) {
  const size_t mark = object.find('?');
  const std::string path = utf8::lower_ascii(object.substr(0, mark));
  std::string text;
  if (host == kHistoryHost && path == kHistoryPath) {
    if (!Enabled()) {
      return false;
    }
    text = Feed("", 0, 0);
  } else if (host == b360web::kHost && path == kCatalogPath) {
    if (!Enabled()) {
      return false;
    }
    const Question question(mark == std::string::npos
                                ? std::string_view(request_body)
                                : std::string_view(object).substr(mark + 1));
    const auto catalog = Current();
    if (question.method == "FindGames") {
      text = FindGames(*catalog, question);
    } else if (question.method == "FindGameOffers") {
      text = FindGameOffers(*catalog, question);
    } else {
      XELOGW("Basically360 game store: unknown question {}", question.method);
      return false;
    }
    XELOGI("Basically360 game store: {} {}", question.method,
           (mark == std::string::npos ? request_body : object.substr(mark + 1))
               .substr(0, 1500));
  } else {
    return false;
  }
  body->assign(text.begin(), text.end());
  *content_type = "text/xml";
  return true;
}

bool AddChannel(std::string* homepage) {
  const size_t end = homepage->rfind("</homepage>");
  if (end == std::string::npos || !Enabled()) {
    return false;
  }
  const char* folder = b360web::DashEpixManifestPath();
  if (!folder) {
    return false;
  }
  homepage->insert(
      end, fmt::format("  <channel>\n    <id>GAMEMARKETPLACE</id>\n"
                       "    <definitionpath>http://{}{}{}</definitionpath>\n"
                       "  </channel>\n",
                       b360web::kHost, folder, kChannelPage));
  return true;
}

bool ChannelPage(const std::string& name, std::vector<uint8_t>* body) {
  if (utf8::lower_ascii(name) != kChannelPage || !Enabled()) {
    return false;
  }
  std::string page =
      "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<channeldef>\n"
      "  <description>Game Marketplace</description>\n  <type>local</type>\n"
      "  <epixext>\n    <name>" +
      std::string(kSlotsModule) +
      "</name>\n    <enabled>yes</enabled>\n  </epixext>\n";
  for (const Kind& kind : kKinds) {
    page += Slot(kind.title,
                 Query("MultiImage", 3, "MultiImageSlot", kind.games,
                       kind.offers, kind.order),
                 fmt::format("      <cmd>EcNavMarketplaceScriptAction</cmd>\n"
                             "      <param>livetitlelist</param>\n"
                             "      <param2>{}</param2>\n"
                             "      <param3>{}</param3>\n"
                             "      <param4>{}</param4>\n",
                             kind.title, kind.games, kind.offers));
  }
  // The games most people have, each opening its own page.
  page +=
      Slot("Top Games",
           Query("Robo", 10, "RoboSlotGames", kAnyGame, "1,5,19,21,23", "20"),
           "      <cmd>EcNavToPamApp</cmd>\n"
           "      <param>Dash.MP.ProductDetails.lex</param>\n"
           "      <param2>MediaId=_gameTitleMediaId</param2>\n");
  page += "</channeldef>\n";
  body->assign(page.begin(), page.end());
  return true;
}

bool Get(std::string_view arguments) {
  if (!Enabled()) {
    return false;
  }
  constexpr std::string_view kOffer = "offerguid='";
  std::string id = utf8::lower_ascii(arguments);
  const size_t from = id.find(kOffer);
  if (from == std::string::npos) {
    return false;
  }
  id = id.substr(from + kOffer.size());
  id = Id(id.substr(0, id.find('\'')));

  const auto catalog = Current();
  const auto product =
      std::find_if(catalog->products.begin(), catalog->products.end(),
                   [&](const Product& p) { return p.id == id; });
  if (product == catalog->products.end() || product->games.empty()) {
    XELOGW("Basically360 game store: {} isn't in the catalog", id);
    return false;
  }
  // (a retail game's demo has a title ID of its own: the game's is the one its
  // things are kept under)
  uint32_t title_id = product->games[0].first;
  for (const auto& game : product->games) {
    if (game.first == product->title_id) {
      title_id = game.first;
    }
  }
  XELOGI("Basically360 game store: get \"{}\" (offer {:016X}, game {:08X})",
         product->title, product->offer_id, title_id);
  if (b360::Available()) {
    std::thread([fields = std::vector<std::string>{
                     "MARKETPLACE", fmt::format("{:08X}", title_id), "item",
                     fmt::format("{:016X}", product->offer_id)}]() {
      kernel_state()->BroadcastNotification(kXNotificationSystemUI, 1);
      std::string reply;
      b360::Ask(fields, &reply);
      xe::threading::Sleep(std::chrono::milliseconds(200));
      kernel_state()->BroadcastNotification(kXNotificationSystemUI, 0);
    }).detach();
    return true;
  }
  b360::ShowNote("Xbox LIVE Marketplace",
                 Plain(product->title) +
                     "\n\nXbox LIVE's downloads aren't there any more. Start "
                     "the dashboard from Basically360 to get what you already "
                     "have.");
  return true;
}

void OpenFromGuide(std::vector<uint8_t>* launch_data) {
  constexpr uint32_t kMarketplace = 17;
  // The store's own pages (EcNavMarketplaceScriptAction), with its up to seven
  // parameters one after the other from kParameters on.
  constexpr uint32_t kStorePage = 0x33;
  constexpr size_t kCommand = 0x4;
  constexpr size_t kParameters = 0xC;
  constexpr std::u16string_view kGameStore[] = {u"browseui",
                                                u"browse_gamestore"};
  if (launch_data->size() < 0x100 ||
      xe::load_and_swap<uint32_t>(launch_data->data() + kCommand) !=
          kMarketplace ||
      !Enabled()) {
    return;
  }
  XELOGI("Basically360 game store: opened from the Guide");
  xe::store_and_swap<uint32_t>(launch_data->data() + kCommand, kStorePage);
  std::fill(launch_data->begin() + kParameters, launch_data->end(), 0);
  uint8_t* at = launch_data->data() + kParameters;
  for (std::u16string_view parameter : kGameStore) {
    for (char16_t c : parameter) {
      xe::store_and_swap<uint16_t>(at, uint16_t(c));
      at += 2;
    }
    at += 2;
  }
}

}  // namespace b360catalog
}  // namespace xam
}  // namespace kernel
}  // namespace xe

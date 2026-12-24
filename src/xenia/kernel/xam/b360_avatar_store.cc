/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Basically360: the Avatar Store, from the user's own collection.            *
 ******************************************************************************
 */

#include "xenia/kernel/xam/b360_avatar_store.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <thread>
#include <tuple>

#include "xenia/base/logging.h"
#include "xenia/base/memory.h"
#include "xenia/base/string.h"
#include "xenia/base/threading.h"
#include "xenia/base/utf8.h"
#include "xenia/cpu/function.h"
#include "xenia/cpu/ppc/ppc_context.h"
#include "xenia/cpu/processor.h"
#include "xenia/cpu/xex_module.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/util/shim_utils.h"
#include "xenia/kernel/xam/b360_avatar_closet.h"
#include "xenia/kernel/xam/b360_avatar_editor.h"
#include "xenia/kernel/xam/b360_avatar_items.h"
#include "xenia/kernel/xam/b360_live_web.h"
#include "xenia/kernel/xam/b360_xamlle.h"
#include "xenia/kernel/xam/xam_content_device.h"
#include "xenia/kernel/xthread.h"
#include "xenia/memory.h"

namespace xe {
namespace kernel {
namespace xam {
namespace b360store {

namespace {

using b360items::Collection;
using b360items::Item;
using b360items::kAllStores;

// The avatar editor's own title ID: "every store" for the catalog.
constexpr uint32_t kEditorTitle = 0x584D07D1;
constexpr char kCatalogPath[] = "/catalog/catalog.asmx/query";
constexpr char kHistoryHost[] = "live";
constexpr char kHistoryPath[] = "/xbos/history.asmx/query";
constexpr char kStorePath[] = "/avatarstore/";

std::shared_ptr<const Collection> Items() {
  return b360items::Get(b360::AvatarEditorRunning());
}

std::string Escaped(std::string_view text) {
  std::string out;
  for (char c : text) {
    switch (c) {
      case '&':
        out += "&amp;";
        break;
      case '<':
        out += "&lt;";
        break;
      case '>':
        out += "&gt;";
        break;
      case '"':
        out += "&quot;";
        break;
      default:
        out += c;
    }
  }
  return out;
}

std::string UrlDecoded(std::string_view text) {
  std::string out;
  for (size_t i = 0; i < text.size(); ++i) {
    if (text[i] == '%' && i + 2 < text.size() &&
        std::isxdigit(uint8_t(text[i + 1])) &&
        std::isxdigit(uint8_t(text[i + 2]))) {
      out += char(std::strtoul(std::string(text.substr(i + 1, 2)).c_str(),
                               nullptr, 16));
      i += 2;
    } else {
      out += text[i] == '+' ? ' ' : text[i];
    }
  }
  return out;
}

uint32_t Hex(std::string_view text) {
  return uint32_t(std::strtoul(std::string(text).c_str(), nullptr, 16));
}

// A catalog question: methodName=<method>&Names=<name>&Values=<value>&...
struct Question {
  std::string method;
  std::map<std::string, std::vector<std::string>> values;  // names lower case

  explicit Question(std::string_view query) {
    std::string name;
    size_t from = 0;
    while (from < query.size()) {
      size_t end = query.find('&', from);
      if (end == std::string_view::npos) {
        end = query.size();
      }
      const std::string_view part = query.substr(from, end - from);
      from = end + 1;
      const size_t equals = part.find('=');
      if (equals == std::string_view::npos) {
        continue;
      }
      const std::string key = utf8::lower_ascii(part.substr(0, equals));
      const std::string value = UrlDecoded(part.substr(equals + 1));
      if (key == "methodname") {
        method = value;
      } else if (key == "names") {
        name = utf8::lower_ascii(value);
      } else if (key == "values" && !name.empty()) {
        values[name].push_back(value);
      }
    }
  }

  const std::vector<std::string>& All(const std::string& name) const {
    static const std::vector<std::string> kNone;
    const auto it = values.find(name);
    return it == values.end() ? kNone : it->second;
  }
  uint32_t Number(const std::string& name, uint32_t otherwise = 0) const {
    const auto& all = All(name);
    return all.empty() ? otherwise
                       : uint32_t(std::strtoul(all[0].c_str(), nullptr, 10));
  }
  std::vector<uint32_t> Numbers(const std::string& name) const {
    std::vector<uint32_t> out;
    for (const auto& value : All(name)) {
      out.push_back(uint32_t(std::strtoul(value.c_str(), nullptr, 10)));
    }
    return out;
  }
};

// The bodies the avatar in the editor can wear (AvatarBodyTypes: 3 for both,
// and its own 1 or 2).
uint32_t BodiesOf(const Question& question) {
  uint32_t bodies = 0;
  for (uint32_t body : question.Numbers("avatarbodytypes")) {
    bodies |= body == 3 ? 4 : body;
  }
  return bodies ? bodies : 7;
}
bool Fits(const Item& item, uint32_t bodies) {
  const uint32_t body = item.body();
  return (body == 3 ? 4 : body) & bodies;
}

bool Has(const std::vector<uint32_t>& list, uint32_t value) {
  return std::find(list.begin(), list.end(), value) != list.end();
}

// Microsoft Points as the money they became in 2013 (80 were $1.00).
std::string Money(uint32_t points) {
  uint32_t cents = points * 125 / 100;
  if (points > 80 && cents % 100 == 0) {
    --cents;  // 160 were $1.99, 400 were $4.99
  }
  return fmt::format("{}.{:02}", cents / 100, cents % 100);
}

// A title's own ID in the catalog.
std::string TitleMedia(uint32_t title_id) {
  return fmt::format("66ACD000-77FE-1000-9115-D802{:08X}", title_id);
}

// The titles asked about (Mediaids; the editor's own is every title's). The
// editor leaves "(null)" after some.
std::vector<uint32_t> TitlesOf(const Question& question) {
  std::vector<uint32_t> titles;
  for (const std::string_view id : question.All("mediaids")) {
    const uint32_t title = id.size() >= 36 ? Hex(id.substr(28, 8)) : 0;
    if (title && title != kEditorTitle) {
      titles.push_back(title);
    }
  }
  return titles;
}

// Which page of a list was asked for.
struct Page {
  size_t from;
  size_t to;
};
Page PageOf(const Question& question, size_t count) {
  const size_t size = question.Number("pagesize", 100);
  const size_t number = std::max<size_t>(question.Number("pagenum", 1), 1);
  const size_t from = std::min(count, (number - 1) * size);
  return {from, std::min(count, from + size)};
}

std::string Feed(const std::string& entries, size_t total, size_t here) {
  return fmt::format(
      "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
      "<a:feed xmlns:a=\"http://www.w3.org/2005/Atom\" "
      "xmlns=\"http://marketplace.xboxlive.com/resource/product/v1\">"
      "<totalItems>{}</totalItems><numItems>{}</numItems>{}</a:feed>",
      total, here, entries);
}

std::string Image(uint32_t relationship, uint32_t size, const std::string& id,
                  const std::string& path) {
  return fmt::format(
      "<image><imageMediaId>{}</imageMediaId><relationshipType>{}"
      "</relationshipType><size>{}</size><fileUrl>http://{}{}{}</fileUrl>"
      "</image>",
      id, relationship, size, b360web::kHost, kStorePath, path);
}

// ----------------------------------------------------------------------------
// FindGames: the games (and brands) with items.

std::string FindGames(const Collection& items, const Question& question) {
  const uint32_t bodies = BodiesOf(question);
  std::set<uint32_t> with_items;
  for (const auto& item : items.items) {
    if (Fits(item, bodies)) {
      with_items.insert(item.games.begin(), item.games.end());
    }
  }
  std::vector<std::pair<std::string, uint32_t>> found;
  const auto asked = TitlesOf(question);
  for (uint32_t title_id : with_items) {
    const auto it = items.games.find(title_id);
    if (it == items.games.end()) {
      continue;
    }
    if (!asked.empty() && !Has(asked, title_id)) {
      continue;
    }
    found.emplace_back(it->second, title_id);
  }
  std::sort(found.begin(), found.end(), [](const auto& a, const auto& b) {
    const std::string x = utf8::lower_ascii(a.first);
    const std::string y = utf8::lower_ascii(b.first);
    return x != y ? x < y : a.second < b.second;
  });
  const Page page = PageOf(question, found.size());
  std::string entries;
  for (size_t i = page.from; i < page.to; ++i) {
    const auto& [name, title_id] = found[i];
    const std::string media = TitleMedia(title_id);
    const std::string box = fmt::format("title/{:08x}.jpg", title_id);
    std::string images;
    if (items.boxes.count(title_id)) {
      images = Image(33, 23, media, box) + Image(25, 22, media, box);
    } else if (asked.empty()) {
      // One of its items' pictures: fine in the list of games, but too small
      // for the backdrop of the game's own page (which takes any picture).
      images = Image(25, 22, media, box);
    }
    entries += fmt::format(
        "<a:entry><a:id>urn:uuid:{}</a:id><a:title>{}</a:title>"
        "<images>{}</images></a:entry>",
        media, Escaped(name), images);
  }
  return Feed(entries, found.size(), page.to - page.from);
}

// ----------------------------------------------------------------------------
// FindCategories: the stores, each with its own smaller ones.

std::string StoreMedia(uint32_t store) {
  return fmt::format("B3600000-0000-1000-8000-0000{:08X}", store);
}

std::string FindCategories(const Collection& items, const Question& question) {
  const uint32_t bodies = BodiesOf(question);
  std::map<uint32_t, size_t> sizes;
  for (const auto& item : items.items) {
    if (Fits(item, bodies)) {
      for (uint32_t store : item.stores) {
        ++sizes[store];
      }
    }
  }
  const auto children = [&](uint32_t parent) {
    std::vector<uint32_t> out;
    for (const auto& [id, store] : items.stores) {
      if (store.parent == parent && id != parent && sizes.count(id)) {
        out.push_back(id);
      }
    }
    std::sort(out.begin(), out.end(), [&](uint32_t a, uint32_t b) {
      const std::string x = utf8::lower_ascii(items.stores.at(a).name);
      const std::string y = utf8::lower_ascii(items.stores.at(b).name);
      return x != y ? x < y : a < b;
    });
    return out;
  };
  std::vector<uint32_t> found;
  const bool inside = question.Number("querymodifiers") == 8;
  for (uint32_t id : question.Numbers("categoryids")) {
    if (inside) {
      const auto list = children(id);
      found.insert(found.end(), list.begin(), list.end());
    } else if (items.stores.count(id)) {
      found.push_back(id);
    }
  }
  const Page page = PageOf(question, found.size());
  std::string entries;
  for (size_t i = page.from; i < page.to; ++i) {
    const uint32_t id = found[i];
    const std::string logo = StoreMedia(id);
    std::string smaller;
    for (uint32_t child : children(id)) {
      smaller += fmt::format("<category><categoryId>{}</categoryId></category>",
                             child);
    }
    const std::string name = Escaped(items.stores.at(id).name);
    entries += fmt::format(
        "<a:entry><a:id>{0}</a:id><a:title>{1}</a:title>"
        "<categoryId>{0}</categoryId><a:content>{1}</a:content>"
        "<logoImageMediaId>{2}</logoImageMediaId><images>{3}</images>"
        "<subcategories>{4}</subcategories></a:entry>",
        id, name, logo,
        Image(33, 33, logo, fmt::format("store/{}/logo.png", id)), smaller);
  }
  return Feed(entries, found.size(), page.to - page.from);
}

// ----------------------------------------------------------------------------
// FindGameOffers: the items themselves.

std::string OfferUrn(uint64_t offer_id) {
  return fmt::format("urn:uuid:{:08x}-0000-4000-8000-0000{:08x}",
                     uint32_t(offer_id), uint32_t(offer_id >> 32));
}

uint64_t OfferFromUrn(std::string_view urn) {
  if (utf8::lower_ascii(urn.substr(0, 9)) == "urn:uuid:") {
    urn.remove_prefix(9);
  }
  return urn.size() == 36
             ? (uint64_t(Hex(urn.substr(28))) << 32) | Hex(urn.substr(0, 8))
             : 0;
}

std::string FindGameOffers(const Collection& items, const Question& question) {
  std::vector<const Item*> found;
  if (const auto& offers = question.All("offerids"); !offers.empty()) {
    for (const auto& urn : offers) {
      if (const Item* item = items.FindOffer(OfferFromUrn(urn))) {
        found.push_back(item);
      }
    }
  } else {
    const uint32_t bodies = BodiesOf(question);
    const auto categories = question.Numbers("categoryids");
    const auto titles = TitlesOf(question);
    const auto any = [](const std::vector<uint32_t>& of,
                        const std::vector<uint32_t>& in) {
      return std::any_of(of.begin(), of.end(),
                         [&](uint32_t id) { return Has(in, id); });
    };
    for (const auto& item : items.items) {
      if (Fits(item, bodies) && (titles.empty() || any(titles, item.games)) &&
          (categories.empty() || any(categories, item.stores) ||
           any(categories, item.kinds))) {
        found.push_back(&item);
      }
    }
    if (question.Number("orderby") == 6) {
      // (The newest first; those without a date by how liked they are.)
      std::stable_sort(found.begin(), found.end(),
                       [](const Item* a, const Item* b) {
                         return std::tie(a->start_date, a->ratings) >
                                std::tie(b->start_date, b->ratings);
                       });
    } else {
      std::vector<std::pair<std::string, const Item*>> named;
      named.reserve(found.size());
      for (const Item* item : found) {
        named.emplace_back(utf8::lower_ascii(item->title), item);
      }
      std::stable_sort(
          named.begin(), named.end(),
          [](const auto& a, const auto& b) { return a.first < b.first; });
      for (size_t i = 0; i < named.size(); ++i) {
        found[i] = named[i].second;
      }
    }
  }
  const bool details = question.Number("detailview") == 5;
  const Page page = PageOf(question, found.size());
  std::string entries;
  for (size_t i = page.from; i < page.to; ++i) {
    const Item& item = *found[i];
    const std::string price = Money(item.price);
    entries += fmt::format(
        "<a:entry><a:id>{}</a:id><mediaId>{}</mediaId><a:title>{}</a:title>"
        "<offerInstances><offerInstance><price>{}</price>"
        "<priceText>${}</priceText><paymentType>3</paymentType><userTypes>"
        "<userType>2</userType><userType>3</userType></userTypes>"
        "<startDateTime>{}</startDateTime></offerInstance></offerInstances>"
        "<ratingId>{}</ratingId>",
        OfferUrn(item.offer_id), item.id, Escaped(item.title), price, price,
        item.start_date, item.rating_id);
    if (details) {
      entries += fmt::format(
          "<mediaInstances><mediaInstance><mediaId>{0}</mediaId>"
          "<gameContentInstanceId>{1}</gameContentInstanceId>"
          "<contentId>{2}</contentId></mediaInstance></mediaInstances>",
          item.id, item.product_id.empty() ? item.id : item.product_id,
          item.content_id.empty() ? "AAAAAAAAAAAAAAAAAAAAAAAAAAA="
                                  : item.content_id);
    }
    entries += "</a:entry>";
  }
  return Feed(entries, found.size(), page.to - page.from);
}

// ----------------------------------------------------------------------------
// The front page and the pictures.

// The most liked item of a list, with a picture.
const Item* Favourite(const std::vector<const Item*>& list) {
  const Item* best = nullptr;
  for (const Item* item : list) {
    if (!item->picture.empty() && (!best || item->ratings > best->ratings)) {
      best = item;
    }
  }
  return best;
}

std::string ItemPicture(const Item& item) { return "item/" + item.id + ".png"; }

// What the front page shows beside Most Popular: well liked games and stores
// in turn, other ones every day, each with a picture of one of its items.
struct Featured {
  std::string name;
  std::string page;
  const Item* picture = nullptr;
};

std::vector<Featured> FeaturedOf(const Collection& items) {
  constexpr size_t kOfEach = 6;  // on the page
  constexpr size_t kLiked = 36;  // to pick them from
  struct Candidate {
    Featured slot;
    uint64_t ratings = 0;
    uint32_t bodies = 0;
    std::vector<const Item*> list;
  };
  std::map<uint32_t, Candidate> games, stores;
  for (const auto& item : items.items) {
    const auto add = [&](Candidate& candidate) {
      candidate.ratings += item.ratings;
      candidate.bodies |= item.body();
      candidate.list.push_back(&item);
    };
    for (uint32_t title_id : item.games) {
      if (items.games.count(title_id)) {
        add(games[title_id]);
      }
    }
    for (uint32_t store : item.stores) {
      const auto it = items.stores.find(store);
      if (store != kAllStores && it != items.stores.end() &&
          it->second.parent == kAllStores) {
        add(stores[store]);
      }
    }
  }
  const size_t day =
      size_t(std::chrono::duration_cast<std::chrono::hours>(
                 std::chrono::system_clock::now().time_since_epoch())
                 .count() /
             24);
  std::set<const Item*> shown;
  const auto pick = [&](std::map<uint32_t, Candidate>& from, auto name_of,
                        auto page_of) {
    std::vector<Candidate*> liked;
    for (auto& [id, candidate] : from) {
      // (Something for him and for her.)
      if (candidate.bodies == 3 && Favourite(candidate.list)) {
        candidate.slot.name = name_of(id);
        candidate.slot.page = page_of(id);
        liked.push_back(&candidate);
      }
    }
    std::stable_sort(liked.begin(), liked.end(),
                     [](const Candidate* a, const Candidate* b) {
                       return a->ratings > b->ratings;
                     });
    liked.resize(std::min(liked.size(), kLiked));
    std::vector<Featured> picked;
    for (size_t i = 0; i < std::min(liked.size(), kOfEach); ++i) {
      Candidate& candidate = *liked[(day * kOfEach + i) % liked.size()];
      // (Not a picture that's there already, if there's another.)
      std::vector<const Item*> fresh;
      for (const Item* item : candidate.list) {
        if (!shown.count(item)) {
          fresh.push_back(item);
        }
      }
      const Item* picture = Favourite(fresh);
      candidate.slot.picture = picture ? picture : Favourite(candidate.list);
      shown.insert(candidate.slot.picture);
      picked.push_back(candidate.slot);
    }
    return picked;
  };
  const auto picked_games = pick(
      games, [&](uint32_t id) { return items.games.at(id); },
      [](uint32_t id) { return "title:urn:uuid:" + TitleMedia(id); });
  const auto picked_stores = pick(
      stores, [&](uint32_t id) { return items.stores.at(id).name; },
      [](uint32_t id) { return fmt::format("store:{}", id); });
  std::vector<Featured> featured;
  for (size_t i = 0; i < kOfEach; ++i) {
    if (i < picked_games.size()) {
      featured.push_back(picked_games[i]);
    }
    if (i < picked_stores.size()) {
      featured.push_back(picked_stores[i]);
    }
  }
  return featured;
}

std::string FrontPage(const Collection& items) {
  std::string out =
      "<?xml version=\"1.0\" encoding=\"utf-8\"?><manifest><channel><metadata>"
      "<property><name>AvatarChannelMarker</name><value>true</value></property>"
      "</metadata><channeldef><description>Avatar Store</description>";
  const auto slot = [&](const std::string& name, const std::string& page,
                        const Item* picture) {
    out += fmt::format(
        "<slot><description>{}</description><shallowimg>http://{}{}{}"
        "</shallowimg><onclick><action>EpixCmd</action>"
        "<cmd>EcLaunchFromSystemPackage</cmd><param>AvatarEditor.xex</param>"
        "<param2>{}</param2></onclick></slot>",
        Escaped(name), b360web::kHost, kStorePath,
        picture ? ItemPicture(*picture) : "item/none.png", page);
  };
  // (The first one is the big one.)
  for (const auto& featured : FeaturedOf(items)) {
    slot(featured.name, featured.page, featured.picture);
  }
  return out + "</channeldef></channel></manifest>";
}

// A game's box.
bool BoxOf(const Collection& items, uint32_t title_id,
           std::vector<uint8_t>* out) {
  const auto it = items.boxes.find(title_id);
  if (it == items.boxes.end()) {
    return false;
  }
  const Item& item = items.items[it->second.first];
  return b360items::ReadFile(
      b360items::FileOf(item, it->second.second ? item.second_box : item.box),
      out);
}

bool Picture(const Collection& items, const std::string& path,
             std::vector<uint8_t>* out, std::string* content_type) {
  const Item* item = nullptr;
  if (path.starts_with("title/")) {
    // Its box, or one of its items.
    const uint32_t title_id = Hex(std::string_view(path).substr(6, 8));
    if (BoxOf(items, title_id, out)) {
      *content_type = "image/jpeg";
      return true;
    }
    std::vector<const Item*> list;
    for (const auto& each : items.items) {
      if (Has(each.games, title_id)) {
        list.push_back(&each);
      }
    }
    item = Favourite(list);
  } else if (path.starts_with("store/")) {
    const uint32_t store =
        uint32_t(std::strtoul(path.c_str() + 6, nullptr, 10));
    std::vector<const Item*> list;
    for (const auto& each : items.items) {
      if (Has(each.stores, store)) {
        list.push_back(&each);
      }
    }
    item = Favourite(list);
  } else if (path.starts_with("item/") && path.size() == 45) {
    item = items.Find(std::string_view(path).substr(5, 36));
  }
  *content_type = "image/png";
  *out = item ? b360items::PictureOf(*item, true) : b360items::PartPicture(0);
  return true;
}

}  // namespace

bool Enabled() { return !b360items::Root().empty(); }

std::optional<std::string> HiveValue(const std::string& name) {
  if (!b360::AvatarEditorRunning()) {
    return std::nullopt;
  }
  // (Its Gamer Picture page, which needs nothing of the store's.)
  if (name == "AvatarPhotoBoothEnabled") {
    return "1";
  }
  if (!Enabled()) {
    return std::nullopt;
  }
  static const std::map<std::string, std::string> kValues = {
      {"AvatarMarketplaceEnabled", "1"},
      {"EpixUriRoot", std::string("http://") + b360web::kHost},
      {"EpixPreviewUriRoot", std::string("http://") + b360web::kHost},
      {"EpixManifestUriPath", "/avatarstore/$locale"},
      {"AvatarMarketplaceManifest", "/front.xml"},
      {"CatalogCDNUriRoot", b360web::kHost},
      {"CatalogCDNUriPort", "80"},
      {"CatalogUriRoot", b360web::kHost},
      {"CatalogUriPort", "80"},
  };
  // (the first question is asked as the editor starts: a good time to have the
  // collection's list read)
  Items();
  const auto it = kValues.find(name);
  return it == kValues.end() ? std::nullopt : std::optional(it->second);
}

bool ServesHost(const std::string& host) {
  return host == kHistoryHost && Enabled() && b360::AvatarEditorRunning();
}

bool Serve(const std::string& host, const std::string& object,
           const std::string& request_body, std::vector<uint8_t>* body,
           std::string* content_type) {
  if (!Enabled()) {
    return false;
  }
  const size_t mark = object.find('?');
  const std::string path = utf8::lower_ascii(object.substr(0, mark));
  std::string text;
  if (host == kHistoryHost) {
    if (path != kHistoryPath) {
      return false;
    }
    text = Feed("", 0, 0);
  } else if (host != b360web::kHost) {
    return false;
  } else if (path == kCatalogPath) {
    const Question question(mark == std::string::npos
                                ? std::string_view(request_body)
                                : std::string_view(object).substr(mark + 1));
    const auto items = Items();
    if (question.method == "FindGames") {
      text = FindGames(*items, question);
    } else if (question.method == "FindCategories") {
      text = FindCategories(*items, question);
    } else if (question.method == "FindGameOffers") {
      text = FindGameOffers(*items, question);
    } else {
      XELOGW("Basically360 avatar store: unknown question {}", question.method);
      return false;
    }
    XELOGI("Basically360 avatar store: {} {}", question.method,
           (mark == std::string::npos ? request_body : object.substr(mark + 1))
               .substr(0, 1500));
  } else if (path.starts_with(kStorePath)) {
    const auto items = Items();
    if (path.ends_with("/front.xml")) {
      text = FrontPage(*items);
    } else {
      return Picture(*items, path.substr(sizeof(kStorePath) - 1), body,
                     content_type);
    }
  } else {
    return false;
  }
  body->assign(text.begin(), text.end());
  *content_type = "text/xml; charset=utf-8";
  return true;
}

// ----------------------------------------------------------------------------
// xam.xex's downloads.

namespace {

// 17559's: makes the address of an item (r3 = its asset ID, r4 = 0 the item, 1
// its picture, r5 = out, r6 = room).
constexpr uint32_t kMakeAddress = 0x81969B88;
// Moves a download along until it's done (r3 = the download, r4 = what gives
// it memory).
constexpr uint32_t kDownload = 0x8196A0B8;
constexpr uint32_t kAllocate = 0x81967BA8;
// Zeros in its code pages (after b360_window_theme.cc's).
constexpr uint32_t kStubs = 0x81A7E400;

// Its list of the avatar items on the hard drive: a class whose routines begin
// it (user, room, parts, bodies, ...) and give the next ones. They read the
// content's headers by way of the signed-in profile's console account and the
// licenses, which aren't there.
constexpr uint32_t kListBegin = 0x819803C0;
constexpr uint32_t kListNext = 0x81980548;
// Finds the account behind an avatar this console made (r4 = its offline XUID,
// r5 = the account, r6 = the device it's on). It looks for the profile's
// package on the hard drive, which isn't there: without this none of the
// avatars to begin with ("Choose New Avatar") would be drawn.
constexpr uint32_t kFindAccount = 0x81672138;
constexpr char kAssetAddress[] = "b360:item:";
constexpr char kPictureAddress[] = "b360:picture:";
constexpr uint32_t kFail = 0x80004005;
constexpr uint32_t kNoMemory = 0x8007000E;
constexpr uint32_t kNoRoom = 0x8007007A;

std::string IdText(const uint8_t* id) {
  return fmt::format(
      "{:02x}{:02x}{:02x}{:02x}-{:02x}{:02x}-{:02x}{:02x}-{:02x}{:02x}-{:02x}"
      "{:02x}{:02x}{:02x}{:02x}{:02x}",
      id[0], id[1], id[2], id[3], id[4], id[5], id[6], id[7], id[8], id[9],
      id[10], id[11], id[12], id[13], id[14], id[15]);
}

// The picture the game keeps of an award of the signed-in users' (PNG), or
// nothing.
std::vector<uint8_t> AwardPicture(const std::string& id) {
  const uint32_t title_id =
      uint32_t(std::strtoul(id.substr(28).c_str(), nullptr, 16));
  for (uint32_t i = 0; i < XUserMaxUserCount; ++i) {
    const auto user = kernel_state()->xam_state()->GetUserProfile(i);
    if (!user) {
      continue;
    }
    for (const auto& award : user->GetAvatarAwards(title_id)) {
      if (IdText(reinterpret_cast<const uint8_t*>(
              &award.info->clothing_type)) == id) {
        const auto image = user->GetTitleImage(title_id, award.info->image_id);
        return {image.begin(), image.end()};
      }
    }
  }
  return {};
}

void MakeAddressHook(cpu::ppc::PPCContext* context, KernelState*) {
  auto memory = kernel_state()->memory();
  const std::string text =
      IdText(memory->TranslateVirtual<const uint8_t*>(uint32_t(context->r[3])));
  const bool picture = uint32_t(context->r[4]) == 1;
  const auto items = Items();
  const Item* item = items->Find(text);
  if (!item && !b360closet::Owns(text) &&
      (!picture || AwardPicture(text).empty())) {
    XELOGI("Basically360 avatar store: {} isn't in the collection", text);
    context->r[3] = uint64_t(int64_t(int32_t(kFail)));
    return;
  }
  const std::string address =
      (picture ? kPictureAddress : kAssetAddress) + text;
  if (address.size() >= uint32_t(context->r[6])) {
    context->r[3] = uint64_t(int64_t(int32_t(kNoRoom)));
    return;
  }
  std::memcpy(memory->TranslateVirtual(uint32_t(context->r[5])),
              address.c_str(), address.size() + 1);
  context->r[3] = 0;
}

void DownloadHook(cpu::ppc::PPCContext* context, KernelState*) {
  auto memory = kernel_state()->memory();
  auto download =
      memory->TranslateVirtual<const be<uint32_t>*>(uint32_t(context->r[3]));
  const uint32_t from = uint32_t(context->r[4]);
  const uint32_t data_ptr = download[5], size_ptr = download[6];
  const std::string address =
      memory->TranslateVirtual<const char*>(download[2]);
  std::vector<uint8_t> data;
  uint32_t result = kFail;
  const bool picture = address.starts_with(kPictureAddress);
  if (picture || address.starts_with(kAssetAddress)) {
    const std::string id = address.substr(
        (picture ? sizeof(kPictureAddress) : sizeof(kAssetAddress)) - 1);
    const auto items = Items();
    const Item* item = items->Find(id);
    if (picture) {
      data = AwardPicture(id);
    }
    if (!data.empty()) {
      result = 0;
    } else if (item && picture) {
      data = b360items::PictureOf(*item, false);
      result = 0;
    } else if (item && b360items::ReadAsset(*item, &data)) {
      result = 0;
    } else if (b360closet::Read(id, picture, &data)) {
      result = 0;
    }
  }
  if (!result) {
    uint64_t args[] = {from, data.size(), 4};
    const uint32_t room = uint32_t(kernel_state()->processor()->Execute(
        XThread::GetCurrentThread()->thread_state(), kAllocate, args,
        xe::countof(args)));
    if (room) {
      std::memcpy(memory->TranslateVirtual(room), data.data(), data.size());
      xe::store_and_swap<uint32_t>(memory->TranslateVirtual(data_ptr), room);
      xe::store_and_swap<uint32_t>(memory->TranslateVirtual(size_ptr),
                                   uint32_t(data.size()));
    } else {
      result = kNoMemory;
    }
  }
  XELOGI("Basically360 avatar store: {} -> {:08X} ({} bytes)", address, result,
         data.size());
  context->r[3] = uint64_t(int64_t(int32_t(result)));
}

void FindAccountHook(cpu::ppc::PPCContext* context, KernelState*) {
  auto memory = kernel_state()->memory();
  const X_XAMACCOUNTINFO* account =
      kernel_state()->xam_state()->profile_manager()->GetAccount(context->r[4]);
  if (!account) {
    context->r[3] = X_ERROR_NOT_FOUND;
    return;
  }
  if (const uint32_t out = uint32_t(context->r[5])) {
    std::memcpy(memory->TranslateVirtual(out), account, sizeof(*account));
  }
  if (const uint32_t out = uint32_t(context->r[6])) {
    xe::store_and_swap<uint32_t>(memory->TranslateVirtual(out),
                                 uint32_t(DummyDeviceId::HDD));
  }
  context->r[3] = 0;
}

// The lists under way, by their object in xam.
struct Listing {
  std::vector<b360closet::Owned> items;
  size_t next = 0;
};
std::mutex listings_mutex_;
std::map<uint32_t, Listing> listings_;

// (this, user, room, parts, bodies)
void ListBeginHook(cpu::ppc::PPCContext* context, KernelState*) {
  const uint32_t parts = uint32_t(context->r[6]);
  const uint32_t bodies = uint32_t(context->r[7]) & 0xF;
  Listing listing;
  // (Room for none, 0xFE for nobody: only what the console came with.)
  if (uint32_t(context->r[4]) < XUserMaxUserCount) {
    for (auto& owned : b360closet::All()) {
      if ((owned.mask() & parts) && (owned.body() & bodies)) {
        listing.items.push_back(std::move(owned));
      }
    }
  }
  XELOGI("Basically360 avatar closet: {} items for parts {:X}, bodies {}",
         listing.items.size(), parts, bodies);
  std::lock_guard<std::mutex> lock(listings_mutex_);
  listings_[uint32_t(context->r[3])] = std::move(listing);
  context->r[3] = 0;
}

// (this, room, items, count): fills in up to room of them.
void ListNextHook(cpu::ppc::PPCContext* context, KernelState*) {
  auto memory = kernel_state()->memory();
  constexpr size_t kSize = 0x2C4;
  constexpr uint32_t kInstalled = 0x401, kColourable = 0x8;
  constexpr size_t kNameLength = 0x40;
  const uint32_t room = uint32_t(context->r[4]);
  const uint32_t out = uint32_t(context->r[5]);
  uint32_t count = 0;
  {
    std::lock_guard<std::mutex> lock(listings_mutex_);
    Listing& listing = listings_[uint32_t(context->r[3])];
    for (; count < room && listing.next < listing.items.size();
         ++count, ++listing.next) {
      const auto& owned = listing.items[listing.next];
      auto to = memory->TranslateVirtual<uint8_t*>(
          uint32_t(out + count * uint32_t(kSize)));
      std::memset(to, 0, kSize);
      std::memcpy(to, owned.id.data(), owned.id.size());
      xe::store_and_swap<uint32_t>(to + 0x10, owned.mask());
      to[0x14] = uint8_t(owned.body());
      xe::store_and_swap<uint32_t>(
          to + 0x18, kInstalled | (owned.colourable ? kColourable : 0));
      xe::store_and_swap<uint32_t>(to + 0xC0, owned.sub_category);
      for (size_t i = 0; i < owned.name.size() && i < kNameLength - 1; ++i) {
        xe::store_and_swap<uint16_t>(to + 0xE4 + i * 2,
                                     uint16_t(owned.name[i]));
      }
      to[0x2C0] = owned.skeletons ? owned.skeletons : 1;
    }
  }
  xe::store_and_swap<uint32_t>(
      memory->TranslateVirtual(uint32_t(context->r[6])), count);
  context->r[3] = 0;
}

constexpr uint32_t Branch(uint32_t from, uint32_t to, bool link) {
  return 0x48000000 | ((to - from) & 0x03FFFFFC) | (link ? 1 : 0);
}

// A routine of xam's replaced with one of ours.
bool Replace(cpu::XexModule* xam, uint32_t address, uint32_t stub,
             const char* name, cpu::GuestFunction::ExternHandler handler) {
  auto memory = kernel_state()->memory();
  for (uint32_t at : {address, stub}) {
    if (auto heap = memory->LookupHeap(at)) {
      const uint32_t page = heap->page_size();
      heap->Protect(at & ~(page - 1), page,
                    kMemoryProtectRead | kMemoryProtectWrite);
    }
  }
  const auto store = [&](uint32_t at, uint32_t word) {
    xe::store_and_swap<uint32_t>(memory->TranslateVirtual(at), word);
  };
  store(stub, 0x44000042);      // sc 2
  store(stub + 4, 0x4E800020);  // blr
  store(address, Branch(address, stub, false));
  cpu::Function* function = nullptr;
  const auto status = xam->DeclareFunction(stub, &function);
  if (!function) {
    return false;
  }
  function->set_end_address(stub + 4);
  function->set_name(name);
  static_cast<cpu::GuestFunction*>(function)->SetupExtern(handler, nullptr);
  if (status == cpu::Symbol::Status::kNew) {
    function->set_status(cpu::Symbol::Status::kDeclared);
  }
  return true;
}

}  // namespace

void ApplyXam(cpu::XexModule* xam) {
  auto memory = kernel_state()->memory();
  const auto word = [&](uint32_t at) {
    return memory->LookupHeap(at)
               ? xe::load_and_swap<uint32_t>(memory->TranslateVirtual(at))
               : 0xFFFFFFFF;
  };
  // (The first four begin with mflr r12, then bl to save their registers.)
  constexpr uint32_t kFirst = 0x7D8802A6;
  const auto saves = [](uint32_t address, uint32_t with) {
    return Branch(address + 4, with, true);
  };
  struct {
    uint32_t address, first, second;
    const char* name;
    cpu::GuestFunction::ExternHandler handler;
  } const kRoutines[] = {
      {kMakeAddress, kFirst, saves(kMakeAddress, 0x8172D3AC),
       "b360_avatar_item_address", MakeAddressHook},
      {kDownload, kFirst, saves(kDownload, 0x8172D3C0),
       "b360_avatar_item_download", DownloadHook},
      {kListBegin, kFirst, saves(kListBegin, 0x8172D3B8),
       "b360_avatar_closet_begin", ListBeginHook},
      {kListNext, kFirst, saves(kListNext, 0x8172D3AC),
       "b360_avatar_closet_next", ListNextHook},
      // mr r3, r4; mr r4, r5
      {kFindAccount, 0x7C832378, 0x7CA42B78, "b360_avatar_find_account",
       FindAccountHook},
  };
  uint32_t stub = kStubs;
  for (const auto& routine : kRoutines) {
    if (word(routine.address) != routine.first ||
        word(routine.address + 4) != routine.second || word(stub) != 0) {
      XELOGW(
          "Basically360 avatar store: not the 17559 xam.xex this is for - "
          "items can't be shown");
      return;
    }
    stub += 0x10;
  }
  stub = kStubs;
  for (const auto& routine : kRoutines) {
    if (!Replace(xam, routine.address, stub, routine.name, routine.handler)) {
      XELOGW("Basically360 avatar store: {} couldn't be put in xam.xex",
             routine.name);
      return;
    }
    stub += 0x10;
  }
  XELOGI("Basically360 avatar store: xam's avatar items come from {}",
         Enabled() ? xe::path_to_utf8(b360items::Root())
                   : std::string("the closet"));
}

bool Buy(uint32_t user_index, uint64_t offer_id) {
  const auto items = Items();
  const Item* item = items->FindOffer(offer_id);
  const uint32_t box = b360::XamLleExport(0x2CA);  // XamShowMessageBoxUI
  auto thread = XThread::GetCurrentThread();
  if (!item || !box || !thread) {
    XELOGW("Basically360 avatar store: can't buy offer {:016X}{}", offer_id,
           item ? "" : " (it isn't in the collection)");
    return false;
  }
  const bool owned = b360closet::Owns(item->id);
  const auto game = items->games.find(item->title_id());
  const std::u16string title = owned ? u"Already Yours" : u"Confirm Purchase";
  const std::u16string text = xe::to_utf16(fmt::format(
      "{}\n{}\n\n{}", item->title,
      game != items->games.end() ? game->second : item->shelf,
      owned ? "This item is already in your closet. Do you want to download it "
              "again?"
            : fmt::format("Price: {} Microsoft Points\nIt comes from your own "
                          "collection, so you won't be charged.",
                          item->price)));
  const std::u16string yes = owned ? u"Download Again" : u"Confirm Download";
  const std::u16string no = u"Cancel";

  // The box's texts, buttons and answer.
  struct Answer {
    MESSAGEBOX_RESULT result;
    XAM_OVERLAPPED overlapped;
    be<uint32_t> buttons[2];
  };
  auto memory = kernel_state()->memory();
  const uint32_t texts = uint32_t(sizeof(Answer));
  const uint32_t size =
      texts +
      uint32_t((title.size() + text.size() + yes.size() + no.size() + 4) * 2);
  const uint32_t block = memory->SystemHeapAlloc(size);
  if (!block) {
    return false;
  }
  memory->Zero(block, size);
  uint32_t at = block + texts;
  const auto put = [&](const std::u16string& value) {
    const uint32_t address = at;
    for (char16_t c : value) {
      xe::store_and_swap<uint16_t>(memory->TranslateVirtual(at), uint16_t(c));
      at += 2;
    }
    at += 2;
    return address;
  };
  auto answer = memory->TranslateVirtual<Answer*>(block);
  const uint32_t title_ptr = put(title), text_ptr = put(text);
  answer->buttons[0] = put(yes);
  answer->buttons[1] = put(no);
  uint64_t args[] = {user_index,
                     title_ptr,
                     text_ptr,
                     2,
                     block + uint32_t(offsetof(Answer, buttons)),
                     0,
                     0,
                     block + uint32_t(offsetof(Answer, result)),
                     block + uint32_t(offsetof(Answer, overlapped))};
  const uint32_t result = uint32_t(kernel_state()->processor()->Execute(
      thread->thread_state(), box, args, xe::countof(args)));
  XELOGI("Basically360 avatar store: buying \"{}\" ({:016X}): {:08X}",
         item->title, offer_id, result);
  if (result != X_ERROR_IO_PENDING) {
    memory->SystemHeapFree(block);
    return false;
  }
  std::thread([items, item, answer, block]() {
    while (answer->overlapped.result == X_ERROR_IO_PENDING) {
      xe::threading::Sleep(std::chrono::milliseconds(20));
    }
    const uint32_t closed = answer->overlapped.result;
    const uint32_t button = answer->result.ButtonPressed;
    const bool agreed = closed == X_ERROR_SUCCESS && !button;
    kernel_state()->memory()->SystemHeapFree(block);
    XELOGI("Basically360 avatar store: \"{}\" {} ({:X}, button {})",
           item->title, agreed ? "bought" : "not bought", closed, button);
    if (agreed && b360closet::Add(*items, *item)) {
      kernel_state()->BroadcastNotification(kXNotificationLiveContentInstalled,
                                            0);
    }
  }).detach();
  return true;
}

}  // namespace b360store
}  // namespace xam
}  // namespace kernel
}  // namespace xe

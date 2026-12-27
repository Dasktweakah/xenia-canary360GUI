/**
 ******************************************************************************
 * Basically360: a pretend Xbox LIVE web host for the 360 dashboard.          *
 * See b360_live_web.h.                                                       *
 ******************************************************************************
 */

#include "xenia/kernel/xam/b360_live_web.h"
#include "xenia/kernel/xam/b360_avatar_store.h"
#include "xenia/kernel/xam/b360_disc_tray.h"
#include "xenia/kernel/xam/b360_game_store.h"
#include "xenia/kernel/xam/b360_online.h"
#include "xenia/kernel/xam/b360_startup_hold.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <vector>

#include "xenia/base/cvar.h"
#include "xenia/base/filesystem.h"
#include "xenia/base/logging.h"
#include "xenia/base/string.h"
#include "xenia/base/string_util.h"
#include "xenia/base/utf8.h"
#include "xenia/emulator.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/title_id_utils.h"
#include "xenia/kernel/user_module.h"
#include "xenia/kernel/util/shim_utils.h"
#include "xenia/kernel/xthread.h"
#include "xenia/memory.h"

DECLARE_bool(b360_local_live);
DEFINE_path(b360_live_web_root, "",
            "Basically360: the folder the dashboard's pretend Xbox LIVE web "
            "host (http://b360.live/...) is served from, with b360_local_live. "
            "Empty: \"Xbox LIVE web\" in the storage root. A livehive.txt "
            "there (name=value lines) answers LiveHive settings.",
            "Live");

namespace xe {
namespace kernel {
namespace xam {

// xam_info.cc: the LiveHive values Basically360 answers.
std::optional<std::string> B360LiveHive(const std::string& name);

namespace b360web {

namespace {

// WinHTTP's values (XHttp is WinHTTP).
constexpr uint32_t kFlagAsync = 0x10000000;
constexpr uint32_t kStatusHandleClosing = 0x00000800;
constexpr uint32_t kStatusHeadersAvailable = 0x00020000;
constexpr uint32_t kStatusReadComplete = 0x00080000;
constexpr uint32_t kStatusSendRequestComplete = 0x00400000;
constexpr uint32_t kStatusRequestError = 0x00200000;
constexpr uint32_t kApiSendRequest = 5;  // WINHTTP_ASYNC_RESULT.dwResult
constexpr uint32_t kErrorCannotConnect = 12029;
constexpr uint32_t kErrorInsufficientBuffer = 122;
constexpr uint32_t kErrorInvalidHandle = 6;
constexpr uint32_t kErrorIncorrectHandleState = 12019;
constexpr uint32_t kErrorHeaderNotFound = 12150;
constexpr uint32_t kQueryCustom = 65535;
constexpr uint32_t kQueryFlagNumber = 0x20000000;
constexpr uint32_t kOptionContextValue = 45;

enum class Kind { kSession, kConnect, kRequest };

struct Handle {
  Kind kind;
  uint32_t session = 0;  // the session it belongs to (itself for a session)
  uint32_t parent = 0;
  bool async = false;
  uint32_t callback = 0;
  uint32_t notify_flags = 0;
  uint32_t context = 0;
  std::string host;
  // Another host with no folder of its own: nothing answers it. Like a real
  // console with no route there, connecting works and the request fails
  // when it's sent (the old dashboards break if XHttpConnect itself fails).
  bool unreachable = false;
  std::string verb;
  std::string object;
  std::string request_headers;
  std::string request_body;
  bool sent = false;
  bool received = false;
  uint32_t status = 0;
  std::string content_type;
  std::vector<uint8_t> body;
  size_t read_pos = 0;
  bool ws_stream = false;  // a web service call whose answer is a stream
};

struct Pending {
  uint32_t handle;
  uint32_t session;
  uint32_t status;
  uint32_t info;  // guest address, or 0
  uint32_t info_length;
  bool info_is_handle;  // info: a pointer to the handle (allocated on delivery)
  uint32_t error = 0;   // kStatusRequestError: info = a WINHTTP_ASYNC_RESULT
                        // {kApiSendRequest, error} (allocated on delivery)
};

std::mutex mutex_;
std::unordered_map<uint32_t, Handle> handles_;
std::deque<Pending> pending_;
uint32_t next_handle_ = 0x4E570010;  // 'NW'

uint32_t NewHandle(Handle h) {
  uint32_t id = next_handle_;
  next_handle_ += 4;
  if (h.kind == Kind::kSession) {
    h.session = id;
  }
  handles_.emplace(id, std::move(h));
  return id;
}

Handle* Find(uint32_t id) {
  auto it = handles_.find(id);
  return it == handles_.end() ? nullptr : &it->second;
}

std::filesystem::path Root() {
  if (!cvars::b360_live_web_root.empty()) {
    return cvars::b360_live_web_root;
  }
  return kernel_state()->emulator()->storage_root() / "Xbox LIVE web";
}

std::string Lower(std::string s) {
  std::transform(s.begin(), s.end(), s.begin(),
                 [](unsigned char c) { return char(std::tolower(c)); });
  return s;
}

std::string UrlDecode(const std::string& s) {
  std::string out;
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '%' && i + 2 < s.size() && std::isxdigit(uint8_t(s[i + 1])) &&
        std::isxdigit(uint8_t(s[i + 2]))) {
      out.push_back(char(std::stoi(s.substr(i + 1, 2), nullptr, 16)));
      i += 2;
    } else {
      out.push_back(s[i]);
    }
  }
  return out;
}

std::string ContentType(const std::filesystem::path& p) {
  std::string ext = Lower(p.extension().string());
  if (ext == ".xml" || ext == ".manifest") {
    return "text/xml";
  }
  if (ext == ".png") {
    return "image/png";
  }
  if (ext == ".jpg" || ext == ".jpeg") {
    return "image/jpeg";
  }
  if (ext == ".gif") {
    return "image/gif";
  }
  if (ext == ".json") {
    return "application/json";
  }
  if (ext == ".txt") {
    return "text/plain";
  }
  return "application/octet-stream";
}

// A file from the running dashboard's "epix" section (an XUIZ archive of its
// page layouts and built-in pages), read from its memory.
// A file from one of the running dashboard's XUIZ resource sections ("epix"
// for Metro; NXE 9199 keeps its home page in "homepage", with UTF-16 names).
bool DashEpixFile(const std::string& name, std::string* out,
                  const char* section = "epix") {
  auto module = kernel_state()->GetExecutableModule();
  if (!module) {
    return false;
  }
  uint32_t address = 0, size = 0;
  if (XFAILED(module->GetSection(section, &address, &size)) || size < 22) {
    return false;
  }
  const uint8_t* d =
      kernel_state()->memory()->TranslateVirtual<uint8_t*>(address);
  auto u32 = [&](size_t o) { return xe::load_and_swap<uint32_t>(d + o); };
  auto u16 = [&](size_t o) { return xe::load_and_swap<uint16_t>(d + o); };
  if (std::memcmp(d, "XUIZ", 4) != 0) {
    return false;
  }
  const uint32_t dir_size = u32(16);
  const uint32_t count = u16(20);
  size_t p = 22;
  const size_t data = 22 + size_t(dir_size);
  for (uint32_t i = 0; i < count && p + 9 <= data; ++i) {
    const uint32_t file_size = u32(p), offset = u32(p + 4);
    const uint8_t length = d[p + 8];
    std::string entry;
    // Old packages (NXE) store names as UTF-16: the first byte is then 0.
    if (length && p + 9 + 2 * size_t(length) <= data && d[p + 9] == 0) {
      for (uint8_t c = 0; c < length; ++c) {
        entry += char(d[p + 10 + 2 * c]);
      }
      p += 9 + 2 * size_t(length);
    } else {
      entry.assign(reinterpret_cast<const char*>(d + p + 9), length);
      p += 9 + length;
    }
    if (Lower(entry) == Lower(name)) {
      if (data + offset + file_size > size) {
        return false;
      }
      out->assign(reinterpret_cast<const char*>(d + data + offset), file_size);
      if (out->compare(0, 3, "\xEF\xBB\xBF") == 0) {
        out->erase(0, 3);
      }
      return true;
    }
  }
  return false;
}

// The <channel> blocks of a manifest, with their ids.
struct ChannelBlock {
  size_t start, end;
  std::string id;
};
std::vector<ChannelBlock> Channels(const std::string& xml) {
  std::vector<ChannelBlock> out;
  size_t p = 0;
  while ((p = xml.find("<channel>", p)) != std::string::npos) {
    size_t e = xml.find("</channel>", p);
    if (e == std::string::npos) {
      break;
    }
    e += 10;
    ChannelBlock c{p, e};
    size_t a = xml.find("<id>", p);
    size_t b = a == std::string::npos ? a : xml.find("</id>", a);
    if (a != std::string::npos && b != std::string::npos && b < e) {
      c.id = xml.substr(a + 4, b - a - 4);
    }
    out.push_back(c);
    p = e;
  }
  return out;
}

// dashhome.xml when the folder has none: the dashboard's own built-in page
// (dashhome-offline.xml from its epix section, read from Chris's dash.xex as
// it runs - never stored), with each channel that has a file in channels//
// (<ID>.xml, a whole <channel> block) replaced by that file; channel files with
// new ids are added at the end. Its Social channel becomes the online one when
// the console's online modules are there.
bool ComposeDashHome(const std::filesystem::path& folder,
                     std::vector<uint8_t>* body) {
  std::error_code ec;
  const auto channels = folder / "channels";
  if (!std::filesystem::is_directory(channels, ec)) {
    return false;
  }
  std::string xml;
  if (!DashEpixFile("dashhome-offline.xml", &xml)) {
    XELOGW("Basically360 web: the dashboard's built-in page isn't readable");
    return false;
  }
  // This is read from the dash.xex as it is, not from the copy PatchDashHome
  // hands the dashboard, so the Social channel is still the offline one.
  const bool online_social = b360::UseOnlineSocial(&xml);
  std::map<std::string, std::string> mine;
  for (auto& entry : std::filesystem::directory_iterator(channels, ec)) {
    if (Lower(entry.path().extension().string()) != ".xml") {
      continue;
    }
    std::ifstream in(entry.path(), std::ios::binary);
    std::string text((std::istreambuf_iterator<char>(in)),
                     std::istreambuf_iterator<char>());
    if (text.compare(0, 3, "\xEF\xBB\xBF") == 0) {
      text.erase(0, 3);
    }
    mine[Lower(entry.path().stem().string())] = text;
  }
  auto blocks = Channels(xml);
  std::string out;
  size_t at = 0;
  for (const auto& c : blocks) {
    out += xml.substr(at, c.start - at);
    auto it = mine.find(Lower(c.id));
    if (it != mine.end()) {
      out += it->second;
      mine.erase(it);
    } else {
      out += xml.substr(c.start, c.end - c.start);
    }
    at = c.end;
  }
  std::string tail = xml.substr(at);
  std::string added;
  for (auto& [id, text] : mine) {
    added += text + "\n";
  }
  size_t close = tail.rfind("</manifest>");
  if (close != std::string::npos) {
    tail.insert(close, added);
  }
  out += tail;
  // (A channel file of the user's own can name the online one, too.)
  b360::UseOnlineSocial(&out);
  body->assign(out.begin(), out.end());
  XELOGI(
      "Basically360 web: dashhome.xml made from the dashboard's own page "
      "and {} ({} Social channel)",
      xe::path_to_utf8(channels), online_social ? "online" : "its own");
  return true;
}

// Small files real Xbox LIVE hosts served that every console asked for,
// answered when the web folder has no copy. With an empty path: whether the
// host has any. assets.xbox.com/XBOXNCSI.txt is the "can I reach the
// Internet?" probe of Test Xbox LIVE Connection (NXE 9199): without it the
// test stops at "Can't access the Internet".
// notice.xbox.com/xml/<lang>-<country>/servicestatus.xml is Xbox LIVE's list
// of service alerts, which NXE fetches at start and after the test: a
// NewDataSet of <Table> elements, each with a <MessageText>. The built-in one
// has no alerts (every service up); a copy in the web folder's
// notice.xbox.com folder can post pretend ones.
bool BuiltInFile(const std::string& host, const std::string& path,
                 std::vector<uint8_t>* body) {
  const std::string h = Lower(host);
  const std::string p = Lower(path);
  if (h == "assets.xbox.com") {
    if (path.empty()) {
      return true;
    }
    if (p != "/xboxncsi.txt") {
      return false;
    }
    static const char kNcsi[] = "XBOX NCSI";
    body->assign(kNcsi, kNcsi + sizeof(kNcsi) - 1);
    return true;
  }
  if (h == "notice.xbox.com") {
    if (path.empty()) {
      return true;
    }
    static const char kSuffix[] = "/servicestatus.xml";
    const size_t n = sizeof(kSuffix) - 1;
    if (p.compare(0, 5, "/xml/") != 0 || p.size() <= 5 + n ||
        p.compare(p.size() - n, n, kSuffix) != 0) {
      return false;
    }
    static const char kNoAlerts[] =
        "<?xml version=\"1.0\" standalone=\"yes\"?>\r\n"
        "<NewDataSet>\r\n</NewDataSet>\r\n";
    body->assign(kNoAlerts, kNoAlerts + sizeof(kNoAlerts) - 1);
    return true;
  }
  return false;
}

// NXE (9199) asks EpixUriRoot + EpixManifestUriPath for its online home page
// (homepage.xml) and the channel pages it names; Metro V1 (14699-15574) asks
// the same two for its dashhome.xml. When the web folder has no such file,
// answer with the dashboard's own built-in one, read from the dash.xex as it
// runs - never stored: NXE/Kinect's "homepage" section (homepage.xml is its
// emb_homepage.xml, other names as they are), Metro V1's "epix" section
// (dashhome.xml is its emb_dashhome.xml). Without a page they show "Some Xbox
// LIVE content is temporarily unavailable (8b010002)" at every start.
// A Kinect home page gets a Game Marketplace channel when the store's modules
// are here (b360_game_store).
bool DashHomepageFile(const std::string& name, std::vector<uint8_t>* body) {
  if (b360catalog::ChannelPage(name, body)) {
    return true;
  }
  std::string text;
  const std::string lower = Lower(name);
  std::string want = name;
  const char* section = "homepage";
  if (lower == "homepage.xml") {
    want = "emb_homepage.xml";
  } else if (lower == "dashhome.xml") {
    want = "emb_dashhome.xml";
    section = "epix";
  }
  if (!DashEpixFile(want, &text, section)) {
    return false;
  }
  // NXE 7356-7371's built-in homepage.xml never closes its <helptext> tags
  // ("...%<helptext>"): as a Live page it doesn't parse, and the dash shows
  // "Some Xbox LIVE content is temporarily unavailable (8b010008)". Close
  // each one that's opened again before any other tag.
  for (size_t p = text.find("<helptext>"); p != std::string::npos;
       p = text.find("<helptext>", p)) {
    p += 10;
    size_t next = text.find('<', p);
    if (next != std::string::npos &&
        text.compare(next, 10, "<helptext>") == 0) {
      text.insert(next + 1, "/");
      p = next + 11;
    }
  }
  const bool store = lower == "homepage.xml" && b360catalog::AddChannel(&text);
  body->assign(text.begin(), text.end());
  XELOGI("Basically360 web: {} is the dashboard's own built-in {} ({}{})", name,
         want, section, store ? ", with a Game Marketplace" : "");
  return true;
}

// The ?query's name=value pairs (names lower-case, values decoded).
std::map<std::string, std::string> QueryParams(const std::string& query) {
  std::map<std::string, std::string> out;
  size_t start = query.empty() || query[0] != '?' ? 0 : 1;
  while (start < query.size()) {
    size_t end = query.find('&', start);
    if (end == std::string::npos) {
      end = query.size();
    }
    std::string pair = query.substr(start, end - start);
    size_t eq = pair.find('=');
    std::string name = Lower(UrlDecode(pair.substr(0, eq)));
    if (!name.empty()) {
      out[name] = eq == std::string::npos ? "" : UrlDecode(pair.substr(eq + 1));
    }
    start = end + 1;
  }
  return out;
}

// A folder can hold answers picked by the request's query: files named
// "q name=value name=value.xml" (a "." in a value stays, e.g.
// "q pagenum=1 producttypes=1.5.18.xml"). Every pair in the name must match
// the query (names and values case-insensitive); the file with the most
// pairs wins. A plain "q.xml" matches any query.
std::filesystem::path PickQueryFile(const std::filesystem::path& dir,
                                    const std::string& query) {
  auto params = QueryParams(query);
  std::filesystem::path best;
  int best_count = -1;
  std::error_code ec;
  for (auto& entry : std::filesystem::directory_iterator(dir, ec)) {
    if (!entry.is_regular_file(ec)) {
      continue;
    }
    std::string name = xe::path_to_utf8(entry.path().filename());
    std::string lower = Lower(name);
    if (lower.size() < 5 || lower.compare(lower.size() - 4, 4, ".xml") != 0 ||
        lower[0] != 'q' || (lower[1] != ' ' && lower[1] != '.')) {
      continue;
    }
    std::string spec = lower.substr(1, lower.size() - 5);
    int count = 0;
    bool ok = true;
    size_t start = 0;
    while (ok && start < spec.size()) {
      size_t end = spec.find(' ', start);
      if (end == std::string::npos) {
        end = spec.size();
      }
      std::string pair = spec.substr(start, end - start);
      start = end + 1;
      if (pair.empty()) {
        continue;
      }
      size_t eq = pair.find('=');
      std::string key = pair.substr(0, eq);
      std::string want = eq == std::string::npos ? "" : pair.substr(eq + 1);
      auto it = params.find(key);
      ok = it != params.end() && Lower(it->second) == want;
      ++count;
    }
    if (ok && count > best_count) {
      best = entry.path();
      best_count = count;
    }
  }
  return best;
}

// A Store query with a keyword (the Search tile's list, xam_info.cc: what was
// typed on the keyboard, "keyword=..." in the catalog query): answered from
// the folder's "search.xml" - every listed game and app in one feed, which
// Basically360 writes - keeping the entries whose title has the keyword (any
// case) and whose productType is one the query asks for, a page at a time.
bool ComposeKeywordSearch(const std::filesystem::path& dir,
                          const std::string& query, std::string* out) {
  auto params = QueryParams(query);
  auto kw = params.find("keyword");
  if (kw == params.end() || kw->second.empty()) {
    return false;
  }
  std::error_code ec;
  const auto index = dir / "search.xml";
  if (!std::filesystem::is_regular_file(index, ec)) {
    return false;
  }
  std::ifstream in(index, std::ios::binary);
  std::string feed((std::istreambuf_iterator<char>(in)),
                   std::istreambuf_iterator<char>());
  const size_t first = feed.find("<a:entry");
  const size_t end = feed.rfind("</a:feed>");
  if (first == std::string::npos || end == std::string::npos || end < first) {
    return false;
  }
  std::vector<std::string> types;
  if (auto t = params.find("producttypes"); t != params.end()) {
    size_t start = 0;
    while (start <= t->second.size()) {
      size_t dot = t->second.find('.', start);
      if (dot == std::string::npos) {
        dot = t->second.size();
      }
      if (dot > start) {
        types.push_back(t->second.substr(start, dot - start));
      }
      start = dot + 1;
    }
  }
  const std::string want = Lower(kw->second);
  std::vector<std::string> hits;
  size_t at = first;
  while (at < end) {
    size_t close = feed.find("</a:entry>", at);
    if (close == std::string::npos) {
      break;
    }
    close += 10;
    std::string entry = feed.substr(at, close - at);
    at = feed.find("<a:entry", close);
    if (at == std::string::npos) {
      at = end;
    }
    const size_t t0 = entry.find("<a:title>");
    const size_t t1 = entry.find("</a:title>");
    if (t0 == std::string::npos || t1 == std::string::npos || t1 < t0) {
      continue;
    }
    if (Lower(entry.substr(t0 + 9, t1 - t0 - 9)).find(want) ==
        std::string::npos) {
      continue;
    }
    if (!types.empty()) {
      const size_t p0 = entry.find("<productType>");
      const size_t p1 = entry.find("</productType>");
      if (p0 == std::string::npos || p1 == std::string::npos) {
        continue;
      }
      const std::string type = entry.substr(p0 + 13, p1 - p0 - 13);
      if (std::find(types.begin(), types.end(), type) == types.end()) {
        continue;
      }
    }
    hits.push_back(std::move(entry));
  }
  size_t page = 1, size = 100;
  if (auto p = params.find("pagenum"); p != params.end()) {
    page = std::max<size_t>(1, std::strtoul(p->second.c_str(), nullptr, 10));
  }
  if (auto p = params.find("pagesize"); p != params.end()) {
    size = std::max<size_t>(1, std::strtoul(p->second.c_str(), nullptr, 10));
  }
  const size_t from = std::min(hits.size(), (page - 1) * size);
  const size_t to = std::min(hits.size(), from + size);
  // The feed's head with this answer's counts.
  std::string head = feed.substr(0, first);
  auto set = [&head](const std::string& tag, size_t n) {
    const size_t a = head.find("<" + tag + ">");
    const size_t b = head.find("</" + tag + ">");
    if (a != std::string::npos && b != std::string::npos && b > a) {
      head.replace(a + tag.size() + 2, b - a - tag.size() - 2,
                   std::to_string(n));
    }
  };
  set("totalItems", hits.size());
  set("numItems", to - from);
  *out = head;
  for (size_t i = from; i < to; i++) {
    std::string e = hits[i];
    const size_t n0 = e.find("itemNum=\"");
    if (n0 != std::string::npos) {
      const size_t n1 = e.find('"', n0 + 9);
      if (n1 != std::string::npos) {
        e.replace(n0 + 9, n1 - n0 - 9, std::to_string(i - from + 1));
      }
    }
    *out += e;
  }
  *out += "</a:feed>";
  XELOGI("Basically360 web: keyword \"{}\" - {} matched, page {} ({} items)",
         kw->second, hits.size(), page, to - from);
  return true;
}

// The text of the first <tag>...</tag> in xml (empty if none).
std::string Element(const std::string& xml, const std::string& tag) {
  const size_t a = xml.find("<" + tag + ">");
  if (a == std::string::npos) {
    return "";
  }
  const size_t from = a + tag.size() + 2;
  const size_t b = xml.find("</" + tag + ">", from);
  return b == std::string::npos ? "" : xml.substr(from, b - from);
}

// An element's text as it reads (A&amp;E is "A&E").
std::string XmlText(std::string t) {
  static const std::pair<const char*, const char*> entities[] = {
      {"&lt;", "<"},   {"&gt;", ">"},  {"&quot;", "\""},
      {"&apos;", "'"}, {"&#39;", "'"}, {"&amp;", "&"}};
  for (const auto& e : entities) {
    size_t p = 0;
    while ((p = t.find(e.first, p)) != std::string::npos) {
      t.replace(p, std::strlen(e.first), e.second);
      p += std::strlen(e.second);
    }
  }
  return t;
}

// "a.b.c" or "a,b,c" as lower-case parts.
std::vector<std::string> ListParam(const std::string& value) {
  std::vector<std::string> out;
  std::string part;
  for (char c : value + ".") {
    if (c == '.' || c == ',') {
      if (!part.empty()) {
        out.push_back(Lower(part));
      }
      part.clear();
    } else if (c != ' ') {
      part += c;
    }
  }
  return out;
}

// Whether one of an EDS item's Genres/Genre/Name is `genre` (lower case).
bool HasGenre(const std::string& item, const std::string& genre) {
  const std::string genres = Element(item, "Genres");
  size_t at = 0;
  while ((at = genres.find("<Name>", at)) != std::string::npos) {
    const size_t end = genres.find("</Name>", at);
    if (end == std::string::npos) {
      break;
    }
    if (Lower(XmlText(genres.substr(at + 6, end - at - 6))) == genre) {
      return true;
    }
    at = end;
  }
  return false;
}

// The search app's media searches (EDS, Entertainment Discovery Services:
// <SearchDataURL>/<locale>/crossMediaGroupSearch?q=..., /browse, /details?
// ids=..., /related): answered from the folder's "items.xml" - an EDS answer
// listing every item, which Basically360 writes - keeping the <Item>s that
// fit the query: q (in the Name, any case), ids (the ID), desiredMediaItemTypes
// / mediaItemType (the MediaItemType or the MediaGroup: the video Store asks
// for "MovieType" / "TVType" groups as well as "Movie" / "TVSeries" types),
// genre (one of the item's Genres/Genre/Name, any case), sorted by orderBy
// (releaseDate: newest ReleaseDate first; ...Rating: highest
// AverageUserRating first; anything else, e.g. MostPopular: file order), then
// maxItems from continuationToken (a plain item count here). The rest of
// items.xml stays as it is.
bool ComposeEdsQuery(const std::filesystem::path& dir, const std::string& query,
                     std::string* out) {
  auto params = QueryParams(query);
  std::error_code ec;
  const auto index = dir / "items.xml";
  if (!std::filesystem::is_regular_file(index, ec)) {
    return false;
  }
  std::ifstream in(index, std::ios::binary);
  std::string all((std::istreambuf_iterator<char>(in)),
                  std::istreambuf_iterator<char>());
  const size_t first = all.find("<Item>");
  const size_t last = all.rfind("</Item>");
  if (first == std::string::npos || last == std::string::npos || last < first) {
    *out = all;
    return true;
  }
  const size_t end = last + 7;
  std::string want;
  if (auto q = params.find("q"); q != params.end()) {
    want = Lower(q->second);
  }
  std::vector<std::string> ids, types;
  for (const char* name : {"ids", "id"}) {
    if (auto v = params.find(name); v != params.end()) {
      ids = ListParam(v->second);
    }
  }
  for (const char* name : {"desiredmediaitemtypes", "mediaitemtype"}) {
    if (auto v = params.find(name); v != params.end() && types.empty()) {
      types = ListParam(v->second);
    }
  }
  std::string genre;
  if (auto g = params.find("genre"); g != params.end()) {
    genre = Lower(g->second);
  }
  std::vector<std::string> hits;
  size_t at = first;
  while (at != std::string::npos && at < end) {
    size_t close = all.find("</Item>", at);
    if (close == std::string::npos) {
      break;
    }
    close += 7;
    std::string item = all.substr(at, close - at);
    at = all.find("<Item>", close);
    if (!want.empty() &&
        Lower(XmlText(Element(item, "Name"))).find(want) == std::string::npos &&
        Lower(XmlText(Element(item, "ReducedName"))).find(want) ==
            std::string::npos) {
      continue;
    }
    if (!ids.empty() && std::find(ids.begin(), ids.end(),
                                  Lower(Element(item, "ID"))) == ids.end()) {
      continue;
    }
    if (!types.empty() &&
        std::find(types.begin(), types.end(),
                  Lower(Element(item, "MediaItemType"))) == types.end() &&
        std::find(types.begin(), types.end(),
                  Lower(Element(item, "MediaGroup"))) == types.end()) {
      continue;
    }
    if (!genre.empty() && !HasGenre(item, genre)) {
      continue;
    }
    hits.push_back(std::move(item));
  }
  if (auto o = params.find("orderby"); o != params.end()) {
    const std::string order = Lower(o->second);
    if (order == "releasedate") {
      std::stable_sort(hits.begin(), hits.end(),
                       [](const std::string& a, const std::string& b) {
                         return Element(a, "ReleaseDate") >
                                Element(b, "ReleaseDate");
                       });
    } else if (order.find("rating") != std::string::npos) {
      auto rating = [](const std::string& item) {
        return std::strtod(Element(item, "AverageUserRating").c_str(), nullptr);
      };
      std::stable_sort(hits.begin(), hits.end(),
                       [&](const std::string& a, const std::string& b) {
                         return rating(a) > rating(b);
                       });
    }
  }
  size_t skip = 0, count = hits.size();
  if (auto t = params.find("continuationtoken"); t != params.end()) {
    skip = std::strtoul(t->second.c_str(), nullptr, 10);
  }
  if (auto t = params.find("skipitems"); t != params.end()) {
    skip = std::strtoul(t->second.c_str(), nullptr, 10);
  }
  if (auto m = params.find("maxitems"); m != params.end()) {
    count = std::max<size_t>(1, std::strtoul(m->second.c_str(), nullptr, 10));
  }
  const size_t from = std::min(skip, hits.size());
  const size_t to = std::min(hits.size(), from + count);
  std::string head = all.substr(0, first), tail = all.substr(end);
  // The next page's token, or none.
  for (std::string* part : {&head, &tail}) {
    const size_t a = part->find("<ContinuationToken>");
    const size_t b = part->find("</ContinuationToken>");
    if (a != std::string::npos && b != std::string::npos && b > a) {
      part->replace(a, b + 20 - a,
                    to < hits.size()
                        ? "<ContinuationToken>" + std::to_string(to) +
                              "</ContinuationToken>"
                        : "");
    }
  }
  if (!want.empty()) {
    // A search's totals per media group and type, as the search app reads
    // them (Totals/ResultCounter{Name, Count, MediaItemTypes}); replaces any
    // in the file.
    for (std::string* part : {&head, &tail}) {
      const size_t a = part->find("<Totals>");
      const size_t b = part->find("</Totals>");
      if (a != std::string::npos && b != std::string::npos && b > a) {
        part->erase(a, b + 9 - a);
      }
    }
    std::vector<std::pair<std::string, std::vector<std::string>>> groups;
    std::map<std::string, size_t> group_counts, type_counts;
    for (const auto& item : hits) {
      const std::string group = Element(item, "MediaGroup");
      const std::string type = Element(item, "MediaItemType");
      auto g = std::find_if(groups.begin(), groups.end(),
                            [&](const auto& e) { return e.first == group; });
      if (g == groups.end()) {
        groups.push_back({group, {}});
        g = groups.end() - 1;
      }
      if (std::find(g->second.begin(), g->second.end(), type) ==
          g->second.end()) {
        g->second.push_back(type);
      }
      group_counts[group]++;
      type_counts[group + "/" + type]++;
    }
    std::string totals = "<Totals>";
    for (const auto& [group, group_types] : groups) {
      totals += "<ResultCounter><Name>" + group + "</Name><Count>" +
                std::to_string(group_counts[group]) +
                "</Count><MediaItemTypes>";
      for (const auto& type : group_types) {
        totals += "<ResultCounter><Name>" + type + "</Name><Count>" +
                  std::to_string(type_counts[group + "/" + type]) +
                  "</Count></ResultCounter>";
      }
      totals += "</MediaItemTypes></ResultCounter>";
    }
    totals += "</Totals>";
    const size_t items_end = tail.find("</Items>");
    tail.insert(items_end == std::string::npos ? 0 : items_end + 8, totals);
  }
  *out = head;
  for (size_t i = from; i < to; i++) {
    *out += hits[i];
  }
  *out += tail;
  XELOGI("Basically360 web: EDS {} - {} matched, {} to {}", query, hits.size(),
         from, to);
  return true;
}

// The search app's Bing word suggestions as you type (<SearchAutosuggestURL>
// ?q=...&ds=bbxcomplete): names from the same items.xml that hold the typed
// text, the ones that start with it first, up to 6 - as the app reads Bing's
// answer: AS/Results/Suggests/Txt.
bool ComposeSuggestions(const std::filesystem::path& dir,
                        const std::string& query, std::string* out) {
  auto params = QueryParams(query);
  std::error_code ec;
  const auto index = dir / "items.xml";
  if (!std::filesystem::is_regular_file(index, ec)) {
    return false;
  }
  std::ifstream in(index, std::ios::binary);
  std::string all((std::istreambuf_iterator<char>(in)),
                  std::istreambuf_iterator<char>());
  std::string want;
  if (auto q = params.find("q"); q != params.end()) {
    want = Lower(q->second);
  }
  std::vector<std::string> starts, contains;
  size_t at = all.find("<Item>");
  while (at != std::string::npos && !want.empty()) {
    size_t close = all.find("</Item>", at);
    if (close == std::string::npos) {
      break;
    }
    const std::string name = Element(all.substr(at, close - at), "Name");
    at = all.find("<Item>", close);
    const size_t hit = Lower(XmlText(name)).find(want);
    if (name.empty() || hit == std::string::npos) {
      continue;
    }
    auto& list = hit == 0 ? starts : contains;
    if (std::find(list.begin(), list.end(), name) == list.end()) {
      list.push_back(name);
    }
  }
  starts.insert(starts.end(), contains.begin(), contains.end());
  if (starts.size() > 6) {
    starts.resize(6);
  }
  *out = "<Response><AS><FullResults>1</FullResults><Results><Type>AS</Type>";
  for (const auto& name : starts) {
    *out += "<Suggests><Txt>" + name + "</Txt><Type>AS</Type></Suggests>";
  }
  *out += "</Results></AS></Response>";
  XELOGI("Basically360 web: suggestions for \"{}\" - {}", want, starts.size());
  return true;
}

// Fills in a request's response from the web folder.
void Serve(Handle& r) {
  // The Avatar Editor's Avatar Store, a Kinect dashboard's Game Marketplace.
  if (b360store::Serve(r.host, r.object, r.request_body, &r.body,
                       &r.content_type) ||
      b360catalog::Serve(r.host, r.object, r.request_body, &r.body,
                         &r.content_type)) {
    r.read_pos = 0;
    r.status = 200;
    XELOGI("Basically360 web: {} http://{}{} -> 200 ({} bytes) [store]", r.verb,
           r.host, r.object.substr(0, 200), r.body.size());
    return;
  }
  std::string path = r.object;
  size_t q = path.find_first_of("?#");
  if (q == std::string::npos) {
    // The search app adds "&format=jpg" to an image's ResizeUrl as if it
    // already had a query ("...boxartlg.jpg&format=jpg").
    q = path.find('&');
  }
  std::string query;
  if (q != std::string::npos) {
    query = path.substr(q);
    path.resize(q);
  }
  path = UrlDecode(path);
  std::filesystem::path rel;
  bool bad = false;
  size_t start = 0;
  while (start <= path.size()) {
    size_t end = path.find('/', start);
    if (end == std::string::npos) {
      end = path.size();
    }
    std::string part = path.substr(start, end - start);
    if (part == "..") {
      bad = true;
    }
    if (!part.empty() && part != ".") {
      rel /= xe::to_path(part);
    }
    start = end + 1;
  }
  // b360.live is the folder itself; another host its own folder in it.
  std::filesystem::path file =
      (r.host == kHost ? Root() : Root() / xe::to_path(r.host)) / rel;
  std::error_code ec;
  std::string keyword_feed;
  // The Store's own EDS calls (a pinned app's page: /media/en-us/Details?
  // ids=...&mediaGroup=AppType) are the search app's under eds\media.
  if (!bad && r.host == kHost && !std::filesystem::exists(file, ec) &&
      Lower(path).rfind("/media/", 0) == 0) {
    std::vector<std::filesystem::path> parts(rel.begin(), rel.end());
    const std::filesystem::path locale_dir =
        parts.size() == 3 ? parts[1] : std::filesystem::path();
    const auto eds_dir = Root() / "eds" / "media";
    std::filesystem::path match;
    for (const auto& e : std::filesystem::directory_iterator(eds_dir, ec)) {
      if (xe::utf8::equal_case(xe::path_to_utf8(e.path().filename()),
                               xe::path_to_utf8(locale_dir))) {
        match = e.path();
      }
    }
    if (!match.empty() && !locale_dir.empty()) {
      file = match / rel.filename();
    }
  }
  // (an EDS endpoint - crossMediaGroupSearch, details, browse, related - is
  // a name in the folder that has items.xml)
  const bool eds_endpoint =
      !bad && !std::filesystem::exists(file, ec) &&
      std::filesystem::is_regular_file(file.parent_path() / "items.xml", ec);
  if (eds_endpoint && Lower(file.filename().string()) == "qsonhs.aspx" &&
      ComposeSuggestions(file.parent_path(), query, &keyword_feed)) {
    r.body.assign(keyword_feed.begin(), keyword_feed.end());
    r.read_pos = 0;
    r.status = 200;
    r.content_type = "application/xml";
    return;
  }
  if (!bad && (eds_endpoint || std::filesystem::is_directory(file, ec)) &&
      ComposeEdsQuery(eds_endpoint ? file.parent_path() : file, query,
                      &keyword_feed)) {
    file = eds_endpoint ? file.parent_path() : file;
    r.body.assign(keyword_feed.begin(), keyword_feed.end());
    r.read_pos = 0;
    r.status = 200;
    r.content_type = "application/xml";
    XELOGI("Basically360 web: {} http://{}{} -> 200 ({} bytes) [{}]", r.verb,
           r.host, r.object, r.body.size(),
           xe::path_to_utf8(file / "items.xml"));
    return;
  }
  if (!bad && std::filesystem::is_directory(file, ec) && !query.empty() &&
      ComposeKeywordSearch(file, query, &keyword_feed)) {
    r.body.assign(keyword_feed.begin(), keyword_feed.end());
    r.read_pos = 0;
    r.status = 200;
    r.content_type = "text/xml";
    XELOGI("Basically360 web: {} http://{}{} -> 200 ({} bytes) [{}]", r.verb,
           r.host, r.object, r.body.size(),
           xe::path_to_utf8(file / "search.xml"));
    if (r.verb == "HEAD") {
      r.body.clear();
    }
    return;
  }
  if (!bad && std::filesystem::is_directory(file, ec)) {
    std::filesystem::path picked;
    if (!query.empty()) {
      picked = PickQueryFile(file, query);
    }
    file = picked.empty() ? file / "index.xml" : picked;
  }
  r.body.clear();
  r.read_pos = 0;
  if (!bad && std::filesystem::is_regular_file(file, ec)) {
    std::ifstream in(file, std::ios::binary);
    r.body.assign(std::istreambuf_iterator<char>(in),
                  std::istreambuf_iterator<char>());
    r.status = 200;
    r.content_type = ContentType(file);
  } else if (!bad && Lower(file.filename().string()) == "dashhome.xml" &&
             ComposeDashHome(file.parent_path(), &r.body)) {
    r.status = 200;
    r.content_type = "text/xml";
  } else if (!bad && BuiltInFile(r.host, path, &r.body)) {
    r.status = 200;
    r.content_type = ContentType(file);
  } else if (!bad && DashHomepageFile(file.filename().string(), &r.body)) {
    r.status = 200;
    r.content_type = ContentType(file);
  } else if (!bad && b360::DiscTrayPicture(path, &file, &r.body)) {
    // The "Play Game" tile's picture for the game in the disc tray, from its
    // Disc art folder (b360_disc_art).
    r.status = 200;
    r.content_type = "image/jpeg";
  } else {
    r.status = 404;
    r.content_type = "text/plain";
  }
  if (r.verb == "HEAD") {
    r.body.clear();
  }
  XELOGI("Basically360 web: {} http://{}{} -> {} ({} bytes){}", r.verb, r.host,
         r.object, r.status, r.body.size(),
         r.status == 404
             ? fmt::format(" [looked for {}]", xe::path_to_utf8(file))
             : fmt::format(" [{}]", xe::path_to_utf8(file)));
  if (!r.request_headers.empty() || !r.request_body.empty()) {
    std::string h = r.request_headers;
    std::replace(h.begin(), h.end(), '\r', ' ');
    std::replace(h.begin(), h.end(), '\n', '|');
    XELOGI("Basically360 web:   headers: {}  body ({} bytes): {}", h,
           r.request_body.size(), r.request_body.substr(0, 2000));
  }
}

void Queue(const Handle& h, uint32_t id, uint32_t status, uint32_t info,
           uint32_t info_length, bool info_is_handle = false) {
  if (!h.async || !h.callback || !(h.notify_flags & status)) {
    return;
  }
  pending_.push_back(
      {id, h.session, status, info, info_length, info_is_handle});
}

// The callback a handle reports to: its own, else its parent's (WinHTTP
// handles inherit the callback of the handle they were made from).
void Inherit(Handle& h) {
  if (h.callback || !h.parent) {
    return;
  }
  if (Handle* p = Find(h.parent)) {
    if (!p->callback) {
      Inherit(*p);
    }
    h.callback = p->callback;
    h.notify_flags = p->notify_flags;
  }
}

std::string RawHeaders(const Handle& r) {
  return fmt::format(
      "HTTP/1.1 {} {}\r\nContent-Length: {}\r\nContent-Type: {}\r\n"
      "Cache-Control: no-cache\r\n\r\n",
      r.status, r.status == 200 ? "OK" : "Not Found", r.body.size(),
      r.content_type);
}

}  // namespace

// Only the dashboard and the console's Avatar Editor (its Avatar Store): games
// keep the old behaviour (see xam_net.cc).
bool Enabled() {
  const uint32_t title_id = kernel_state()->title_id();
  return cvars::b360_local_live &&
         (title_id == kDashboardID || title_id == kAvatarEditorID);
}

std::filesystem::path WebRoot() { return Root(); }

const char* DashEpixManifestPath() {
  std::string text;
  if (DashEpixFile("emb_homepage.xml", &text, "homepage")) {
    return "/nxe-epix/$locale/";
  }
  if (DashEpixFile("emb_dashhome.xml", &text, "epix")) {
    return "/metro-v1-epix/$locale/";
  }
  return nullptr;
}

std::optional<std::string> HiveOverride(const std::string& name) {
  if (!Enabled()) {
    return std::nullopt;
  }
  std::ifstream in(Root() / "livehive.txt");
  std::string line;
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }
    if (line.empty() || line[0] == '#' || line[0] == ';') {
      continue;
    }
    size_t eq = line.find('=');
    if (eq == std::string::npos) {
      continue;
    }
    std::string key = line.substr(0, eq);
    while (!key.empty() && key.back() == ' ') {
      key.pop_back();
    }
    if (key != name) {
      continue;
    }
    std::string value = line.substr(eq + 1);
    while (!value.empty() && value.front() == ' ') {
      value.erase(0, 1);
    }
    return value;
  }
  return std::nullopt;
}

bool Open(uint32_t flags, uint32_t* result) {
  if (!Enabled()) {
    return false;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  Handle h{Kind::kSession};
  h.async = (flags & kFlagAsync) != 0;
  *result = NewHandle(std::move(h));
  XELOGI("Basically360 web: XHttpOpen(flags {:08X}) -> {:08X}{}", flags,
         *result, (flags & kFlagAsync) ? " (async)" : "");
  XThread::SetLastError(0);
  return true;
}

bool Connect(uint32_t session, const std::string& server, uint32_t port,
             uint32_t* result) {
  std::lock_guard<std::mutex> lock(mutex_);
  Handle* s = Find(session);
  if (!s) {
    return false;
  }
  Handle h{Kind::kConnect};
  h.session = s->session;
  h.parent = session;
  h.async = s->async;
  h.host = Lower(server);
  if (h.host != kHost) {
    // Another host (notice.xbox.com...): served from its own folder in the
    // web folder when there is one, else nothing answers it - but the
    // connection is still made, as on a console (WinHTTP connects only when
    // a request is sent). NXE's Network Settings page crashes when
    // XHttpConnect fails straight away.
    std::error_code ec;
    h.unreachable =
        h.host.empty() || h.host.find_first_of("/\\:") != std::string::npos ||
        h.host.find("..") != std::string::npos ||
        (!std::filesystem::is_directory(Root() / xe::to_path(h.host), ec) &&
         !BuiltInFile(h.host, "", nullptr) && !b360store::ServesHost(h.host) &&
         !b360catalog::ServesHost(h.host));
    XELOGI("Basically360 web: XHttpConnect({}:{}) -> {}", server, port,
           h.unreachable ? "not here (requests will fail)"
                         : "its folder in the web folder");
  }
  *result = NewHandle(std::move(h));
  XThread::SetLastError(0);
  return true;
}

bool SetStatusCallback(uint32_t handle, uint32_t callback, uint32_t flags,
                       uint32_t* result) {
  std::lock_guard<std::mutex> lock(mutex_);
  Handle* h = Find(handle);
  if (!h) {
    return false;
  }
  *result = h->callback;
  h->callback = callback;
  h->notify_flags = flags;
  XELOGI("Basically360 web: XHttpSetStatusCallback({:08X}, {:08X}, {:08X})",
         handle, callback, flags);
  XThread::SetLastError(0);
  return true;
}

// The disc in the tray's "Play <game>" tile picture
// (/global/<title ID>/<locale>/discintray.jpg): asked for as soon as the
// dashboard knows the disc, and on the console it comes with everything else.
bool IsDiscTrayPictureRequest(const std::string& object) {
  const std::string path = xe::utf8::lower_ascii(object);
  return path.starts_with("/global/") && path.ends_with("/discintray.jpg");
}

bool OpenRequest(uint32_t connect, const std::string& verb,
                 const std::string& object, uint32_t flags, uint32_t* result) {
  // As a console's first Xbox LIVE requests wait on the network, the
  // dashboard shows its own loading screen meanwhile. (Before the request is
  // sent: a reply that came in late is dropped as timed out.) The disc
  // tray's tile picture doesn't wait, or the tile fills in only after the
  // loading screen (Kinect asks for it while its loading screen is up).
  if (!IsDiscTrayPictureRequest(object)) {
    b360::WaitForStartupHold("an Xbox LIVE request");
  }
  std::lock_guard<std::mutex> lock(mutex_);
  Handle* c = Find(connect);
  if (!c) {
    return false;
  }
  Handle h{Kind::kRequest};
  h.session = c->session;
  h.parent = connect;
  h.async = c->async;
  h.host = c->host;
  h.unreachable = c->unreachable;
  h.verb = verb.empty() ? "GET" : verb;
  h.object = object.empty() ? "/" : object;
  if (h.object[0] != '/') {
    h.object.insert(h.object.begin(), '/');
  }
  *result = NewHandle(std::move(h));
  XThread::SetLastError(0);
  return true;
}

bool SendRequest(uint32_t request, uint32_t context, uint32_t headers,
                 uint32_t headers_length, uint32_t optional,
                 uint32_t optional_length, uint32_t* result) {
  std::lock_guard<std::mutex> lock(mutex_);
  Handle* r = Find(request);
  if (!r) {
    return false;
  }
  auto memory = kernel_state()->memory();
  r->request_headers.clear();
  r->request_body.clear();
  if (headers) {
    // XHttp headers are narrow text; read wide if it looks like UTF-16.
    auto p = memory->TranslateVirtual<const uint8_t*>(headers);
    bool wide = headers_length != 1 && p[0] == 0;
    uint32_t limit = headers_length == 0xFFFFFFFF ? 16384 : headers_length;
    for (uint32_t i = 0; i < limit && i < 16384; ++i) {
      char ch = wide ? char(p[i * 2 + 1]) : char(p[i]);
      if (!ch && headers_length == 0xFFFFFFFF) {
        break;
      }
      r->request_headers.push_back(ch);
    }
  }
  if (optional && optional_length) {
    auto p = memory->TranslateVirtual<const char*>(optional);
    r->request_body.assign(p, p + std::min<uint32_t>(optional_length, 65536));
  }
  if (r->kind != Kind::kRequest) {
    XThread::SetLastError(kErrorIncorrectHandleState);
    *result = 0;
    return true;
  }
  if (context) {
    r->context = context;
  }
  Inherit(*r);
  if (r->unreachable) {
    XELOGI("Basically360 web: {} http://{}{} -> can't connect", r->verb,
           r->host, r->object);
    if (r->async) {
      // Accepted; the failure comes through the callback (when it asks
      // for errors).
      if (r->callback && (r->notify_flags & kStatusRequestError)) {
        Pending p{request, r->session, kStatusRequestError, 0, 8, false};
        p.error = kErrorCannotConnect;
        pending_.push_back(p);
      }
      XThread::SetLastError(0);
      *result = 1;
    } else {
      XThread::SetLastError(kErrorCannotConnect);
      *result = 0;
    }
    return true;
  }
  Serve(*r);
  r->sent = true;
  Queue(*r, request, kStatusSendRequestComplete, 0, 0);
  XThread::SetLastError(0);
  *result = 1;
  return true;
}

bool ReceiveResponse(uint32_t request, uint32_t* result) {
  std::lock_guard<std::mutex> lock(mutex_);
  Handle* r = Find(request);
  if (!r) {
    return false;
  }
  if (!r->sent) {
    XThread::SetLastError(kErrorIncorrectHandleState);
    *result = 0;
    return true;
  }
  r->received = true;
  Queue(*r, request, kStatusHeadersAvailable, 0, 0);
  XThread::SetLastError(0);
  *result = 1;
  return true;
}

bool QueryHeaders(uint32_t request, uint32_t info_level, uint32_t name,
                  uint32_t buffer, uint32_t buffer_length_ptr,
                  uint32_t index_ptr, uint32_t* result) {
  std::lock_guard<std::mutex> lock(mutex_);
  Handle* r = Find(request);
  if (!r) {
    return false;
  }
  auto memory = kernel_state()->memory();
  *result = 0;
  if (!r->received || !buffer_length_ptr) {
    XThread::SetLastError(kErrorIncorrectHandleState);
    return true;
  }
  auto length = memory->TranslateVirtual<xe::be<uint32_t>*>(buffer_length_ptr);
  if (index_ptr && *memory->TranslateVirtual<xe::be<uint32_t>*>(index_ptr)) {
    XThread::SetLastError(kErrorHeaderNotFound);
    return true;
  }
  const uint32_t level = info_level & 0xFFFF;
  std::string value;
  bool numeric = false;
  uint32_t number = 0;
  switch (level) {
    case 19:  // STATUS_CODE
      value = std::to_string(r->status);
      number = r->status;
      numeric = true;
      break;
    case 20:  // STATUS_TEXT
      value = r->status == 200 ? "OK" : "Not Found";
      break;
    case 0xFFFE:  // XHttp: the status code (the dashboard checks < 400)
      value = std::to_string(r->status);
      number = r->status;
      numeric = true;
      break;
    case 9:  // XHttp: the content length (the dashboard asks for 8 bytes)
    case 5:  // CONTENT_LENGTH
      value = std::to_string(r->body.size());
      number = uint32_t(r->body.size());
      numeric = true;
      break;
    case 1:  // CONTENT_TYPE
      value = r->content_type;
      break;
    case 18:  // VERSION
      value = "HTTP/1.1";
      break;
    case 21:  // RAW_HEADERS (NUL separated)
      value = RawHeaders(*r);
      std::replace(value.begin(), value.end(), '\r', '\0');
      value.erase(std::remove(value.begin(), value.end(), '\n'), value.end());
      break;
    case 22:  // RAW_HEADERS_CRLF
      value = RawHeaders(*r);
      break;
    case kQueryCustom: {
      std::string n = name ? Lower(memory->TranslateVirtual<const char*>(name))
                           : std::string();
      if (n == "content-length") {
        value = std::to_string(r->body.size());
        number = uint32_t(r->body.size());
        numeric = true;
      } else if (n == "content-type") {
        value = r->content_type;
      } else {
        XThread::SetLastError(kErrorHeaderNotFound);
        return true;
      }
      break;
    }
    default:
      XELOGI("Basically360 web: XHttpQueryHeaders({:08X}) not answered",
             info_level);
      XThread::SetLastError(kErrorHeaderNotFound);
      return true;
  }
  if (info_level & kQueryFlagNumber) {
    if (!numeric) {
      XThread::SetLastError(kErrorHeaderNotFound);
      return true;
    }
    if (!buffer || *length < 4) {
      *length = 4;
      XThread::SetLastError(kErrorInsufficientBuffer);
      return true;
    }
    if (*length >= 8) {
      *memory->TranslateVirtual<xe::be<uint64_t>*>(buffer) = number;
      *length = 8;
    } else {
      *memory->TranslateVirtual<xe::be<uint32_t>*>(buffer) = number;
      *length = 4;
    }
  } else {
    const uint32_t need = uint32_t(value.size()) + 1;
    if (!buffer || *length < need) {
      *length = need;
      XThread::SetLastError(kErrorInsufficientBuffer);
      return true;
    }
    std::memcpy(memory->TranslateVirtual(buffer), value.data(), value.size());
    memory->TranslateVirtual<uint8_t*>(buffer)[value.size()] = 0;
    *length = uint32_t(value.size());
  }
  if (index_ptr) {
    *memory->TranslateVirtual<xe::be<uint32_t>*>(index_ptr) = 1;
  }
  XThread::SetLastError(0);
  *result = 1;
  return true;
}

bool ReadData(uint32_t request, uint32_t buffer, uint32_t size,
              uint32_t read_ptr, uint32_t* result) {
  std::lock_guard<std::mutex> lock(mutex_);
  Handle* r = Find(request);
  if (!r) {
    return false;
  }
  auto memory = kernel_state()->memory();
  const size_t left = r->body.size() - std::min(r->read_pos, r->body.size());
  const uint32_t n = uint32_t(std::min<size_t>(left, size));
  if (n && buffer) {
    std::memcpy(memory->TranslateVirtual(buffer), r->body.data() + r->read_pos,
                n);
  }
  r->read_pos += n;
  if (read_ptr) {
    *memory->TranslateVirtual<xe::be<uint32_t>*>(read_ptr) = n;
  }
  Queue(*r, request, kStatusReadComplete, buffer, n);
  XThread::SetLastError(0);
  *result = 1;
  return true;
}

bool SetOption(uint32_t handle, uint32_t option, uint32_t buffer,
               uint32_t length, uint32_t* result) {
  std::lock_guard<std::mutex> lock(mutex_);
  Handle* h = Find(handle);
  if (!h) {
    return false;
  }
  if (option == kOptionContextValue && buffer && length >= 4) {
    h->context =
        *kernel_state()->memory()->TranslateVirtual<xe::be<uint32_t>*>(buffer);
  }
  XThread::SetLastError(0);
  *result = 1;
  return true;
}

bool QueryOption(uint32_t handle, uint32_t option, uint32_t buffer,
                 uint32_t length_ptr, uint32_t* result) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!Find(handle)) {
    return false;
  }
  auto memory = kernel_state()->memory();
  // 23: the dashboard's web client asks it after the headers and keeps bit 0
  // as a flag; it gives up if the query fails. Answered 0.
  if (option == 23 && buffer && length_ptr &&
      *memory->TranslateVirtual<xe::be<uint32_t>*>(length_ptr) >= 4) {
    *memory->TranslateVirtual<xe::be<uint32_t>*>(buffer) = 0;
    *memory->TranslateVirtual<xe::be<uint32_t>*>(length_ptr) = 4;
    XThread::SetLastError(0);
    *result = 1;
    return true;
  }
  XELOGI("Basically360 web: XHttpQueryOption({:08X}, {}) not answered", handle,
         option);
  XThread::SetLastError(12018);  // ERROR_WINHTTP_INCORRECT_HANDLE_TYPE
  *result = 0;
  return true;
}

bool CloseHandle(uint32_t handle, uint32_t* result) {
  std::lock_guard<std::mutex> lock(mutex_);
  Handle* h = Find(handle);
  if (!h) {
    return false;
  }
  Inherit(*h);
  Handle copy = *h;
  handles_.erase(handle);
  // Its queued callbacks are dropped, then it says it's closing.
  pending_.erase(
      std::remove_if(pending_.begin(), pending_.end(),
                     [&](const Pending& p) { return p.handle == handle; }),
      pending_.end());
  if (copy.async && copy.callback &&
      (copy.notify_flags & kStatusHandleClosing)) {
    pending_.push_back(
        {handle, copy.session, kStatusHandleClosing, 0, 4, true});
    // Keep what delivery needs.
    Handle ghost{copy.kind};
    ghost.session = copy.session;
    ghost.callback = copy.callback;
    ghost.context = copy.context;
    ghost.async = true;
    handles_.emplace(handle | 0x80000000u, ghost);
  }
  XThread::SetLastError(0);
  *result = 1;
  return true;
}

bool DoWork(uint32_t session, uint32_t* result) {
  std::vector<Pending> work;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!Find(session)) {
      return false;
    }
    for (auto it = pending_.begin(); it != pending_.end();) {
      if (it->session == session) {
        work.push_back(*it);
        it = pending_.erase(it);
      } else {
        ++it;
      }
    }
  }
  auto thread = XThread::GetCurrentThread();
  auto memory = kernel_state()->memory();
  for (const Pending& p : work) {
    uint32_t callback = 0, context = 0;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      Handle* h = Find(p.info_is_handle ? (p.handle | 0x80000000u) : p.handle);
      if (!h) {
        continue;
      }
      callback = h->callback;
      context = h->context;
      if (p.info_is_handle) {
        handles_.erase(p.handle | 0x80000000u);
      }
    }
    if (!callback || !thread) {
      continue;
    }
    uint32_t info = p.info;
    if (p.info_is_handle) {
      info = memory->SystemHeapAlloc(4);
      *memory->TranslateVirtual<xe::be<uint32_t>*>(info) = p.handle;
    } else if (p.error) {
      info = memory->SystemHeapAlloc(8);
      auto async_result = memory->TranslateVirtual<xe::be<uint32_t>*>(info);
      async_result[0] = kApiSendRequest;
      async_result[1] = p.error;
    }
    uint64_t args[] = {p.handle, context, p.status, info, p.info_length};
    kernel_state()->processor()->Execute(thread->thread_state(), callback, args,
                                         xe::countof(args));
    if (p.info_is_handle || p.error) {
      memory->SystemHeapFree(info);
    }
  }
  XThread::SetLastError(0);
  *result = 1;
  return true;
}

// ---------------------------------------------------------------------------
// Xbox LIVE web service calls (XLIVEBASE 0x58072, 0x5806B, 0x5806D..F), as the
// 17559 search app (Dash.Search.xex) and Home's Bing tile (Dash.Search.lex)
// make them. Worked out from the app's own wrappers (Dash.Search.xex
// 0x9AD70BB0..0x9AD70F48) and their callers:
//   0x58072 (sync)  {url template, request desc, response desc, flags,
//                    &size}: the working buffer the call needs.
//   0x5806B (async) {user, url template, method, buffer, buffer size, flags,
//                    params, params size, request desc, 0, 0, response desc,
//                    relying party, &handle}: send.
//   0x5806D (async) {handle, &http status, response, response size}: the
//                    answer; a "t:stream" response is a dword: the body's
//                    length, read with 0x5806E.
//   0x5806E (async) {handle, buffer, size}: the next size bytes of the body.
//   0x5806F (async) {handle}: done.
// A descriptor lists the params: name{t:str|wstr|uint|bool,offset:N,size:N,
// loc:url|qs|hdr,max:N,opt:N} (opt: a dword at N that says it's there). The
// url template has {LiveHive:Name} and {param} parts; loc:qs params are the
// query. Only http://b360.live/... is answered (from the web folder); nothing
// goes to the network.
// ---------------------------------------------------------------------------
namespace {

constexpr uint32_t kWsOk = 0;
constexpr uint32_t kWsFail = 0x80004005;

std::string GuestString(uint32_t address, size_t max = 0x1000) {
  if (!address) {
    return "";
  }
  auto p = kernel_state()->memory()->TranslateVirtual<const char*>(address);
  size_t n = 0;
  while (n < max && p[n]) {
    n++;
  }
  return std::string(p, n);
}

struct WsField {
  std::string name, type, loc;
  uint32_t offset = 0, size = 0, opt = 0;
  bool has_opt = false;
};

std::vector<WsField> ParseDescriptor(const std::string& desc) {
  std::vector<WsField> out;
  size_t at = 0;
  while (at < desc.size()) {
    const size_t brace = desc.find('{', at);
    if (brace == std::string::npos) {
      break;
    }
    const size_t close = desc.find('}', brace);
    if (close == std::string::npos) {
      break;
    }
    WsField f;
    f.name = desc.substr(at, brace - at);
    while (!f.name.empty() &&
           (f.name.front() == ',' || f.name.front() == ' ')) {
      f.name.erase(0, 1);
    }
    std::string body = desc.substr(brace + 1, close - brace - 1);
    size_t s0 = 0;
    while (s0 <= body.size()) {
      size_t comma = body.find(',', s0);
      if (comma == std::string::npos) {
        comma = body.size();
      }
      const std::string kv = body.substr(s0, comma - s0);
      const size_t colon = kv.find(':');
      if (colon != std::string::npos) {
        const std::string k = kv.substr(0, colon), v = kv.substr(colon + 1);
        const uint32_t n = uint32_t(std::strtoul(v.c_str(), nullptr, 10));
        if (k == "t") {
          f.type = v;
        } else if (k == "loc") {
          f.loc = v;
        } else if (k == "offset") {
          f.offset = n;
        } else if (k == "size") {
          f.size = n;
        } else if (k == "opt") {
          f.opt = n;
          f.has_opt = true;
        }
      }
      s0 = comma + 1;
    }
    out.push_back(std::move(f));
    at = close + 1;
  }
  return out;
}

// A param's value from the params block, or nullopt when it isn't there.
std::optional<std::string> FieldValue(const WsField& f, const uint8_t* params,
                                      uint32_t params_size) {
  if (f.offset + std::max<uint32_t>(f.size, 1) > params_size) {
    return std::nullopt;
  }
  if (f.has_opt) {
    if (f.opt + 4 > params_size ||
        !xe::load_and_swap<uint32_t>(params + f.opt)) {
      return std::nullopt;
    }
  }
  const uint8_t* p = params + f.offset;
  if (f.type == "str") {
    size_t n = 0;
    while (n < f.size && p[n]) {
      n++;
    }
    return std::string(reinterpret_cast<const char*>(p), n);
  }
  if (f.type == "wstr") {
    std::u16string w;
    for (uint32_t i = 0; i + 1 < f.size; i += 2) {
      const char16_t c = char16_t((p[i] << 8) | p[i + 1]);
      if (!c) {
        break;
      }
      w += c;
    }
    return xe::to_utf8(w);
  }
  if (f.type == "uint") {
    return std::to_string(xe::load_and_swap<uint32_t>(p));
  }
  if (f.type == "int") {
    return std::to_string(int32_t(xe::load_and_swap<uint32_t>(p)));
  }
  if (f.type == "xuid" && f.size >= 8) {
    return std::to_string(xe::load_and_swap<uint64_t>(p));
  }
  if (f.type == "bool") {
    return std::string(xe::load_and_swap<uint32_t>(p) ? "true" : "false");
  }
  return std::nullopt;
}

std::string UrlEncode(const std::string& s) {
  static const char hex[] = "0123456789ABCDEF";
  std::string out;
  for (unsigned char c : s) {
    if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
      out += char(c);
    } else {
      out += '%';
      out += hex[c >> 4];
      out += hex[c & 15];
    }
  }
  return out;
}

}  // namespace

uint32_t WebServiceSize(uint32_t buffer, uint32_t length) {
  // (an in-process call: no length given)
  if (!buffer) {
    return kWsFail;
  }
  auto* args = kernel_state()->memory()->TranslateVirtual<uint8_t*>(buffer);
  const uint32_t out = xe::load_and_swap<uint32_t>(args + 16);
  XELOGI("Basically360 web: web service size, url {}",
         GuestString(xe::load_and_swap<uint32_t>(args + 0)));
  if (out) {
    xe::store_and_swap<uint32_t>(
        kernel_state()->memory()->TranslateVirtual(out), 0x1000);
  }
  return kWsOk;
}

// Builds and answers a web service request: its address from the url
// template and the request descriptor's params, then the web folder.
Handle WebServiceRequest(const std::string& url, const std::string& method,
                         uint32_t params_ptr, uint32_t params_size,
                         const std::string& req_desc) {
  auto* memory = kernel_state()->memory();
  const uint8_t* params =
      params_ptr ? memory->TranslateVirtual<const uint8_t*>(params_ptr)
                 : nullptr;
  const auto fields = ParseDescriptor(req_desc);
  std::string built;
  bool ok = true;
  size_t at = 0;
  while (at < url.size()) {
    const size_t a = url.find('{', at);
    if (a == std::string::npos) {
      built += url.substr(at);
      break;
    }
    built += url.substr(at, a - at);
    const size_t b = url.find('}', a);
    if (b == std::string::npos) {
      built += url.substr(a);
      break;
    }
    const std::string name = url.substr(a + 1, b - a - 1);
    std::optional<std::string> v;
    if (name.rfind("LiveHive:", 0) == 0) {
      v = B360LiveHive(name.substr(9));
    } else if (params) {
      for (const auto& f : fields) {
        if (f.name == name) {
          v = FieldValue(f, params, params_size);
        }
      }
    }
    if (!v) {
      XELOGW("Basically360 web: web service url {} - no value for {{{}}}", url,
             name);
      ok = false;
    } else {
      built += *v;
    }
    at = b + 1;
  }
  std::string query, headers;
  if (params) {
    for (const auto& f : fields) {
      auto v = FieldValue(f, params, params_size);
      if (!v) {
        continue;
      }
      if (f.loc == "qs") {
        query += (query.empty() ? "?" : "&") + f.name + "=" + UrlEncode(*v);
      } else if (f.loc == "hdr") {
        headers += f.name + ": " + *v + " | ";
      }
    }
  }
  Handle r;
  r.kind = Kind::kRequest;
  r.verb = method.empty() ? "GET" : method;
  std::string full = built + query;
  const size_t scheme = full.find("://");
  if (scheme != std::string::npos) {
    const size_t slash = full.find('/', scheme + 3);
    r.host = full.substr(scheme + 3, slash == std::string::npos
                                         ? std::string::npos
                                         : slash - scheme - 3);
    r.object = slash == std::string::npos ? "/" : full.substr(slash);
  }
  r.request_headers = headers;
  if (ok && Lower(r.host) == kHost && r.object.rfind("/lists/", 0) == 0) {
    // (the list service: answered by WebServiceCall from the saved lists)
  } else if (ok && Lower(r.host) == kHost) {
    Serve(r);
  } else {
    r.status = 404;
    XELOGI(
        "Basically360 web: web service {} {} - not answered (only "
        "http://{}/...)",
        r.verb, full, kHost);
  }
  return r;
}

uint32_t WebServiceStart(uint32_t buffer, uint32_t length) {
  if (!buffer || length < 0x38) {
    return kWsFail;
  }
  auto* memory = kernel_state()->memory();
  auto* args = memory->TranslateVirtual<uint8_t*>(buffer);
  auto arg = [args](uint32_t o) {
    return xe::load_and_swap<uint32_t>(args + o);
  };
  const std::string resp_desc = GuestString(arg(0x2C), 0x2000);
  Handle r = WebServiceRequest(GuestString(arg(0x04), 0x800),
                               GuestString(arg(0x08), 16), arg(0x18), arg(0x1C),
                               GuestString(arg(0x20), 0x2000));
  r.ws_stream = resp_desc.find("t:stream") != std::string::npos;
  if (!r.ws_stream && r.status == 200) {
    // (0x5806A is the call whose answer is read into the caller's layout)
    XELOGW(
        "Basically360 web: web service {}{} wants its answer as {} - not "
        "done",
        r.host, r.object, resp_desc.substr(0, 120));
    r.status = 503;
  }
  const uint32_t handle_out = arg(0x34);
  uint32_t id;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    id = NewHandle(std::move(r));
  }
  if (handle_out) {
    xe::store_and_swap<uint32_t>(memory->TranslateVirtual(handle_out), id);
  }
  return kWsOk;
}

// 0x5806A: the same call with the answer read into the caller's own layout
// (Lua's Xbox.WebService.CallWebService, EDSHelper.lua's field and rating
// tokens; the search app's Bing suggestions): {user, url template, method,
// buffer, buffer size, flags, params, params size, request desc, &HTTP status,
// response, response size, response desc, relying party}. The response
// descriptor maps the answer's XML onto the response block:
//   body{t:item,offset:0,size:N,loc:body}[?{t:item,...,loc:dom}[
//     Fields{t:str,offset:0,size:1024,loc:dom,max:1024}]]
// "?" is the document's root element, a name is a child element (a/b: a
// path), and an item with max/itemsize/countoffset/countsize is a list of
// up to max such elements, its count at countoffset.
namespace {

struct XmlNode {
  std::string name, text;
  std::vector<XmlNode> children;
};

// A small XML reader: elements, text, entities; no DTDs.
bool ParseXml(const std::string& xml, XmlNode* root) {
  std::vector<XmlNode*> stack;
  XmlNode doc;
  stack.push_back(&doc);
  size_t at = 0;
  auto unescape = [](std::string t) {
    static const std::pair<const char*, const char*> entities[] = {
        {"&lt;", "<"},   {"&gt;", ">"},  {"&quot;", "\""},
        {"&apos;", "'"}, {"&#39;", "'"}, {"&amp;", "&"}};
    for (const auto& e : entities) {
      size_t p = 0;
      while ((p = t.find(e.first, p)) != std::string::npos) {
        t.replace(p, std::strlen(e.first), e.second);
        p += std::strlen(e.second);
      }
    }
    return t;
  };
  while (at < xml.size()) {
    const size_t lt = xml.find('<', at);
    const std::string text =
        xml.substr(at, (lt == std::string::npos ? xml.size() : lt) - at);
    if (!text.empty() && stack.size() > 1) {
      stack.back()->text += unescape(text);
    }
    if (lt == std::string::npos) {
      break;
    }
    if (xml.compare(lt, 4, "<!--") == 0) {
      const size_t e = xml.find("-->", lt);
      at = e == std::string::npos ? xml.size() : e + 3;
      continue;
    }
    if (xml.compare(lt, 9, "<![CDATA[") == 0) {
      const size_t e = xml.find("]]>", lt);
      if (stack.size() > 1) {
        stack.back()->text += xml.substr(lt + 9, e - lt - 9);
      }
      at = e == std::string::npos ? xml.size() : e + 3;
      continue;
    }
    const size_t gt = xml.find('>', lt);
    if (gt == std::string::npos) {
      return false;
    }
    std::string tag = xml.substr(lt + 1, gt - lt - 1);
    at = gt + 1;
    if (tag.empty() || tag[0] == '?' || tag[0] == '!') {
      continue;
    }
    if (tag[0] == '/') {
      if (stack.size() > 1) {
        stack.pop_back();
      }
      continue;
    }
    const bool empty = tag.back() == '/';
    if (empty) {
      tag.pop_back();
    }
    std::string name = tag.substr(0, tag.find_first_of(" \t\r\n"));
    const size_t colon = name.find(':');
    if (colon != std::string::npos) {
      name = name.substr(colon + 1);  // (the namespace prefix doesn't matter)
    }
    stack.back()->children.push_back({name, "", {}});
    if (!empty) {
      stack.push_back(&stack.back()->children.back());
    }
  }
  if (doc.children.empty()) {
    return false;
  }
  *root = std::move(doc.children.front());
  return true;
}

struct DescNode {
  std::string name;
  std::map<std::string, std::string> props;
  std::vector<DescNode> children;
  uint32_t Num(const char* key, uint32_t def = 0) const {
    auto it = props.find(key);
    return it == props.end()
               ? def
               : uint32_t(std::strtoul(it->second.c_str(), nullptr, 10));
  }
  std::string Prop(const char* key) const {
    auto it = props.find(key);
    return it == props.end() ? "" : it->second;
  }
};

// name{k:v,...}[child,child] lists.
std::vector<DescNode> ParseDescTree(const std::string& d, size_t& at) {
  std::vector<DescNode> out;
  while (at < d.size() && d[at] != ']') {
    if (d[at] == ',' || d[at] == ' ') {
      at++;
      continue;
    }
    DescNode n;
    const size_t brace = d.find('{', at);
    if (brace == std::string::npos) {
      at = d.size();
      break;
    }
    n.name = d.substr(at, brace - at);
    const size_t close = d.find('}', brace);
    if (close == std::string::npos) {
      at = d.size();
      break;
    }
    const std::string body = d.substr(brace + 1, close - brace - 1);
    size_t s0 = 0;
    while (s0 <= body.size()) {
      size_t comma = body.find(',', s0);
      if (comma == std::string::npos) {
        comma = body.size();
      }
      const std::string kv = body.substr(s0, comma - s0);
      const size_t c = kv.find(':');
      if (c != std::string::npos) {
        n.props[kv.substr(0, c)] = kv.substr(c + 1);
      }
      s0 = comma + 1;
    }
    at = close + 1;
    if (at < d.size() && d[at] == '[') {
      at++;
      n.children = ParseDescTree(d, at);
      if (at < d.size() && d[at] == ']') {
        at++;
      }
    }
    out.push_back(std::move(n));
  }
  return out;
}

// The elements a (path) name reaches from an element.
std::vector<const XmlNode*> Reach(const XmlNode& from,
                                  const std::string& path) {
  std::vector<const XmlNode*> level = {&from};
  size_t start = 0;
  while (start <= path.size()) {
    size_t slash = path.find('/', start);
    if (slash == std::string::npos) {
      slash = path.size();
    }
    const std::string part = path.substr(start, slash - start);
    std::vector<const XmlNode*> next;
    for (const XmlNode* n : level) {
      for (const auto& c : n->children) {
        if (xe::utf8::equal_case(c.name, part)) {
          next.push_back(&c);
        }
      }
    }
    level = std::move(next);
    start = slash + 1;
  }
  return level;
}

void WriteLeaf(const DescNode& d, const XmlNode& e, uint8_t* base,
               uint32_t limit) {
  const uint32_t off = d.Num("offset"), size = d.Num("size");
  if (off >= limit) {
    return;
  }
  const uint32_t room = std::min(size, limit - off);
  uint8_t* p = base + off;
  const std::string type = d.Prop("t");
  std::string text = e.text;
  while (!text.empty() && std::isspace(uint8_t(text.back()))) {
    text.pop_back();
  }
  while (!text.empty() && std::isspace(uint8_t(text.front()))) {
    text.erase(0, 1);
  }
  if (type == "str") {
    if (!room) {
      return;
    }
    const size_t n = std::min<size_t>(text.size(), room - 1);
    std::memcpy(p, text.data(), n);
    p[n] = 0;
  } else if (type == "wstr") {
    const std::u16string w = xe::to_utf16(text);
    const size_t n = std::min<size_t>(w.size(), room / 2 ? room / 2 - 1 : 0);
    for (size_t i = 0; i < n; i++) {
      xe::store_and_swap<uint16_t>(p + i * 2, uint16_t(w[i]));
    }
    if (room >= 2) {
      xe::store_and_swap<uint16_t>(p + n * 2, 0);
    }
  } else if ((type == "uint" || type == "int") && room >= 4) {
    xe::store_and_swap<uint32_t>(
        p, uint32_t(std::strtoll(text.c_str(), nullptr, 10)));
  } else if (type == "bool" && room >= 4) {
    xe::store_and_swap<uint32_t>(p, Lower(text) == "true" || text == "1");
  }
}

void FillItem(const DescNode& d, const XmlNode& e, uint8_t* base,
              uint32_t limit) {
  for (const auto& c : d.children) {
    const bool list = c.props.count("max") && c.props.count("itemsize");
    std::vector<const XmlNode*> found;
    if (c.name == "?") {
      found = {&e};
    } else {
      found = Reach(e, c.name);
    }
    if (c.Prop("t") == "item" && list) {
      const uint32_t max = c.Num("max"), item = c.Num("itemsize");
      const uint32_t off = c.Num("offset");
      const uint32_t n = std::min<uint32_t>(max, uint32_t(found.size()));
      const uint32_t count_at = c.Num("countoffset");
      if (count_at + 4 <= limit) {
        xe::store_and_swap<uint32_t>(base + count_at, n);
      }
      for (uint32_t i = 0; i < n; i++) {
        const uint32_t at = off + i * item;
        if (at >= limit) {
          break;
        }
        FillItem(c, *found[i], base + at, std::min(item, limit - at));
      }
    } else if (c.Prop("t") == "item") {
      if (!found.empty() && c.Num("offset") < limit) {
        FillItem(c, *found[0], base + c.Num("offset"), limit - c.Num("offset"));
      }
    } else if (!found.empty()) {
      WriteLeaf(c, *found[0], base, limit);
    }
  }
}

// A request body's block (body{...,enc:json}[?{...}[...]]) read back into an
// element tree, the way the answer side reads XML into a block.
void ReadItem(const DescNode& d, const uint8_t* base, uint32_t limit,
              XmlNode* out) {
  for (const auto& c : d.children) {
    const uint32_t off = c.Num("offset");
    if (c.name == "?") {
      if (off < limit) {
        ReadItem(c, base + off, limit - off, out);
      }
      continue;
    }
    if (c.Prop("t") == "item" && c.props.count("max") &&
        c.props.count("itemsize")) {
      const uint32_t count_at = c.Num("countoffset");
      if (count_at + 4 > limit) {
        continue;
      }
      const uint32_t n =
          std::min(c.Num("max"), xe::load_and_swap<uint32_t>(base + count_at));
      for (uint32_t i = 0; i < n; i++) {
        const uint32_t at = off + i * c.Num("itemsize");
        if (at >= limit) {
          break;
        }
        XmlNode e{c.name, "", {}};
        ReadItem(c, base + at, std::min(c.Num("itemsize"), limit - at), &e);
        out->children.push_back(std::move(e));
      }
    } else if (c.Prop("t") == "item") {
      if (off < limit) {
        XmlNode e{c.name, "", {}};
        ReadItem(c, base + off, limit - off, &e);
        out->children.push_back(std::move(e));
      }
    } else {
      WsField f;
      f.type = c.Prop("t");
      f.offset = off;
      f.size = c.Num("size");
      if (auto v = FieldValue(f, base, limit)) {
        out->children.push_back({c.name, *v, {}});
      }
    }
  }
}

std::string Escape(const std::string& t) {
  std::string out;
  for (char c : t) {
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

const XmlNode* Child(const XmlNode& n, const char* name) {
  for (const auto& c : n.children) {
    if (xe::utf8::equal_case(c.name, name)) {
      return &c;
    }
  }
  return nullptr;
}

std::string ChildText(const XmlNode& n, const char* name) {
  const XmlNode* c = Child(n, name);
  return c ? c->text : "";
}

// The Xbox LIVE list service (Metro's My Pins: PinService.lua, list
// QUEUE/XBLQueue), kept on the PC in <exe folder>\b360\Lists\<xuid>, one
// file per list. Paths (under {ListServiceUriRoot} = http://b360.live/lists):
//   GET    /users/xuid(X)/lists/T/N[?skipItems&maxItems&filterContentType]
//   GET    .../metadata
//   POST   .../N[?insertIndex]   body Items[]       add
//   PUT    .../N                 body IndexedItems[] change
//   DELETE .../N?indexes=1,2                         remove
//   POST   .../N/index(I)?insertIndex=J               move
//   DELETE .../N/DeleteList
// Every change answers the list's metadata (ListVersion counts changes).
struct ListPin {
  std::map<std::string, std::string> fields;  // ContentType, ItemId, ...
  std::string added, modified;
};

struct SavedList {
  uint32_t version = 1;
  std::vector<ListPin> items;
};

constexpr uint32_t kListMax = 25;
const char* const kPinFields[] = {"ContentType", "ItemId",   "ProviderId",
                                  "Provider",    "ImageUrl", "Title",
                                  "Locale"};

std::filesystem::path ListFile(const std::string& xuid, const std::string& type,
                               const std::string& name) {
  auto safe = [](std::string v) {
    for (char& c : v) {
      if (!std::isalnum(uint8_t(c)) && c != '-' && c != '_') {
        c = '_';
      }
    }
    return v;
  };
  return xe::filesystem::GetExecutableFolder() / "b360" / "Lists" / safe(xuid) /
         (safe(type) + "." + safe(name) + ".xml");
}

std::string ListMetadataXml(const SavedList& l) {
  return "<ListVersion>" + std::to_string(l.version) +
         "</ListVersion><ListCount>" + std::to_string(l.items.size()) +
         "</ListCount><MaxListSize>" + std::to_string(kListMax) +
         "</MaxListSize><AllowDuplicates>false</AllowDuplicates>"
         "<AccessSetting>OwnerOnly</AccessSetting>";
}

std::string ListItemXml(const ListPin& p, size_t index) {
  std::string item;
  for (const char* f : kPinFields) {
    auto it = p.fields.find(f);
    item += std::string("<") + f + ">" +
            Escape(it == p.fields.end() ? "" : it->second) + "</" + f + ">";
  }
  std::string images;
  auto url = p.fields.find("ImageUrl");
  if (url != p.fields.end() && !url->second.empty()) {
    images = "<Images><Height>" +
             (p.fields.count("ImageHeight") ? p.fields.at("ImageHeight")
                                            : std::string("300")) +
             "</Height><Width>" +
             (p.fields.count("ImageWidth") ? p.fields.at("ImageWidth")
                                           : std::string("300")) +
             "</Width><Url>" + Escape(url->second) +
             "</Url><Purpose>BoxArt</Purpose></Images>";
  }
  return "<ListItems><Index>" + std::to_string(index) + "</Index><DateAdded>" +
         p.added + "</DateAdded><DateModified>" + p.modified +
         "</DateModified><HydrationResult>Success</HydrationResult>"
         "<HydratedItem>" +
         images + "</HydratedItem><Item>" + item + "</Item></ListItems>";
}

SavedList LoadList(const std::filesystem::path& file) {
  SavedList l;
  std::ifstream in(file, std::ios::binary);
  if (!in) {
    return l;
  }
  std::string text((std::istreambuf_iterator<char>(in)),
                   std::istreambuf_iterator<char>());
  XmlNode root;
  if (!ParseXml(text, &root)) {
    return l;
  }
  if (const XmlNode* m = Child(root, "ListMetadata")) {
    l.version = std::max<uint32_t>(
        1, uint32_t(std::strtoul(ChildText(*m, "ListVersion").c_str(), nullptr,
                                 10)));
  }
  for (const auto& c : root.children) {
    if (!xe::utf8::equal_case(c.name, "ListItems")) {
      continue;
    }
    ListPin p;
    p.added = ChildText(c, "DateAdded");
    p.modified = ChildText(c, "DateModified");
    if (const XmlNode* item = Child(c, "Item")) {
      for (const auto& f : item->children) {
        p.fields[f.name] = f.text;
      }
    }
    if (const XmlNode* h = Child(c, "HydratedItem")) {
      if (const XmlNode* im = Child(*h, "Images")) {
        p.fields["ImageWidth"] = ChildText(*im, "Width");
        p.fields["ImageHeight"] = ChildText(*im, "Height");
      }
    }
    l.items.push_back(std::move(p));
  }
  return l;
}

std::string ListXml(const SavedList& l, size_t skip, size_t max,
                    const std::string& content_type) {
  std::string out =
      "<ListResponse><ListMetadata>" + ListMetadataXml(l) + "</ListMetadata>";
  size_t shown = 0;
  for (size_t i = 0; i < l.items.size() && shown < max; i++) {
    if (!content_type.empty()) {
      auto it = l.items[i].fields.find("ContentType");
      if (it == l.items[i].fields.end() ||
          !xe::utf8::equal_case(it->second, content_type)) {
        continue;
      }
    }
    if (skip) {
      skip--;
      continue;
    }
    out += ListItemXml(l.items[i], i);
    shown++;
  }
  return out + "</ListResponse>";
}

void SaveList(const std::filesystem::path& file, const SavedList& l) {
  std::error_code ec;
  std::filesystem::create_directories(file.parent_path(), ec);
  std::ofstream out(file, std::ios::binary | std::ios::trunc);
  out << ListXml(l, 0, SIZE_MAX, "");
}

std::string NowIso() {
  const std::time_t t = std::time(nullptr);
  std::tm tm{};
#ifdef _WIN32
  gmtime_s(&tm, &t);
#else
  gmtime_r(&t, &tm);
#endif
  char buf[32];
  std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm);
  return buf;
}

// Answers a list service request (r.object under /lists/) into r.
void ServeList(Handle& r, const std::string& req_desc, const uint8_t* params,
               uint32_t params_size) {
  std::string path = r.object, query;
  if (size_t q = path.find('?'); q != std::string::npos) {
    query = path.substr(q);
    path.resize(q);
  }
  path = UrlDecode(path);
  auto qp = QueryParams(query);
  auto param = [&qp](const char* name) {
    auto it = qp.find(Lower(name));
    return it == qp.end() ? std::string() : it->second;
  };
  // /lists/users/xuid(X)/lists/T/N[/metadata|/index(I)|/DeleteList]
  std::vector<std::string> parts;
  for (size_t at = 0; at <= path.size();) {
    size_t slash = path.find('/', at);
    if (slash == std::string::npos) {
      slash = path.size();
    }
    if (slash > at) {
      parts.push_back(path.substr(at, slash - at));
    }
    at = slash + 1;
  }
  if (parts.size() < 6 || parts[1] != "users" ||
      parts[2].rfind("xuid(", 0) != 0 || parts[3] != "lists") {
    r.status = 404;
    return;
  }
  const std::string xuid = parts[2].substr(5, parts[2].size() - 6);
  const std::string type = parts[4], name = parts[5];
  const std::string extra = parts.size() > 6 ? parts[6] : "";
  const auto file = ListFile(xuid, type, name);
  SavedList l = LoadList(file);
  // The request body's items, if it has one.
  XmlNode body{"body", "", {}};
  if (params) {
    size_t at = 0;
    for (const auto& n : ParseDescTree(req_desc, at)) {
      if (n.Prop("loc") == "body" && n.Num("offset") < params_size) {
        ReadItem(n, params + n.Num("offset"), params_size - n.Num("offset"),
                 &body);
      }
    }
  }
  auto pin_from = [](const XmlNode& item) {
    ListPin p;
    for (const char* f : kPinFields) {
      p.fields[f] = ChildText(item, f);
    }
    p.added = p.modified = NowIso();
    return p;
  };
  bool changed = false;
  std::string answer;
  const std::string& verb = r.verb;
  if (verb == "GET" && extra == "metadata") {
    answer = "<ListMetadata>" + ListMetadataXml(l) + "</ListMetadata>";
  } else if (verb == "GET" && extra.empty()) {
    const size_t skip = std::strtoul(param("skipItems").c_str(), nullptr, 10);
    std::string max_s = param("maxItems");
    const size_t max =
        max_s.empty() ? kListMax : std::strtoul(max_s.c_str(), nullptr, 10);
    answer = ListXml(l, skip, max, param("filterContentType"));
  } else if (verb == "POST" && extra.empty()) {
    std::string at_s = param("insertIndex");
    size_t at = at_s.empty() ? 0 : std::strtoul(at_s.c_str(), nullptr, 10);
    for (const auto& c : body.children) {
      if (!xe::utf8::equal_case(c.name, "Items")) {
        continue;
      }
      ListPin p = pin_from(c);
      // (no duplicates: an item already there moves instead)
      for (size_t i = 0; i < l.items.size(); i++) {
        if (xe::utf8::equal_case(l.items[i].fields["ItemId"],
                                 p.fields["ItemId"])) {
          p.added = l.items[i].added;
          l.items.erase(l.items.begin() + i);
          break;
        }
      }
      at = std::min(at, l.items.size());
      l.items.insert(l.items.begin() + at, std::move(p));
      at++;
    }
    if (l.items.size() > kListMax) {
      l.items.resize(kListMax);
    }
    changed = true;
  } else if (verb == "PUT" && extra.empty()) {
    for (const auto& c : body.children) {
      if (!xe::utf8::equal_case(c.name, "IndexedItems")) {
        continue;
      }
      const size_t i = std::strtoul(ChildText(c, "Index").c_str(), nullptr, 10);
      const XmlNode* item = Child(c, "Item");
      if (item && i < l.items.size()) {
        ListPin p = pin_from(*item);
        p.added = l.items[i].added;
        l.items[i] = std::move(p);
      }
    }
    changed = true;
  } else if (verb == "DELETE" && extra.empty()) {
    std::vector<size_t> gone;
    for (const auto& v : ListParam(param("indexes"))) {
      gone.push_back(std::strtoul(v.c_str(), nullptr, 10));
    }
    std::sort(gone.rbegin(), gone.rend());
    for (size_t i : gone) {
      if (i < l.items.size()) {
        l.items.erase(l.items.begin() + i);
      }
    }
    changed = true;
  } else if (verb == "POST" && extra.rfind("index(", 0) == 0) {
    const size_t from = std::strtoul(extra.c_str() + 6, nullptr, 10);
    const size_t to = std::strtoul(param("insertIndex").c_str(), nullptr, 10);
    if (from < l.items.size()) {
      ListPin p = std::move(l.items[from]);
      l.items.erase(l.items.begin() + from);
      l.items.insert(l.items.begin() + std::min(to, l.items.size()),
                     std::move(p));
    }
    changed = true;
  } else if (verb == "DELETE" && extra == "DeleteList") {
    l.items.clear();
    changed = true;
  } else {
    r.status = 404;
    XELOGI("Basically360 web: list service {} {} - not known", verb, path);
    return;
  }
  if (changed) {
    l.version++;
    SaveList(file, l);
    answer = "<ListMetadata>" + ListMetadataXml(l) + "</ListMetadata>";
  }
  XELOGI("Basically360 web: list service {} {}/{}{} - {} items", verb, type,
         name, extra.empty() ? "" : "/" + extra, l.items.size());
  r.status = 200;
  r.content_type = "text/xml";
  r.body.assign(answer.begin(), answer.end());
}

}  // namespace

uint32_t WebServiceCall(uint32_t buffer, uint32_t length) {
  if (!buffer || length < 0x38) {
    return kWsFail;
  }
  auto* memory = kernel_state()->memory();
  auto* args = memory->TranslateVirtual<uint8_t*>(buffer);
  auto arg = [args](uint32_t o) {
    return xe::load_and_swap<uint32_t>(args + o);
  };
  const std::string resp_desc = GuestString(arg(0x30), 0x4000);
  const std::string req_desc = GuestString(arg(0x20), 0x4000);
  Handle r = WebServiceRequest(GuestString(arg(0x04), 0x800),
                               GuestString(arg(0x08), 16), arg(0x18), arg(0x1C),
                               req_desc);
  if (Lower(r.host) == kHost && r.object.rfind("/lists/", 0) == 0 &&
      !r.status) {
    ServeList(r, req_desc,
              arg(0x18) ? memory->TranslateVirtual<const uint8_t*>(arg(0x18))
                        : nullptr,
              arg(0x1C));
  }
  const uint32_t out = arg(0x28), out_size = arg(0x2C);
  bool filled = false;
  if (r.status == 200 && out && out_size) {
    XmlNode root;
    size_t at = 0;
    auto tree = ParseDescTree(resp_desc, at);
    if (ParseXml(std::string(r.body.begin(), r.body.end()), &root) &&
        !tree.empty()) {
      uint8_t* p = memory->TranslateVirtual<uint8_t*>(out);
      std::memset(p, 0, out_size);
      // body{...}[?{...}[...]]: the root element fills the response block.
      FillItem(tree[0], root, p + tree[0].Num("offset"),
               out_size - std::min(out_size, tree[0].Num("offset")));
      filled = true;
    }
  }
  XELOGI("Basically360 web: web service call {}{} -> {}{}", r.host, r.object,
         r.status, filled ? " (read into the caller's layout)" : "");
  // +0x24: where the answer's HTTP status goes (the search app takes < 300
  // as an answer; Dash.Search.xex 0x9AD694C4).
  const uint32_t status_out = arg(0x24);
  const uint32_t status = r.status;
  if (status_out) {
    xe::store_and_swap<uint32_t>(memory->TranslateVirtual(status_out), status);
  }
  return status == 200 && filled ? kWsOk : kWsFail;
}

uint32_t WebServiceResponse(uint32_t buffer, uint32_t length) {
  if (!buffer || length < 16) {
    return kWsFail;
  }
  auto* memory = kernel_state()->memory();
  auto* args = memory->TranslateVirtual<uint8_t*>(buffer);
  const uint32_t id = xe::load_and_swap<uint32_t>(args + 0);
  const uint32_t status_ptr = xe::load_and_swap<uint32_t>(args + 4);
  const uint32_t out = xe::load_and_swap<uint32_t>(args + 8);
  const uint32_t out_size = xe::load_and_swap<uint32_t>(args + 12);
  std::lock_guard<std::mutex> lock(mutex_);
  Handle* r = Find(id);
  if (!r) {
    return kWsFail;
  }
  if (status_ptr) {
    xe::store_and_swap<uint32_t>(memory->TranslateVirtual(status_ptr),
                                 r->status);
  }
  if (out && out_size >= 4 && r->ws_stream) {
    xe::store_and_swap<uint32_t>(memory->TranslateVirtual(out),
                                 uint32_t(r->body.size()));
  }
  return kWsOk;
}

uint32_t WebServiceRead(uint32_t buffer, uint32_t length) {
  if (!buffer || length < 12) {
    return kWsFail;
  }
  auto* memory = kernel_state()->memory();
  auto* args = memory->TranslateVirtual<uint8_t*>(buffer);
  const uint32_t id = xe::load_and_swap<uint32_t>(args + 0);
  const uint32_t out = xe::load_and_swap<uint32_t>(args + 4);
  const uint32_t size = xe::load_and_swap<uint32_t>(args + 8);
  std::lock_guard<std::mutex> lock(mutex_);
  Handle* r = Find(id);
  if (!r || !out) {
    return kWsFail;
  }
  const size_t n = std::min<size_t>(size, r->body.size() - r->read_pos);
  std::memcpy(memory->TranslateVirtual(out), r->body.data() + r->read_pos, n);
  r->read_pos += n;
  return kWsOk;
}

uint32_t WebServiceClose(uint32_t buffer, uint32_t length) {
  if (!buffer || length < 4) {
    return kWsFail;
  }
  const uint32_t id = xe::load_and_swap<uint32_t>(
      kernel_state()->memory()->TranslateVirtual<uint8_t*>(buffer));
  std::lock_guard<std::mutex> lock(mutex_);
  handles_.erase(id);
  return kWsOk;
}

}  // namespace b360web
}  // namespace xam
}  // namespace kernel
}  // namespace xe

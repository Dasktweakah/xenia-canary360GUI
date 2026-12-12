/**
 ******************************************************************************
 * Basically360: a pretend Xbox LIVE web host for the 360 dashboard.          *
 * See b360_live_web.h.                                                       *
 ******************************************************************************
 */

#include "xenia/kernel/xam/b360_live_web.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "xenia/base/cvar.h"
#include "xenia/base/logging.h"
#include "xenia/base/string_util.h"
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
// new ids are added at the end.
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
  body->assign(out.begin(), out.end());
  XELOGI(
      "Basically360 web: dashhome.xml made from the dashboard's own page "
      "and {}",
      xe::path_to_utf8(channels));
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
bool DashHomepageFile(const std::string& name, std::vector<uint8_t>* body) {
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
  body->assign(text.begin(), text.end());
  XELOGI("Basically360 web: {} is the dashboard's own built-in {} ({})", name,
         want, section);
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

// Fills in a request's response from the web folder.
void Serve(Handle& r) {
  std::string path = r.object;
  size_t q = path.find_first_of("?#");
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

// Only the dashboard: games keep the old behaviour (see xam_net.cc).
bool Enabled() {
  return cvars::b360_local_live && kernel_state()->title_id() == kDashboardID;
}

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
         !BuiltInFile(h.host, "", nullptr));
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

bool OpenRequest(uint32_t connect, const std::string& verb,
                 const std::string& object, uint32_t flags, uint32_t* result) {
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

}  // namespace b360web
}  // namespace xam
}  // namespace kernel
}  // namespace xe

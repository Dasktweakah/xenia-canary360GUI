/**
 ******************************************************************************
 * Basically360: Xbox LIVE title storage for the old (Blades) dashboards.     *
 ******************************************************************************
 */

#include "xenia/kernel/xam/b360_title_storage.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <string>
#include <vector>

#include "xenia/base/byte_order.h"
#include "xenia/base/clock.h"
#include "xenia/base/filesystem.h"
#include "xenia/base/logging.h"
#include "xenia/base/string.h"
#include "xenia/base/utf8.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/util/shim_utils.h"
#include "xenia/kernel/xam/b360_dash_switch.h"
#include "xenia/kernel/xam/b360_live_web.h"
#include "xenia/memory.h"
#include "xenia/vfs/devices/host_path_device.h"
#include "xenia/xbox.h"

namespace xe {
namespace kernel {
namespace xam {
namespace b360storage {

namespace {

// The packed call's function ids (the XDK client's own numbering; Blades
// 6770 maps them to XLiveBase service 0xA through its table at 0x921A2038).
constexpr uint32_t kFunctionDownloadToMemory = 0xE11;
constexpr uint32_t kFunctionEnumerate = 0xE14;

// The packed call block (what the I/O request's first word points at).
constexpr uint32_t kBlockFunction = 0x00;
constexpr uint32_t kBlockArgs = 0x18;      // the packed arguments
constexpr uint32_t kBlockArgsSize = 0x1C;  // their size in bytes
constexpr uint32_t kBlockResults = 0x2C;   // the caller's results buffer
constexpr uint32_t kBlockResultsSize = 0x30;

// XSTORAGE_FILE_INFO as the client reads it (byte packed): size at +0x1D,
// ftLastModified (which it keeps as the cached copy's version) at +0x2D.
constexpr uint32_t kFileInfoSize = 0x41;
// XSTORAGE_ENUMERATE_RESULTS {dwTotalNumItems, dwNumItemsReturned, pItems}.
constexpr uint32_t kEnumerateHeaderSize = 0x0C;
// XSTORAGE_DOWNLOAD_TO_MEMORY_RESULTS {dwBytesTotal, xuidOwner, ftCreated}.
constexpr uint32_t kDownloadResultsSize = 0x14;

std::string Lower(std::string s) {
  std::transform(s.begin(), s.end(), s.begin(),
                 [](unsigned char c) { return char(std::tolower(c)); });
  return s;
}

struct Call {
  uint32_t function = 0;
  uint32_t results = 0;
  uint32_t results_size = 0;
  std::u16string path;           // as the dashboard wrote it
  std::vector<uint32_t> values;  // the packed words after the path
};

// The packed arguments are big-endian words (the user index, ...) with the
// storage path among them as {be u32 length in characters, counting the
// terminator}{UTF-16BE characters} (enumerate: user, path, starting index,
// count, ...; download: user, path, the buffer's size and address, ...).
bool ReadCall(Memory* memory, uint32_t block, Call* call) {
  auto b = memory->TranslateVirtual<const uint8_t*>(block);
  call->function = xe::load_and_swap<uint32_t>(b + kBlockFunction);
  const uint32_t args = xe::load_and_swap<uint32_t>(b + kBlockArgs);
  const uint32_t args_size = xe::load_and_swap<uint32_t>(b + kBlockArgsSize);
  call->results = xe::load_and_swap<uint32_t>(b + kBlockResults);
  call->results_size = xe::load_and_swap<uint32_t>(b + kBlockResultsSize);
  if (!args || args_size < 8 || args_size > 0x8000) {
    return false;
  }
  auto a = memory->TranslateVirtual<const uint8_t*>(args);
  // The path comes after the words for the arguments before it (the user
  // index): find its {length}{"//"...}.
  uint32_t start = 0;
  uint32_t chars = 0;
  for (uint32_t o = 0; o + 8 <= args_size && o <= 0x10; o += 4) {
    const uint32_t n = xe::load_and_swap<uint32_t>(a + o);
    if (n >= 2 && o + 4 + n * 2 <= args_size &&
        xe::load_and_swap<uint16_t>(a + o + 4) == u'/' &&
        xe::load_and_swap<uint16_t>(a + o + 6) == u'/') {
      start = o;
      chars = n;
      break;
    }
  }
  if (!chars) {
    return false;
  }
  for (uint32_t o = 0; o < start; o += 4) {
    call->values.push_back(xe::load_and_swap<uint32_t>(a + o));
  }
  for (uint32_t i = 0; i < chars; ++i) {
    const char16_t c = xe::load_and_swap<uint16_t>(a + start + 4 + i * 2);
    if (!c) {
      break;
    }
    call->path.push_back(c);
  }
  for (uint32_t o = start + 4 + chars * 2; o + 4 <= args_size; o += 4) {
    call->values.push_back(xe::load_and_swap<uint32_t>(a + o));
  }
  return true;
}

// //title/t:<hex title id>/<name> -> the file under the web folder, or an
// empty path. A name the folder doesn't have is also tried without the
// release suffix the dashboard adds (livepackspring08.xex / livepackbeta.xex
// -> livepack.xex), so a pack can be dropped in under its own name.
std::filesystem::path FindIn(const std::filesystem::path& folder,
                             const std::vector<std::string>& names);
bool IsBuildName(const std::string& n);

std::filesystem::path FindFile(const std::string& path) {
  const std::string lower = Lower(path);
  const std::string prefix = "//title/t:";
  if (lower.compare(0, prefix.size(), prefix) != 0) {
    return {};
  }
  const size_t slash = lower.find('/', prefix.size());
  if (slash == std::string::npos || slash + 1 >= lower.size()) {
    return {};
  }
  const std::string title = lower.substr(prefix.size(), slash - prefix.size());
  const std::string name = lower.substr(slash + 1);
  if (title.empty() || title.size() > 8 ||
      title.find_first_not_of("0123456789abcdef") != std::string::npos ||
      name.find('/') != std::string::npos ||
      name.find('\\') != std::string::npos ||
      name.find("..") != std::string::npos) {
    return {};
  }
  const std::string title8 = std::string(8 - title.size(), '0') + title;
  const auto folder = b360web::WebRoot() / "storage" / "title" / title8;

  std::vector<std::string> names = {name};
  const size_t dot = name.rfind('.');
  if (dot != std::string::npos) {
    const std::string stem = name.substr(0, dot);
    const std::string ext = name.substr(dot);
    for (const char* suffix : {"spring08", "beta"}) {
      const size_t n = std::strlen(suffix);
      if (stem.size() > n && stem.compare(stem.size() - n, n, suffix) == 0) {
        names.push_back(stem.substr(0, stem.size() - n) + ext);
      }
    }
  }
  std::error_code ec;
  if (!std::filesystem::is_directory(folder, ec)) {
    return {};
  }
  // A subfolder named by a dashboard build holds files for the dashboards up
  // to that build (older Blades read an older layout of the same file names):
  // the smallest such build at or above the running dashboard's wins, else
  // the title folder itself.
  std::vector<std::filesystem::path> folders;
  const uint32_t build = b360::DashBuild();
  uint32_t best = 0;
  if (build) {
    for (const auto& entry : std::filesystem::directory_iterator(folder, ec)) {
      if (!entry.is_directory(ec)) {
        continue;
      }
      const std::string n = xe::path_to_utf8(entry.path().filename());
      if (!IsBuildName(n)) {
        continue;
      }
      const uint32_t v = uint32_t(std::stoul(n));
      if (v >= build && DashFamily(v) == DashFamily(build) &&
          (!best || v < best)) {
        best = v;
      }
    }
  }
  if (best) {
    folders.push_back(folder / std::to_string(best));
  }
  folders.push_back(folder);
  for (const auto& dir : folders) {
    if (auto found = FindIn(dir, names); !found.empty()) {
      return found;
    }
  }
  return {};
}

std::filesystem::path FindIn(const std::filesystem::path& folder,
                             const std::vector<std::string>& names) {
  std::error_code ec;
  for (const auto& want : names) {
    for (const auto& entry : std::filesystem::directory_iterator(folder, ec)) {
      if (entry.is_regular_file(ec) &&
          Lower(xe::path_to_utf8(entry.path().filename())) == want) {
        return entry.path();
      }
    }
  }
  return {};
}

uint64_t WriteTime(const std::filesystem::path& file) {
  auto info = xe::filesystem::GetInfo(file);
  // Any fixed value works when the time can't be read: the dashboard only
  // compares it with the one it kept for its cached copy.
  return info ? info->write_timestamp : 0x01C8A00000000000ull;
}

bool IsBuildName(const std::string& n) {
  return !n.empty() && n.size() <= 5 &&
         n.find_first_not_of("0123456789") == std::string::npos;
}

// True when the file sits in a build subfolder, or beside one.
bool HasBuildFolders(const std::filesystem::path& file) {
  auto folder = file.parent_path();
  if (IsBuildName(xe::path_to_utf8(folder.filename()))) {
    return true;
  }
  std::error_code ec;
  for (const auto& entry : std::filesystem::directory_iterator(folder, ec)) {
    if (entry.is_directory(ec) &&
        IsBuildName(xe::path_to_utf8(entry.path().filename()))) {
      return true;
    }
  }
  return false;
}

uint32_t Enumerate(Memory* memory, const Call& call, const std::string& path) {
  if (!call.results || call.results_size < kEnumerateHeaderSize) {
    return X_E_INVALIDARG;
  }
  auto out = memory->TranslateVirtual<uint8_t*>(call.results);
  std::memset(out, 0, call.results_size);
  const auto file = FindFile(path);
  std::error_code ec;
  const uint64_t size = file.empty() ? 0 : std::filesystem::file_size(file, ec);
  const uint32_t cch = uint32_t(call.path.size() + 1);
  if (file.empty() || ec || size == 0 || size > 0x7FFFFFFF ||
      kEnumerateHeaderSize + kFileInfoSize + cch * 2 > call.results_size) {
    XELOGI("Basically360: Xbox LIVE storage: {} - not in {}", path,
           xe::path_to_utf8(b360web::WebRoot() / "storage"));
    return X_E_SUCCESS;  // no files: {0, 0, NULL}
  }
  const uint32_t item = call.results + kEnumerateHeaderSize;
  const uint32_t name = item + kFileInfoSize;
  xe::store_and_swap<uint32_t>(out + 0x00, 1);
  xe::store_and_swap<uint32_t>(out + 0x04, 1);
  xe::store_and_swap<uint32_t>(out + 0x08, item);
  auto i = out + kEnumerateHeaderSize;
  uint32_t title_id = 0;
  {
    const std::string lower = Lower(path);
    title_id = uint32_t(std::strtoul(lower.c_str() + 10, nullptr, 16));
  }
  // The dashboard keeps its cached copy (Marketplace.dat) unless the file
  // offered is newer. When dashboards of one title get different files
  // (build subfolders), offer the current time so switching dashboards
  // always fetches the right one instead of keeping the other group's copy.
  const uint64_t time = HasBuildFolders(file) ? xe::Clock::QueryHostSystemTime()
                                              : WriteTime(file);
  xe::store_and_swap<uint32_t>(i + 0x00, title_id);  // dwTitleID
  xe::store_and_swap<uint32_t>(i + 0x04, 1);         // dwTitleVersion
  // +0x08 qwOwnerPUID, +0x10 bCountryID, +0x11 qwReserved,
  // +0x19 dwContentType: 0
  xe::store_and_swap<uint32_t>(i + 0x1D, uint32_t(size));  // dwStorageSize
  xe::store_and_swap<uint32_t>(i + 0x21, uint32_t(size));  // dwInstalledSize
  xe::store_and_swap<uint64_t>(i + 0x25, time);            // ftCreated
  xe::store_and_swap<uint64_t>(i + 0x2D, time);            // ftLastModified
  xe::store_and_swap<uint16_t>(i + 0x35, 0);               // wAttributesSize
  xe::store_and_swap<uint16_t>(i + 0x37, uint16_t(cch));   // cchPathName
  xe::store_and_swap<uint32_t>(i + 0x39, name);            // pwszPathName
  xe::store_and_swap<uint32_t>(i + 0x3D, 0);               // pbAttributes
  auto n = out + kEnumerateHeaderSize + kFileInfoSize;
  for (size_t c = 0; c < call.path.size(); ++c) {
    xe::store_and_swap<uint16_t>(n + c * 2, uint16_t(call.path[c]));
  }
  XELOGI("Basically360: Xbox LIVE storage: {} -> {} ({} bytes)", path,
         xe::path_to_utf8(file), size);
  return X_E_SUCCESS;
}

uint32_t Download(Memory* memory, const Call& call, const std::string& path) {
  const auto file = FindFile(path);
  std::error_code ec;
  const uint64_t size = file.empty() ? 0 : std::filesystem::file_size(file, ec);
  if (file.empty() || ec || size == 0 || size > 0x7FFFFFFF) {
    XELOGI("Basically360: Xbox LIVE storage download: {} - not found", path);
    return X_E_FAIL;
  }
  // The buffer: its size is the one the lookup gave (the file's), followed
  // by its address. Find that pair rather than count on the word order.
  uint32_t buffer = 0;
  uint32_t buffer_size = 0;
  for (size_t v = 0; v + 1 < call.values.size(); ++v) {
    const uint32_t s = call.values[v];
    const uint32_t a = call.values[v + 1];
    if (s && s <= 0x7FFFFFFF && a >= 0x00010000 && memory->LookupHeap(a) &&
        memory->LookupHeap(a + s - 1) == memory->LookupHeap(a)) {
      buffer_size = s;
      buffer = a;
      break;
    }
  }
  if (!buffer) {
    std::string words;
    for (uint32_t v : call.values) {
      words += fmt::format(" {:08X}", v);
    }
    XELOGE("Basically360: Xbox LIVE storage download: {}: no buffer in{}", path,
           words);
    return X_E_INVALIDARG;
  }
  std::ifstream in(file, std::ios::binary);
  std::vector<char> data(size_t(size), 0);
  if (!in.read(data.data(), std::streamsize(size))) {
    XELOGE("Basically360: Xbox LIVE storage download: can't read {}",
           xe::path_to_utf8(file));
    return X_E_FAIL;
  }
  const uint32_t copied = std::min<uint32_t>(buffer_size, uint32_t(size));
  std::memcpy(memory->TranslateVirtual(buffer), data.data(), copied);
  if (call.results && call.results_size >= kDownloadResultsSize) {
    auto out = memory->TranslateVirtual<uint8_t*>(call.results);
    std::memset(out, 0, kDownloadResultsSize);
    xe::store_and_swap<uint32_t>(out + 0x00, uint32_t(size));   // dwBytesTotal
    xe::store_and_swap<uint64_t>(out + 0x04, 0);                // xuidOwner
    xe::store_and_swap<uint64_t>(out + 0x0C, WriteTime(file));  // ftCreated
  }
  XELOGI(
      "Basically360: Xbox LIVE storage download: {} -> {:08X} ({} of {} "
      "bytes)",
      path, buffer, copied, size);
  return copied == size ? X_E_SUCCESS : X_E_FAIL;
}

}  // namespace

std::optional<uint32_t> HandleRequest(uint32_t message, uint32_t buffer_ptr,
                                      uint32_t buffer_length) {
  if ((message & 0xFFFF0000) != 0x00050000 || buffer_length != 0x28 ||
      !buffer_ptr || !b360web::Enabled()) {
    return std::nullopt;
  }
  auto memory = kernel_state()->memory();
  const uint32_t block =
      xe::load_and_swap<uint32_t>(memory->TranslateVirtual(buffer_ptr));
  if (block < 0x00010000 || !memory->LookupHeap(block)) {
    return std::nullopt;
  }
  const uint32_t function = xe::load_and_swap<uint32_t>(
      memory->TranslateVirtual<const uint8_t*>(block) + kBlockFunction);
  if (function != kFunctionEnumerate && function != kFunctionDownloadToMemory) {
    return std::nullopt;
  }
  Call call;
  if (!ReadCall(memory, block, &call)) {
    return std::nullopt;
  }
  const std::string path = xe::to_utf8(call.path);
  if (function == kFunctionEnumerate) {
    return Enumerate(memory, call, path);
  }
  return Download(memory, call, path);
}

// Blades (up to 6xxx), NXE (7xxx-9xxx), Kinect (11xxx-13xxx), Metro (14xxx+).
uint32_t DashFamily(uint32_t build) {
  return build < 7000 ? 0 : build < 11000 ? 1 : build < 14000 ? 2 : 3;
}

std::string SystemFilePath(const std::string& name, std::string* folder,
                           std::filesystem::path* host_path) {
  const uint32_t build = b360::DashBuild();
  if (!build || name.empty() ||
      name.find_first_of("\\/:") != std::string::npos) {
    return "";
  }
  const auto root = b360web::WebRoot() / "storage" / "system";
  std::error_code ec;
  std::vector<uint32_t> builds;
  for (const auto& entry : std::filesystem::directory_iterator(root, ec)) {
    if (!entry.is_directory(ec)) {
      continue;
    }
    const std::string n = xe::path_to_utf8(entry.path().filename());
    if (n.empty() || n.size() > 6 ||
        n.find_first_not_of("0123456789") != std::string::npos) {
      continue;
    }
    // Only the dashboard's own family's files: their code calls into the
    // dashboard by ordinal, so an NXE livepack crashes a Kinect dashboard.
    const uint32_t b = uint32_t(std::stoul(n));
    if (DashFamily(b) == DashFamily(build)) {
      builds.push_back(b);
    }
  }
  // The nearest at or below first, down to the oldest; when there's none, the
  // nearest above only.
  std::sort(builds.begin(), builds.end());
  const auto above = std::upper_bound(builds.begin(), builds.end(), build);
  std::vector<uint32_t> picks(std::make_reverse_iterator(above), builds.rend());
  if (picks.empty() && above != builds.end()) {
    picks.push_back(*above);
  }
  uint32_t pick = 0;
  std::filesystem::path dir;
  std::string file;
  for (uint32_t b : picks) {
    dir = root / std::to_string(b);
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
      const std::string n = xe::path_to_utf8(entry.path().filename());
      if (entry.is_regular_file(ec) && Lower(n) == Lower(name)) {
        file = n;
        break;
      }
    }
    if (!file.empty()) {
      pick = b;
      break;
    }
  }
  if (file.empty()) {
    return "";
  }
  const std::string device = "\\Device\\B360System" + std::to_string(pick);
  static std::mutex mutex;
  static std::vector<uint32_t> mounted;
  {
    std::lock_guard<std::mutex> lock(mutex);
    if (std::find(mounted.begin(), mounted.end(), pick) == mounted.end()) {
      auto host = std::make_unique<vfs::HostPathDevice>(device, dir, true);
      if (!host->Initialize()) {
        XELOGW("Basically360: can't mount {}", xe::path_to_utf8(dir));
        return "";
      }
      kernel_state()->file_system()->RegisterDevice(std::move(host));
      mounted.push_back(pick);
      XELOGI("Basically360: dashboard {} system files from {} ({})", build,
             xe::path_to_utf8(dir), device);
    }
  }
  if (host_path) {
    *host_path = dir / file;
  }
  if (folder) {
    *folder = device;
  }
  return device + "\\" + file;
}

}  // namespace b360storage
}  // namespace xam
}  // namespace kernel
}  // namespace xe

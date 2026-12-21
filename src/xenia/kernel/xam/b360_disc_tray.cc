/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Basically360: a game in the 360's disc tray for the dashboard.            *
 ******************************************************************************
 */

#include "xenia/kernel/xam/b360_disc_tray.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <vector>

#include "xenia/base/byte_order.h"
#include "xenia/base/cvar.h"
#include "xenia/base/filesystem.h"
#include "xenia/base/logging.h"
#include "xenia/base/string.h"
#include "xenia/base/utf8.h"
#include "xenia/emulator.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/smc.h"
#include "xenia/kernel/util/shim_utils.h"
#include "xenia/kernel/xam/content_manager.h"
#include "xenia/kernel/xam/xcontent/xcontent_package.h"
#include "xenia/vfs/devices/disc_image_device.h"
#include "xenia/vfs/devices/disc_zarchive_device.h"
#include "xenia/vfs/devices/host_path_device.h"
#include "xenia/vfs/devices/host_path_entry.h"
#include "xenia/vfs/file.h"
#include "xenia/vfs/virtual_file_system.h"

DEFINE_path(
    b360_disc, "",
    "Basically360: a game to have in the 360's disc tray, as if its disc "
    "were in the console - the dashboards' \"Play Game\" tile then shows it "
    "(its name, and its NXEArt picture) and starts it. A disc image (.iso), "
    "a game package (Games on Demand / Arcade), a folder holding the disc's "
    "files (default.xex), or a game's folder with its package somewhere "
    "inside (Title ID\\Content type\\package). Empty: no disc.",
    "Storage");

DEFINE_path(
    b360_disc_art, "",
    "Basically360: for a b360_disc whose files have no NXEArt (the "
    "dashboard art a game disc carries; Arcade and Games on Demand packages "
    "never do), a folder holding nxeslot.jpg (the \"Play Game\" tile "
    "picture) and nxebg.jpg (the background). Empty: \"b360\\Disc art\\<Title "
    "ID>\" beside xenia_canary.exe, if it's there.",
    "Storage");

namespace xe {
namespace kernel {
namespace xam {
namespace b360 {

namespace {

constexpr std::string_view kDiscLink = "\\Device\\Cdrom0";
constexpr std::string_view kDiscMount = "\\Device\\B360Disc";

struct DiscState {
  std::mutex mutex;
  bool mounted = false;
  uint32_t title_id = 0;
  // What the next Xenia is given to start the game, and the path inside it.
  std::filesystem::path host_path;
  bool host_is_xex = false;
  // The disc's device (kept: a package's device reads through it).
  std::unique_ptr<ContentPackage> package;
  std::string device_path;
  // XamContentOpenFileInternal roots: name -> (symbolic link, device path).
  struct Root {
    std::string name;
    std::string link;
    std::string device;
    std::unique_ptr<ContentPackage> package;
  };
  std::vector<Root> roots;
  uint32_t next_root = 0;
};

DiscState& State() {
  static DiscState state;
  return state;
}

bool IsPackageOrImage(const std::filesystem::path& path) {
  FILE* file = xe::filesystem::OpenFile(path, "rb");
  if (!file) {
    return false;
  }
  char magic[4] = {};
  const bool read = fread(magic, 1, 4, file) == 4;
  fclose(file);
  if (!read) {
    return false;
  }
  if (!std::memcmp(magic, "LIVE", 4) || !std::memcmp(magic, "CON ", 4) ||
      !std::memcmp(magic, "PIRS", 4)) {
    return true;
  }
  const auto ext = xe::utf8::lower_ascii(xe::path_to_utf8(path.extension()));
  return ext == ".iso" || ext == ".xiso" || ext == ".zar";
}

// A game's folder: its default.xex, or the first package / image inside it
// (Chris's games are "<game>\<Title ID>\<content type>\<package>").
std::filesystem::path FindGameIn(const std::filesystem::path& folder) {
  std::error_code ec;
  if (std::filesystem::is_regular_file(folder / "default.xex", ec)) {
    return folder;
  }
  std::vector<std::filesystem::path> found;
  for (auto it = std::filesystem::recursive_directory_iterator(
           folder, std::filesystem::directory_options::skip_permission_denied,
           ec);
       !ec && it != std::filesystem::recursive_directory_iterator();
       it.increment(ec)) {
    if (it.depth() > 3) {
      it.disable_recursion_pending();
      continue;
    }
    if (it->is_regular_file(ec) && IsPackageOrImage(it->path())) {
      found.push_back(it->path());
    }
  }
  if (found.empty()) {
    return {};
  }
  // Games on Demand (00007000) before Arcade (000D0000) before anything else,
  // so the game itself is picked rather than an add-on.
  auto rank = [](const std::filesystem::path& p) {
    const auto type = xe::path_to_utf8(p.parent_path().filename());
    if (type == "00007000") {
      return 0;
    }
    if (type == "000D0000") {
      return 1;
    }
    return 2;
  };
  std::ranges::sort(found, [&](const auto& a, const auto& b) {
    return rank(a) != rank(b) ? rank(a) < rank(b) : a < b;
  });
  return found.front();
}

// The title ID in default.xex's execution info (XEX2 optional header 40006).
uint32_t ReadTitleId(vfs::Entry* entry) {
  vfs::File* file = nullptr;
  if (!entry || entry->Open(vfs::FileAccess::kFileReadData, &file) || !file) {
    return 0;
  }
  // (The whole header: an Arcade game's can be 12 KB and more.)
  std::vector<uint8_t> header(0x20000);
  size_t read = 0;
  file->ReadSync(std::span<uint8_t>(header.data(), header.size()), 0, &read);
  file->Destroy();
  header.resize(read);
  if (read < 0x18 || std::memcmp(header.data(), "XEX2", 4)) {
    XELOGW("Basically360: the disc's default.xex isn't an XEX2 ({} bytes)",
           read);
    return 0;
  }
  const uint32_t count = xe::load_and_swap<uint32_t>(header.data() + 0x14);
  for (uint32_t i = 0; i < count && 0x18 + i * 8 + 8 <= read; ++i) {
    const uint8_t* h = header.data() + 0x18 + i * 8;
    if (xe::load_and_swap<uint32_t>(h) == 0x00040006) {
      const uint32_t offset = xe::load_and_swap<uint32_t>(h + 4);
      if (offset + 0x10 <= read) {
        return xe::load_and_swap<uint32_t>(header.data() + offset + 0xC);
      }
    }
  }
  XELOGW("Basically360: no title ID in the disc's default.xex");
  return 0;
}

std::filesystem::path ArtFolder(uint32_t title_id) {
  if (!cvars::b360_disc_art.empty()) {
    return cvars::b360_disc_art;
  }
  return xe::filesystem::GetExecutableFolder() / "b360" / "Disc art" /
         fmt::format("{:08X}", title_id);
}

}  // namespace

void PutDiscInTray() {
  if (cvars::b360_disc.empty()) {
    return;
  }
  auto fs = kernel_state()->file_system();
  auto& state = State();
  std::lock_guard<std::mutex> lock(state.mutex);
  if (state.mounted || fs->ResolvePath(std::string(kDiscLink) + "\\")) {
    return;
  }

  std::error_code ec;
  std::filesystem::path source = cvars::b360_disc;
  std::filesystem::path game = source;
  if (std::filesystem::is_directory(source, ec)) {
    game = FindGameIn(source);
    if (game.empty()) {
      XELOGW("Basically360: no game (default.xex, package or disc image) in {}",
             xe::path_to_utf8(source));
      return;
    }
  } else if (!std::filesystem::is_regular_file(source, ec)) {
    XELOGW("Basically360: disc in the tray {} isn't there",
           xe::path_to_utf8(source));
    return;
  }

  std::unique_ptr<vfs::Device> device;
  std::unique_ptr<ContentPackage> package;
  bool host_is_xex = false;
  if (std::filesystem::is_directory(game, ec)) {
    // A disc's files in a folder.
    device = std::make_unique<vfs::HostPathDevice>(kDiscMount, game, true);
    host_is_xex = true;
  } else {
    const auto ext = xe::utf8::lower_ascii(xe::path_to_utf8(game.extension()));
    if (ext == ".zar") {
      device = std::make_unique<vfs::DiscZarchiveDevice>(kDiscMount, game);
    } else if (IsPackageOrImage(game) && ext != ".iso" && ext != ".xiso") {
      package = kernel_state()->content_manager()->OpenPackage(game);
      if (package) {
        device = package->MountPackage();
      }
    } else {
      device = std::make_unique<vfs::DiscImageDevice>(kDiscMount, game);
    }
  }
  if (!device || !device->Initialize()) {
    XELOGW("Basically360: can't read {} as a disc", xe::path_to_utf8(game));
    return;
  }
  // (A package's device path ends in a backslash: "\\Device\\Content\\1\\".)
  std::string device_path(device->mount_path());
  while (device_path.ends_with('\\')) {
    device_path.pop_back();
  }

  vfs::Entry* xex = device->ResolvePath("default.xex");
  if (!xex) {
    XELOGW("Basically360: {} has no default.xex - not put in the tray",
           xe::path_to_utf8(game));
    return;
  }
  const uint32_t title_id = ReadTitleId(xex);
  const bool own_art = device->ResolvePath("NXEArt") != nullptr;

  // The dashboards look for \Device\CdRom0\NXEArt: a folder of art for a game
  // that has none is put there (registered first: the first device whose path
  // fits is the one used).
  if (!own_art) {
    const auto art = ArtFolder(title_id);
    if (std::filesystem::is_directory(art, ec)) {
      auto art_device = std::make_unique<vfs::HostPathDevice>(
          device_path + "\\NXEArt", art, true);
      if (art_device->Initialize() &&
          fs->RegisterDevice(std::move(art_device))) {
        XELOGI("Basically360: the disc's NXEArt comes from {}",
               xe::path_to_utf8(art));
      }
    } else {
      XELOGI("Basically360: no NXEArt for {:08X} (looked in {})", title_id,
             xe::path_to_utf8(art));
    }
  }

  if (!fs->RegisterDevice(std::move(device))) {
    XELOGW("Basically360: can't mount the disc {}", xe::path_to_utf8(game));
    return;
  }
  // (Symbolic links are matched whatever the case: \Device\CdRom0 too.)
  fs->RegisterSymbolicLink(kDiscLink, device_path);

  state.mounted = true;
  state.title_id = title_id;
  state.host_path = host_is_xex ? game / "default.xex" : game;
  state.host_is_xex = host_is_xex;
  state.package = std::move(package);
  state.device_path = device_path;
  kernel_state()->smc()->SetTrayState(X_DVD_TRAY_STATE::CLOSED);
  XELOGI("Basically360: disc in the tray: {} (title {:08X}{})",
         xe::path_to_utf8(game), title_id, own_art ? ", own NXEArt" : "");
}

bool DiscMounted() {
  auto& state = State();
  std::lock_guard<std::mutex> lock(state.mutex);
  return state.mounted;
}

bool DiscInTray() {
  return DiscMounted() &&
         kernel_state()->smc()->GetTrayState() == X_DVD_TRAY_STATE::CLOSED;
}

uint32_t DiscTitleId() {
  auto& state = State();
  std::lock_guard<std::mutex> lock(state.mutex);
  return state.title_id;
}

bool DiscLaunchTarget(std::string_view launch_path, std::string* host_path,
                      std::string* path_inside) {
  if (!DiscInTray()) {
    return false;
  }
  auto& state = State();
  std::lock_guard<std::mutex> lock(state.mutex);
  // \Device\Cdrom0\default.xex (any case), or the disc's own device path.
  std::string inside;
  for (std::string_view prefix :
       {std::string_view(kDiscLink), std::string_view(state.device_path)}) {
    if (launch_path.size() > prefix.size() &&
        xe::utf8::starts_with_case(launch_path, prefix) &&
        launch_path[prefix.size()] == '\\') {
      inside = std::string(launch_path.substr(prefix.size() + 1));
      break;
    }
  }
  if (inside.empty()) {
    return false;
  }
  if (state.host_is_xex) {
    *host_path =
        xe::path_to_utf8(state.host_path.parent_path() / xe::to_path(inside));
    *path_inside = inside;
  } else {
    *host_path = xe::path_to_utf8(state.host_path);
    *path_inside = inside;
  }
  return true;
}

bool DiscTrayPicture(std::string_view path, std::filesystem::path* file,
                     std::vector<uint8_t>* body) {
  // /global/<title ID>/<locale>/discintray.jpg
  const auto parts = xe::utf8::split(path, "/", true);
  if (parts.size() != 4 || !xe::utf8::equal_case(parts[0], "global") ||
      parts[1].size() != 8 ||
      !xe::utf8::equal_case(parts[3], "discintray.jpg")) {
    return false;
  }
  uint32_t title_id = 0;
  for (char c : parts[1]) {
    const int v = std::isxdigit(static_cast<unsigned char>(c))
                      ? (std::isdigit(static_cast<unsigned char>(c))
                             ? c - '0'
                             : (std::tolower(c) - 'a' + 10))
                      : -1;
    if (v < 0) {
      return false;
    }
    title_id = (title_id << 4) | uint32_t(v);
  }
  // (A b360_disc_art folder is the disc's own; others go by title ID.)
  const auto folder = !cvars::b360_disc_art.empty() && title_id != DiscTitleId()
                          ? xe::filesystem::GetExecutableFolder() / "b360" /
                                "Disc art" / fmt::format("{:08X}", title_id)
                          : ArtFolder(title_id);
  std::error_code ec;
  for (const char* name : {"discintray.jpg", "nxeslot.jpg"}) {
    if (std::filesystem::is_regular_file(folder / name, ec)) {
      *file = folder / name;
      std::ifstream in(*file, std::ios::binary);
      body->assign(std::istreambuf_iterator<char>(in),
                   std::istreambuf_iterator<char>());
      return !body->empty();
    }
  }
  return false;
}

uint32_t OpenContentFile(std::string_view root_name, std::string_view path) {
  auto fs = kernel_state()->file_system();
  vfs::Entry* entry = fs->ResolvePath(path);
  if (!entry) {
    XELOGI("Basically360: XamContentOpenFileInternal({}, {}): not there",
           root_name, path);
    return X_ERROR_FILE_NOT_FOUND;
  }
  auto& state = State();
  std::lock_guard<std::mutex> lock(state.mutex);
  std::string name(root_name);
  if (!name.ends_with(':')) {
    name += ':';
  }
  for (const auto& root : state.roots) {
    if (xe::utf8::equal_case(root.link, name)) {
      return X_ERROR_ALREADY_EXISTS;
    }
  }
  DiscState::Root root;
  root.name = std::string(root_name);
  root.link = name;
  if (entry->attributes() & vfs::kFileAttributeDirectory) {
    // A folder (Basically360's NXEArt for a game that has none): the root is
    // just that folder.
    std::string target = xe::utf8::canonicalize_guest_path(path);
    if (state.mounted && target.size() > kDiscLink.size() &&
        xe::utf8::starts_with_case(target, kDiscLink) &&
        target[kDiscLink.size()] == '\\') {
      target = state.device_path + target.substr(kDiscLink.size());
    }
    if (!fs->RegisterSymbolicLink(name, target)) {
      return X_ERROR_ACCESS_DENIED;
    }
  } else {
    // A package file (a real disc's NXEArt): mounted like other content.
    auto host = dynamic_cast<vfs::HostPathEntry*>(entry);
    if (!host) {
      XELOGW(
          "Basically360: XamContentOpenFileInternal({}, {}): only packages "
          "on the host can be opened",
          root_name, path);
      return X_ERROR_FILE_NOT_FOUND;
    }
    root.package =
        kernel_state()->content_manager()->OpenPackage(host->host_path());
    std::unique_ptr<vfs::Device> device =
        root.package ? root.package->MountPackage() : nullptr;
    if (!device || !device->Initialize()) {
      return X_ERROR_FUNCTION_FAILED;
    }
    root.device = std::string(device->mount_path());
    if (!fs->RegisterDevice(std::move(device))) {
      return X_ERROR_ACCESS_DENIED;
    }
    fs->RegisterSymbolicLink(name, root.device);
  }
  XELOGI("Basically360: XamContentOpenFileInternal: {} = {}", name, path);
  state.roots.push_back(std::move(root));
  return X_ERROR_SUCCESS;
}

bool CloseContentFile(std::string_view root_name) {
  auto fs = kernel_state()->file_system();
  auto& state = State();
  std::lock_guard<std::mutex> lock(state.mutex);
  std::string name(root_name);
  if (!name.ends_with(':')) {
    name += ':';
  }
  auto it = std::ranges::find_if(state.roots, [&](const auto& root) {
    return xe::utf8::equal_case(root.link, name);
  });
  if (it == state.roots.end()) {
    return false;
  }
  fs->UnregisterSymbolicLink(it->link);
  if (!it->device.empty()) {
    fs->UnregisterDevice(it->device);
  }
  state.roots.erase(it);
  return true;
}

}  // namespace b360
}  // namespace xam
}  // namespace kernel
}  // namespace xe

/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Basically360: the 360 dashboard's online modules from the user's console. *
 ******************************************************************************
 */

#include "xenia/kernel/xam/b360_online.h"

#include <algorithm>
#include <cstring>
#include <mutex>

#include "xenia/base/cvar.h"
#include "xenia/base/logging.h"
#include "xenia/base/string.h"
#include "xenia/base/utf8.h"
#include "xenia/emulator.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/util/shim_utils.h"
#include "xenia/kernel/xam/b360_avatar_editor.h"
#include "xenia/kernel/xam/b360_avatar_store.h"
#include "xenia/kernel/xam/b360_xamlle.h"
#include "xenia/kernel/xam/content_manager.h"
#include "xenia/memory.h"
#include "xenia/vfs/devices/host_path_device.h"
#include "xenia/vfs/devices/host_path_entry.h"

DEFINE_path(b360_online_dir, "",
            "Basically360: the folder with the 360 dashboard's online modules "
            "from the user's own console (its System Auxiliary partition's "
            "online\\20449700: dash.social.lex, Guide.Friends.xex ...). Empty: "
            "online\\20449700 beside the title's own xex.",
            "Kernel");

DEFINE_path(
    b360_sysext_dir, "",
    "Basically360: a copy of the user's own console's System Extended "
    "partition (system.manifest, 20449700, Content...), mounted "
    "read-only as the console's \\Device\\Harddisk0\\SystemExtPartition - "
    "the console's xam finds the avatar asset pack there. Empty: none.",
    "Kernel");

namespace xe {
namespace kernel {
namespace xam {
namespace b360 {

namespace {
std::mutex mutex_;
bool looked_ = false;
std::filesystem::path dir_;
bool patched_ = false;
uint32_t patched_original_ = 0;
uint32_t patched_copy_ = 0;

// The home layout's Social channel: the dashboard's built-in one, for a
// console that's not on Xbox LIVE, and the online one.
constexpr char kOfflineSocial[] =
    "channel://BuiltIn.Social.Lua.Offline.xzp</definitionpath>";
constexpr char kOnlineSocial[] = "channel://Dash.Social.lex</definitionpath>";
// What follows the module's name is its argument: for Dash.Social.lex, what
// its Avatar Store tile opens (XamLaunchURI). Without it the tile is dimmed.
constexpr char kOnlineSocialWithStore[] =
    "channel://Dash.Social.lex/avatareditor:</definitionpath>";
static_assert(sizeof(kOnlineSocialWithStore) <= sizeof(kOfflineSocial));

std::string OnlineSocial() {
  return b360store::Enabled() && !AvatarEditorPath().empty()
             ? kOnlineSocialWithStore
             : kOnlineSocial;
}
}  // namespace

std::filesystem::path OnlineDir() {
  std::lock_guard<std::mutex> lock(mutex_);
  if (looked_) {
    return dir_;
  }
  looked_ = true;
  std::filesystem::path dir = cvars::b360_online_dir;
  if (dir.empty()) {
    auto entry =
        kernel_state()->file_system()->ResolvePath("game:\\online\\20449700");
    if (auto host = dynamic_cast<vfs::HostPathEntry*>(entry)) {
      dir = host->host_path();
    }
  }
  if (dir.empty() || !std::filesystem::is_directory(dir)) {
    return dir_;
  }
  auto device =
      std::make_unique<vfs::HostPathDevice>("\\Device\\B360Online", dir, true);
  if (!device->Initialize()) {
    XELOGW("Basically360: can't mount the online modules at {}",
           xe::path_to_utf8(dir));
    return dir_;
  }
  auto* fs = kernel_state()->file_system();
  fs->RegisterDevice(std::move(device));
  fs->RegisterSymbolicLink("ONLINE:", "\\Device\\B360Online");
  dir_ = dir;
  XELOGI("Basically360: the dashboard's online modules from {} (ONLINE:)",
         xe::path_to_utf8(dir));
  return dir_;
}

std::string OnlineModulePath(const std::string& name) {
  const auto dir = OnlineDir();
  if (dir.empty() || name.empty() ||
      name.find_first_of("\\/:") != std::string::npos) {
    return "";
  }
  std::error_code ec;
  for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
    const auto file = xe::path_to_utf8(entry.path().filename());
    if (xe::utf8::equal_case(file, name)) {
      return "ONLINE:\\" + file;
    }
  }
  return "";
}

bool IsOnlineSystemApp(std::string_view name) {
  return xe::utf8::equal_case(name, "Guide.Friends.xex");
}

void MountSysExt() {
  static bool mounted = false;
  if (mounted) {
    return;
  }
  const std::filesystem::path dir = cvars::b360_sysext_dir;
  if (dir.empty()) {
    return;
  }
  mounted = true;
  if (!std::filesystem::is_directory(dir)) {
    XELOGW("Basically360: no System Extended partition copy at {}",
           xe::path_to_utf8(dir));
    return;
  }
  auto device = std::make_unique<vfs::HostPathDevice>(
      "\\Device\\Harddisk0\\SystemExtPartition", dir, true);
  if (!device->Initialize()) {
    XELOGW("Basically360: can't mount the System Extended partition at {}",
           xe::path_to_utf8(dir));
    return;
  }
  auto* fs = kernel_state()->file_system();
  fs->RegisterDevice(std::move(device));
  fs->RegisterSymbolicLink("SysExt:",
                           "\\Device\\Harddisk0\\SystemExtPartition");
  // The avatar asset pack (a system content package), mounted as
  // AvatarAssetPack: for the console's own avatar app (see
  // XamLleUseConsoleAvatars).
  const auto pack = dir / "Content" / "0000000000000000" / "FFFE07DF" /
                    "00008000" / "FFFE07DF00000002";
  if (std::filesystem::is_regular_file(pack)) {
    if (kernel_state()->content_manager()->OpenAndMountPackage(
            pack, "AvatarAssetPack")) {
      XamLleUseConsoleAvatars();
      XELOGI("Basically360: the avatar asset pack from {} (AvatarAssetPack:)",
             xe::path_to_utf8(pack));
    } else {
      XELOGW("Basically360: can't mount the avatar asset pack {}",
             xe::path_to_utf8(pack));
    }
  }
  XELOGI(
      "Basically360: the console's System Extended partition from {} "
      "(\\Device\\Harddisk0\\SystemExtPartition, read-only)",
      xe::path_to_utf8(dir));
}

bool UseOnlineSocial(std::string* layout) {
  if (OnlineModulePath("dash.social.lex").empty()) {
    return false;
  }
  const std::string online = OnlineSocial();
  bool found = false;
  for (const std::string_view old : {kOfflineSocial, kOnlineSocial}) {
    for (size_t p = layout->find(old); p != std::string::npos;
         p = layout->find(old, p)) {
      layout->replace(p, old.size(), online);
      p += online.size();
      found = true;
    }
  }
  return found;
}

uint32_t PatchDashHome(uint32_t section_address, uint32_t section_size) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (patched_) {
      return patched_original_ == section_address ? patched_copy_
                                                  : section_address;
    }
  }
  if (!section_address || !section_size ||
      OnlineModulePath("dash.social.lex").empty()) {
    return section_address;
  }
  const size_t old_length = sizeof(kOfflineSocial) - 1;
  // The same length: the rest filled with spaces.
  std::string replacement = OnlineSocial();
  replacement.resize(old_length, ' ');
  auto* memory = kernel_state()->memory();
  const uint8_t* source =
      memory->TranslateVirtual<const uint8_t*>(section_address);
  // Is it there at all? (Nothing to copy if it isn't.)
  if (std::search(source, source + section_size, kOfflineSocial,
                  kOfflineSocial + old_length) == source + section_size) {
    std::lock_guard<std::mutex> lock(mutex_);
    patched_ = true;
    patched_original_ = 0;
    XELOGW(
        "Basically360: the dashboard's home layout has no offline Social "
        "channel to replace");
    return section_address;
  }
  const uint32_t copy = memory->SystemHeapAlloc(section_size, 0x1000);
  if (!copy) {
    XELOGW("Basically360: no room for the dashboard's home layout ({} bytes)",
           section_size);
    return section_address;
  }
  uint8_t* data = memory->TranslateVirtual<uint8_t*>(copy);
  std::memcpy(data, source, section_size);
  uint8_t* end = data + section_size;
  int count = 0;
  for (uint8_t* p = data; p + old_length <= end;) {
    p = std::search(p, end, kOfflineSocial, kOfflineSocial + old_length);
    if (p == end) {
      break;
    }
    std::memcpy(p, replacement.data(), old_length);
    p += old_length;
    ++count;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  patched_ = true;
  patched_original_ = section_address;
  patched_copy_ = copy;
  XELOGI(
      "Basically360: the dashboard's home layout uses the online Social "
      "channel (Dash.Social.lex) - {} place(s), copy at {:08X}",
      count, copy);
  return copy;
}

}  // namespace b360
}  // namespace xam
}  // namespace kernel
}  // namespace xe

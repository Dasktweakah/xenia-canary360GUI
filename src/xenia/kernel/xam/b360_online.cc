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
#include "xenia/vfs/devices/host_path_device.h"
#include "xenia/vfs/devices/host_path_entry.h"

DEFINE_path(b360_online_dir, "",
            "Basically360: the folder with the 360 dashboard's online modules "
            "from the user's own console (its System Auxiliary partition's "
            "online\\20449700: dash.social.lex, Guide.Friends.xex ...). Empty: "
            "online\\20449700 beside the title's own xex.",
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

void PatchDashHome(uint32_t section_address, uint32_t section_size) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (patched_) {
      return;
    }
  }
  if (OnlineModulePath("dash.social.lex").empty()) {
    return;
  }
  static const char kOld[] =
      "channel://BuiltIn.Social.Lua.Offline.xzp</definitionpath>";
  static const char kNew[] = "channel://Dash.Social.lex</definitionpath>";
  const size_t old_length = sizeof(kOld) - 1;
  const size_t new_length = sizeof(kNew) - 1;
  // The same length: the rest filled with an XML comment.
  std::string replacement = kNew;
  replacement += "<!--";
  replacement.append(old_length - new_length - 7, ' ');
  replacement += "-->";
  uint8_t* data =
      kernel_state()->memory()->TranslateVirtual<uint8_t*>(section_address);
  uint8_t* end = data + section_size;
  int count = 0;
  for (uint8_t* p = data; p + old_length <= end; ++p) {
    p = std::search(p, end, kOld, kOld + old_length);
    if (p == end) {
      break;
    }
    std::memcpy(p, replacement.data(), old_length);
    ++count;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  patched_ = true;
  XELOGI(
      "Basically360: the dashboard's home layout uses the online Social "
      "channel (Dash.Social.lex) - {} place(s)",
      count);
}

}  // namespace b360
}  // namespace xam
}  // namespace kernel
}  // namespace xe

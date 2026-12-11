/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Basically360: switching between the 360's own dashboards (Blades, NXE,    *
 * Kinect, Metro) from a Dashboard screen inside their own settings.         *
 ******************************************************************************
 */

#include "xenia/kernel/xam/b360_dash_switch.h"

#include <cctype>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <vector>

#include "xenia/base/cvar.h"
#include "xenia/base/filesystem.h"
#include "xenia/base/logging.h"
#include "xenia/base/string.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/title_id_utils.h"
#include "xenia/kernel/util/shim_utils.h"
#include "xenia/kernel/util/xex2_info.h"
#include "xenia/kernel/xam/b360_relaunch.h"
#include "xenia/memory.h"

DEFINE_path(b360_dash_patches, "",
            "Basically360: the folder of patched packages for the 360's own "
            "dashboards - <folder>\\<dashboard build>\\<package>.xzp (such as "
            "13604\\consoles.xzp, whose System Settings has the Dashboard "
            "row). Empty: \"b360\\dash patches\" beside xenia_canary.exe.",
            "Kernel");

DEFINE_string(b360_dashboards, "",
              "Basically360: the dashboards the Dashboard screen switches "
              "between - build=path of its dash.xex, separated by ; (such as "
              "6770=D:\\...\\6770\\dash.xex;17502=C:\\...\\dash.xex).",
              "Kernel");

DECLARE_path(b360_dash_support_dir);

namespace xe {
namespace kernel {
namespace xam {
namespace b360 {

namespace {
std::mutex mutex_;
// Package name -> its patched copy (guest address, size); address 0: looked,
// none there.
std::map<std::string, std::pair<uint32_t, uint32_t>> sections_;
bool switching_ = false;

std::filesystem::path PatchesFolder() {
  if (!cvars::b360_dash_patches.empty()) {
    return cvars::b360_dash_patches;
  }
  return xe::filesystem::GetExecutableFolder() / "b360" / "dash patches";
}

std::string Lower(std::string_view s) {
  std::string out(s);
  for (auto& c : out) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return out;
}

// build -> host path of its dash.xex, from b360_dashboards.
std::map<uint32_t, std::string> Dashboards() {
  std::map<uint32_t, std::string> out;
  const std::string& list = cvars::b360_dashboards;
  size_t start = 0;
  while (start < list.size()) {
    size_t end = list.find(';', start);
    if (end == std::string::npos) {
      end = list.size();
    }
    const std::string item = list.substr(start, end - start);
    const size_t equals = item.find('=');
    if (equals != std::string::npos && equals > 0) {
      const uint32_t build =
          static_cast<uint32_t>(std::strtoul(item.c_str(), nullptr, 10));
      std::string path = item.substr(equals + 1);
      if (path.size() >= 2 && path.front() == '"' && path.back() == '"') {
        path = path.substr(1, path.size() - 2);
      }
      if (build && !path.empty()) {
        out[build] = path;
      }
    }
    start = end + 1;
  }
  return out;
}
}  // namespace

uint32_t DashBuild() {
  if (kernel_state()->title_id() != kDashboardID) {
    return 0;
  }
  const xex2_opt_execution_info* info = kernel_state()->GetExecutionInfo();
  if (!info) {
    return 0;
  }
  return info->version().build;
}

uint32_t PatchDashSection(const std::string& name, uint32_t address,
                          uint32_t* size) {
  const uint32_t build = DashBuild();
  if (!build || name.empty()) {
    return address;
  }
  const std::string key = Lower(name);
  std::lock_guard<std::mutex> lock(mutex_);
  auto it = sections_.find(key);
  if (it == sections_.end()) {
    std::pair<uint32_t, uint32_t> copy = {0, 0};
    const auto path = PatchesFolder() / std::to_string(build) / (key + ".xzp");
    std::error_code error;
    if (std::filesystem::is_regular_file(path, error)) {
      std::ifstream file(path, std::ios::binary);
      std::vector<char> data((std::istreambuf_iterator<char>(file)),
                             std::istreambuf_iterator<char>());
      // A package (XUIZ) at all? (A wrong file would only break the screens.)
      if (data.size() > 0x16 && std::memcmp(data.data(), "XUIZ", 4) == 0) {
        auto* memory = kernel_state()->memory();
        const uint32_t guest =
            memory->SystemHeapAlloc(static_cast<uint32_t>(data.size()), 0x1000);
        if (guest) {
          std::memcpy(memory->TranslateVirtual(guest), data.data(),
                      data.size());
          copy = {guest, static_cast<uint32_t>(data.size())};
          XELOGI(
              "Basically360: dashboard {}'s package {} from {} ({} bytes, "
              "copy at {:08X})",
              build, name, xe::path_to_utf8(path), data.size(), guest);
        }
      } else {
        XELOGW("Basically360: {} isn't a dashboard package (XUIZ) - not used",
               xe::path_to_utf8(path));
      }
    }
    it = sections_.emplace(key, copy).first;
  }
  if (!it->second.first) {
    return address;
  }
  *size = it->second.second;
  return it->second.first;
}

bool CheckDashSwitch(std::string_view guest_path) {
  const std::string path = Lower(guest_path);
  size_t at = path.find("b360switch");
  if (at == std::string::npos) {
    return false;
  }
  at += std::strlen("b360switch");
  if (at >= path.size() || (path[at] != '\\' && path[at] != '/')) {
    return false;
  }
  const uint32_t build =
      static_cast<uint32_t>(std::strtoul(path.c_str() + at + 1, nullptr, 10));
  XELOGI("Basically360: the Dashboard screen picked dashboard {} ({})", build,
         guest_path);
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (switching_) {
      return true;
    }
  }
  if (!build || build == DashBuild()) {
    // The one running now: nothing to do.
    return true;
  }
  const auto dashboards = Dashboards();
  const auto it = dashboards.find(build);
  if (it == dashboards.end()) {
    XELOGE(
        "Basically360: no dash.xex for dashboard {} - add it to "
        "b360_dashboards ({}=path of its dash.xex)",
        build, build);
    return true;
  }
  std::error_code error;
  if (!std::filesystem::is_regular_file(xe::to_path(it->second), error)) {
    XELOGE("Basically360: dashboard {}'s dash.xex isn't there: {}", build,
           it->second);
    return true;
  }
  {
    std::lock_guard<std::mutex> lock(mutex_);
    switching_ = true;
  }
  // Remember the choice (Basically360 starts that one next time).
  {
    const auto folder = PatchesFolder().parent_path();
    std::filesystem::create_directories(folder, error);
    std::ofstream file(folder / "dashboard.txt", std::ios::trunc);
    file << build << "\r\n" << it->second << "\r\n";
  }
  std::vector<std::string> options;
  // Metro dashboards run on 17559's kernel, as on an up-to-date console; the
  // older ones on their own build.
  options.push_back("--kernel_build_version=" +
                    std::to_string(build >= 14000 ? 17559 : build));
  // Its files (xam.xex, the fonts, online\...) - a dashboard kept elsewhere
  // (D:) has only dash.xex beside it: they come from the folder of the one
  // running now, unless b360_dash_support_dir already says where.
  if (cvars::b360_dash_support_dir.empty()) {
    const auto current = xe::to_path(CommandLineTarget()).parent_path();
    if (!current.empty() &&
        std::filesystem::is_regular_file(current / "xam.xex", error)) {
      options.push_back("--b360_dash_support_dir=" + xe::path_to_utf8(current));
    }
  }
  XELOGI("Basically360: switching to dashboard {} ({})", build, it->second);
  if (!RelaunchXenia(it->second, "", options)) {
    std::lock_guard<std::mutex> lock(mutex_);
    switching_ = false;
  }
  return true;
}

}  // namespace b360
}  // namespace xam
}  // namespace kernel
}  // namespace xe

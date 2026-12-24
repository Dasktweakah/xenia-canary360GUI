/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Basically360: the console's own Avatar Editor (AvatarEditor.xex), opened   *
 * from any of the 360's dashboards and going back to it.                     *
 ******************************************************************************
 */

#include "xenia/kernel/xam/b360_avatar_editor.h"

#include <atomic>
#include <cstring>
#include <string>
#include <system_error>
#include <vector>

#include "xenia/base/cvar.h"
#include "xenia/base/logging.h"
#include "xenia/base/memory.h"
#include "xenia/base/string.h"
#include "xenia/base/string_util.h"
#include "xenia/base/utf8.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/title_id_utils.h"
#include "xenia/kernel/util/shim_utils.h"
#include "xenia/kernel/xam/b360_dash_switch.h"
#include "xenia/kernel/xam/b360_relaunch.h"
#include "xenia/kernel/xam/xam_module.h"

DECLARE_path(b360_sysext_dir);
DECLARE_path(b360_dash_support_dir);
DECLARE_string(b360_return_to);
DECLARE_uint32(kernel_build_version);

DEFINE_uint32(b360_return_kernel_build, 0,
              "Basically360: set when a dashboard opens the Avatar Editor - "
              "the dashboard's own kernel_build_version, given back to it "
              "when the editor closes.",
              "Kernel");

namespace xe {
namespace kernel {
namespace xam {
namespace b360 {

namespace {
constexpr char kEditorName[] = "AvatarEditor.xex";
// The editor's own version: it only runs with the xam it came with.
constexpr uint32_t kEditorKernelBuild = 17559;
std::atomic<bool> leaving_{false};
}  // namespace

std::filesystem::path AvatarEditorPath() {
  const std::filesystem::path dir = cvars::b360_sysext_dir;
  if (dir.empty()) {
    return {};
  }
  const auto path = dir / "20449700" / kEditorName;
  std::error_code error;
  if (!std::filesystem::is_regular_file(path, error)) {
    return {};
  }
  return path;
}

bool IsAvatarEditorName(std::string_view name) {
  const size_t slash = name.find_last_of("\\/:");
  if (slash != std::string_view::npos) {
    name.remove_prefix(slash + 1);
  }
  return xe::utf8::equal_case(name, kEditorName);
}

bool AvatarEditorRunning() {
  return kernel_state()->title_id() == kAvatarEditorID;
}

bool LaunchAvatarEditor() {
  const auto editor = AvatarEditorPath();
  const std::string dashboard = CommandLineTarget();
  if (editor.empty() || dashboard.empty()) {
    XELOGE(
        "Basically360: Customize Avatar needs the console's AvatarEditor.xex "
        "in 20449700 in the System Extended partition copy (b360_sysext_dir)");
    return false;
  }
  if (leaving_.exchange(true)) {
    // On its way already.
    return true;
  }
  auto xam = kernel_state()->GetKernelModule<XamModule>("xam.xex");
  auto& loader_data = xam->loader_data();
  loader_data.host_path.clear();
  loader_data.launch_path.clear();
  loader_data.launch_flags = 0;
  xam->SaveLoaderData();

  std::vector<std::string> options;
  options.push_back("--b360_return_to=" + dashboard);
  options.push_back(fmt::format("--b360_return_kernel_build={}",
                                uint32_t(cvars::kernel_build_version)));
  options.push_back(
      fmt::format("--kernel_build_version={}", kEditorKernelBuild));
  // xam.xex and the fonts are beside the dashboard, not the editor.
  std::error_code error;
  if (cvars::b360_dash_support_dir.empty()) {
    const auto folder = xe::to_path(dashboard).parent_path();
    if (std::filesystem::is_regular_file(folder / "xam.xex", error)) {
      options.push_back("--b360_dash_support_dir=" + xe::path_to_utf8(folder));
    }
  }
  XELOGI("Basically360: Customize Avatar: {} (then back to {})",
         xe::path_to_utf8(editor), dashboard);
  if (!StartFaded(xe::path_to_utf8(editor), options)) {
    leaving_ = false;
    return false;
  }
  return true;
}

bool LaunchAvatarEditorAt(uint32_t user_index, uint32_t page,
                          std::u16string_view place) {
  std::vector<uint8_t> data(0x10C, 0);
  xe::store_and_swap<uint32_t>(data.data(), 0x45504958);  // "EPIX"
  xe::store_and_swap<uint32_t>(data.data() + 4, user_index);
  xe::store_and_swap<uint32_t>(data.data() + 8, page);
  xe::string_util::copy_and_swap_truncating(
      reinterpret_cast<char16_t*>(data.data() + 12), place, 0x80);
  auto xam = kernel_state()->GetKernelModule<XamModule>("xam.xex");
  xam->loader_data().launch_data = std::move(data);
  return LaunchAvatarEditor();
}

bool LeaveAvatarEditor(bool keep_launch_data) {
  if (!AvatarEditorRunning() || cvars::b360_return_to.empty() ||
      cvars::b360_return_to == "resident") {
    return false;
  }
  if (leaving_.exchange(true)) {
    return true;
  }
  auto xam = kernel_state()->GetKernelModule<XamModule>("xam.xex");
  auto& loader_data = xam->loader_data();
  loader_data.host_path.clear();
  loader_data.launch_path.clear();
  if (!keep_launch_data) {
    loader_data.launch_flags = 0;
    loader_data.launch_data.clear();
  }
  xam->SaveLoaderData();
  std::vector<std::string> options;
  if (cvars::b360_return_kernel_build) {
    options.push_back(fmt::format("--kernel_build_version={}",
                                  uint32_t(cvars::b360_return_kernel_build)));
  }
  options.push_back("--b360_return_kernel_build=0");
  XELOGI("Basically360: the Avatar Editor closes: back to {}",
         cvars::b360_return_to);
  if (!StartFaded(cvars::b360_return_to, options)) {
    leaving_ = false;
    return false;
  }
  return true;
}

bool AsksForAvatarEditor(uint32_t return_address) {
  if (AvatarEditorPath().empty()) {
    return false;
  }
  // Within the next instructions: lis rA, hi; addi rB, rA, lo with the
  // address of "AvatarEditor.xex" (NXE 9199 0x922E8FCC, Kinect 13604
  // 0x9231DC58).
  auto memory = kernel_state()->memory();
  constexpr uint32_t kWords = 16;
  if (!memory->LookupHeap(return_address) ||
      !memory->LookupHeap(return_address + kWords * 4)) {
    return false;
  }
  const uint8_t* code =
      memory->TranslateVirtual<const uint8_t*>(return_address);
  uint32_t high[32] = {};
  bool known[32] = {};
  for (uint32_t i = 0; i < kWords; ++i) {
    const uint32_t word = xe::load_and_swap<uint32_t>(code + i * 4);
    const uint32_t rd = (word >> 21) & 31;
    const uint32_t ra = (word >> 16) & 31;
    if ((word >> 26) == 15 && !ra) {
      high[rd] = word << 16;
      known[rd] = true;
    } else if ((word >> 26) == 14 && known[ra]) {
      const uint32_t address = high[ra] + int32_t(int16_t(word & 0xFFFF));
      auto heap = memory->LookupHeap(address);
      uint32_t protect = 0;
      if (heap && heap->QueryProtect(address, &protect) &&
          (protect & kMemoryProtectRead) &&
          std::memcmp(memory->TranslateVirtual<const char*>(address),
                      kEditorName, sizeof(kEditorName)) == 0) {
        return true;
      }
    }
  }
  return false;
}

}  // namespace b360
}  // namespace xam
}  // namespace kernel
}  // namespace xe

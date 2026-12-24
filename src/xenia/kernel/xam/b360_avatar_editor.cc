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
#include <iterator>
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
#include "xenia/kernel/user_module.h"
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
  // 0x9231DC58). Both are looked for in the title's own image: the heap can't
  // tell what's there, it forgets the title once another xex has loaded
  // (XexModule::ReadImage).
  auto memory = kernel_state()->memory();
  constexpr uint32_t kWords = 16;
  const auto title = kernel_state()->GetExecutableModule();
  if (!title || !title->xex_module()) {
    return false;
  }
  const uint32_t start = title->xex_module()->base_address();
  const uint32_t end = start + title->xex_module()->image_size();
  const auto in_title = [&](uint32_t address, uint32_t size) {
    return address >= start && address < end && size <= end - address;
  };
  if (!in_title(return_address, kWords * 4)) {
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
      if (in_title(address, sizeof(kEditorName)) &&
          std::memcmp(memory->TranslateVirtual<const char*>(address),
                      kEditorName, sizeof(kEditorName)) == 0) {
        return true;
      }
    }
  }
  return false;
}

bool AnswerAvatarCheck(uint32_t message, uint32_t buffer_ptr,
                       uint32_t buffer_length) {
  constexpr uint32_t kMessage = 0x0005012B, kFunction = 0x716;
  constexpr uint32_t kResults = 0x2C, kResultsSize = 0x30;
  if (message != kMessage || buffer_length != 0x28 || !buffer_ptr ||
      !AvatarEditorRunning()) {
    return false;
  }
  auto memory = kernel_state()->memory();
  const auto word = [&](uint32_t address) {
    return memory->LookupHeap(address)
               ? xe::load_and_swap<uint32_t>(memory->TranslateVirtual(address))
               : 0;
  };
  const uint32_t block = word(buffer_ptr);
  const uint32_t results = block ? word(block + kResults) : 0;
  if (!results || word(block) != kFunction || !word(block + kResultsSize)) {
    return false;
  }
  *memory->TranslateVirtual<uint8_t*>(results) = 1;
  return true;
}

void PatchAvatarEditor(UserModule* module) {
  if (!module || module->title_id() != kAvatarEditorID) {
    return;
  }
  // The Gamer Picture page's small pictures (0x920F4F28, a worker thread): it
  // uses up the drawn picture, then marks it done. A picture not done one
  // frame later is drawn again with a second worker; when the first is only
  // slow to start, one of the two finds no picture left and reads address 0.
  // The same code, but with no picture it goes straight to "done".
  constexpr uint32_t kStart = 0x920F4F68;
  static constexpr uint32_t kOld[] = {
      0x4BFC43B1,  // bl MakePicture (r3 = the drawn picture)
      0x817F0000,  // lwz r11, 0(r31)
      0x7C7E1B78,  // mr r30, r3
      0x396B013F,  // addi r11, r11, 0x13F
      0x556B103A,  // slwi r11, r11, 2
      0x7D4BF82E,  // lwzx r10, r11, r31
      0x2B0A0000,  // cmplwi cr6, r10, 0
      0x419A0020,  // beq cr6, past the next six
      0x5543003E,  // clrrwi r3, r10, 0
      0x4802823D,  // bl Release
      0x817F0000,  // lwz r11, 0(r31)
      0x39400000,  // li r10, 0
      0x396B013F,  // addi r11, r11, 0x13F
      0x556B103A,  // slwi r11, r11, 2
      0x7D4BF92E,  // stwx r10, r11, r31
  };
  static constexpr uint32_t kNew[] = {
      0x2B030000,  // cmplwi cr6, r3, 0
      0x3BC0FFFF,  // li r30, -1
      0x419A0094,  // beq cr6, 0x920F5004 (mark it done, leave)
      0x4BFC43A5,  // bl MakePicture
      0x7C7E1B78,  // mr r30, r3
      0x817F0000,  // lwz r11, 0(r31)
      0x396B013F,  // addi r11, r11, 0x13F
      0x556B103A,  // slwi r11, r11, 2
      0x7C6BF82E,  // lwzx r3, r11, r31
      0x4802823D,  // bl Release
      0x817F0000,  // lwz r11, 0(r31)
      0x39400000,  // li r10, 0
      0x396B013F,  // addi r11, r11, 0x13F
      0x556B103A,  // slwi r11, r11, 2
      0x7D4BF92E,  // stwx r10, r11, r31
  };
  static_assert(std::size(kOld) == std::size(kNew));
  auto* memory = kernel_state()->memory();
  auto* heap = memory->LookupHeap(kStart);
  const auto* xex = module->xex_module();
  if (!heap || !xex || xex->base_address() > kStart ||
      kStart + sizeof(kOld) > xex->base_address() + xex->image_size()) {
    return;
  }
  for (size_t i = 0; i < std::size(kOld); ++i) {
    if (xe::load_and_swap<uint32_t>(memory->TranslateVirtual(
            kStart + static_cast<uint32_t>(i) * 4)) != kOld[i]) {
      XELOGW(
          "Basically360: this AvatarEditor.xex isn't 17559's; left as it is");
      return;
    }
  }
  const uint32_t page = heap->page_size();
  heap->Protect(kStart & ~(page - 1), page,
                kMemoryProtectRead | kMemoryProtectWrite);
  for (size_t i = 0; i < std::size(kNew); ++i) {
    xe::store_and_swap<uint32_t>(
        memory->TranslateVirtual(kStart + static_cast<uint32_t>(i) * 4),
        kNew[i]);
  }
  XELOGI("Basically360: Avatar Editor's small pictures: second worker guarded");
}

}  // namespace b360
}  // namespace xam
}  // namespace kernel
}  // namespace xe

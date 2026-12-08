/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Basically360: the console's own xam.xex code, run for its system screens. *
 ******************************************************************************
 */

#include "xenia/kernel/xam/b360_xamlle.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "xenia/base/cvar.h"
#include "xenia/base/filesystem.h"
#include "xenia/base/logging.h"
#include "xenia/base/string.h"
#include "xenia/base/threading.h"
#include "xenia/base/utf8.h"
#include "xenia/cpu/export_resolver.h"
#include "xenia/cpu/function.h"
#include "xenia/cpu/processor.h"
#include "xenia/emulator.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/user_module.h"
#include "xenia/kernel/util/shim_utils.h"
#include "xenia/kernel/xthread.h"
#include "xenia/vfs/devices/host_path_entry.h"

DECLARE_path(b360_xam_xex);

DEFINE_bool(b360_xam_lle, false,
            "Basically360: load the console's own xam.xex (17559) at its own "
            "address for its system screens (Sign In, the keyboard...) - its "
            "startup isn't run; see b360_xam_lle_calls.",
            "Kernel");
DEFINE_string(
    b360_xam_lle_calls, "",
    "Basically360: xam.xex routines called once, in order, on a "
    "system-process thread before the title starts - hex addresses, "
    "each optionally with hex arguments after colons "
    "(\"816e6618,8168b920:1:0\"; the argument h is xam's module handle; "
    "\"@address\" logs the word there); a result below 0 (32-bit) stops "
    "the rest unless the address is followed by '!'.",
    "Kernel");
DEFINE_bool(b360_xam_lle_sysapps, true,
            "Basically360: with b360_xam_lle, the console's system apps "
            "(hud.xex, signin.xex... - bound to \\Device\\Flash\\ and "
            "loaded below the dashboard) get the real xam.xex's own exports "
            "for their xam imports instead of Xenia's (except the ordinals in "
            "b360_xam_lle_hle_imports).",
            "Kernel");
DEFINE_bool(b360_xam_lle_forward, false,
            "Basically360: with b360_xam_lle, the title's calls to xam's "
            "system screens (XamShowSigninUI, XamShowKeyboardUI, "
            "XamShowMessageBoxUI, XamShowDeviceSelectorUI...) go to the real "
            "xam.xex, which shows the console's own, instead of Xenia's or "
            "Basically360's windows.",
            "Kernel");
DEFINE_string(
    b360_xam_lle_hle_exports, "190,191,198,2AD",
    "Basically360: xam ordinals (hex, comma-separated) whose code in the real "
    "xam.xex is replaced by Xenia's own - by default the controller reads "
    "(XamInputGetCapabilities, XamInputGetState, XamInputGetKeystrokeEx, "
    "XamInputGetCapabilitiesEx), as the console's xam reads controllers "
    "through kernel functions Xenia doesn't have.",
    "Kernel");
DEFINE_string(
    b360_xam_lle_hle_imports,
    "20A,20B,20C,20D,210,211,216,219,21A,21B,21C,221,224,230,231,232,233,234,"
    "235,237,238,23A,3C3,492,4F0,250,259,25A,25C,25D,25E,279",
    "Basically360: xam ordinals (hex, comma-separated) the system apps keep "
    "on Xenia's own xam even with b360_xam_lle_sysapps - by default the "
    "profiles and signed-in users (XamProfileCreateEnumerator/Enumerate/"
    "Create/Open..., XamUserLogon(Ex), XamUserGetSigninState, XamUserGetXUID, "
    "XamUserGetGamerTag, XamUserReadProfileSettings...) and content "
    "(XamContentCreate(Ex)/Close, XamContentCreate(Device/Aggregate)"
    "Enumerator, XamContentGetDeviceData, XamEnumerate), so Sign In lists "
    "Xenia's profiles and storage and signs them in for the title.",
    "Kernel");
DEFINE_bool(
    b360_xam_lle_trace_sysapps, false,
    "Basically360: log every call a system app (hud.xex, signin.xex...) "
    "makes into the real xam.xex, with its first arguments and result.",
    "Kernel");
DEFINE_string(b360_xam_lle_patches, "",
              "Basically360: words written into the loaded xam.xex before the "
              "calls - \"address=word\" (hex), or \"address=ret:value\" for "
              "li r3,value; blr (a routine made to return at once).",
              "Kernel");

namespace xe {
namespace kernel {
namespace xam {
namespace b360 {

namespace {

std::atomic<bool> loaded_{false};
object_ref<UserModule> module_;

std::filesystem::path FindXam() {
  if (!cvars::b360_xam_xex.empty()) {
    return cvars::b360_xam_xex;
  }
  auto entry = kernel_state()->file_system()->ResolvePath("game:\\xam.xex");
  if (auto host = dynamic_cast<vfs::HostPathEntry*>(entry)) {
    return host->host_path();
  }
  return {};
}

std::string_view Trim(std::string_view s) {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) {
    s.remove_prefix(1);
  }
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) {
    s.remove_suffix(1);
  }
  return s;
}

bool ParseHex(std::string_view s, uint32_t* out) {
  s = Trim(s);
  if (s.empty()) {
    return false;
  }
  try {
    *out = static_cast<uint32_t>(std::stoul(std::string(s), nullptr, 16));
  } catch (...) {
    return false;
  }
  return true;
}

void ApplyPatches() {
  auto memory = kernel_state()->memory();
  for (auto& item : xe::utf8::split(cvars::b360_xam_lle_patches, ",")) {
    auto eq = item.find('=');
    if (eq == std::string_view::npos) {
      continue;
    }
    uint32_t address = 0;
    if (!ParseHex(item.substr(0, eq), &address)) {
      continue;
    }
    auto value = Trim(item.substr(eq + 1));
    auto p = memory->TranslateVirtual<uint8_t*>(address);
    // xam's code is read-only once loaded: writable for the patch.
    if (auto heap = memory->LookupHeap(address)) {
      const uint32_t page = heap->page_size();
      heap->Protect(address & ~(page - 1), page,
                    kMemoryProtectRead | kMemoryProtectWrite);
    }
    if (value.substr(0, 4) == "ret:") {
      uint32_t v = 0;
      if (!ParseHex(value.substr(4), &v)) {
        continue;
      }
      // li r3, v (low 16 bits, sign-extended); blr
      xe::store_and_swap<uint32_t>(p, 0x38600000 | (v & 0xFFFF));
      xe::store_and_swap<uint32_t>(p + 4, 0x4E800020);
      XELOGI("Basically360 xam: {:08X} returns {:X} at once", address, v);
    } else {
      uint32_t w = 0;
      if (!ParseHex(value, &w)) {
        continue;
      }
      xe::store_and_swap<uint32_t>(p, w);
      XELOGI("Basically360 xam: {:08X} = {:08X}", address, w);
    }
  }
}

// The real xam.xex's code for the ordinals of --b360_xam_lle_hle_exports
// replaced by Xenia's HLE export: its first words become the same "sc 2; blr"
// extern thunk an import of it gets, so xam's own calls (and the system apps'
// imports, which point at it) reach Xenia's implementation.
void ApplyHleExports() {
  auto memory = kernel_state()->memory();
  auto processor = kernel_state()->processor();
  auto xex = module_->xex_module();
  for (auto& item : xe::utf8::split(cvars::b360_xam_lle_hle_exports, ",")) {
    uint32_t ordinal = 0;
    if (!ParseHex(Trim(item), &ordinal) || ordinal > 0xFFFF) {
      continue;
    }
    const uint32_t address =
        module_->GetProcAddressByOrdinal(uint16_t(ordinal));
    cpu::Export* hle = processor->export_resolver()->GetExportByOrdinal(
        "xam.xex", uint16_t(ordinal));
    if (!address || !hle || !hle->function_data.trampoline) {
      XELOGW("Basically360 xam: no HLE export to put in place of {:03X}",
             ordinal);
      continue;
    }
    if (auto heap = memory->LookupHeap(address)) {
      const uint32_t page = heap->page_size();
      heap->Protect(address & ~(page - 1), page,
                    kMemoryProtectRead | kMemoryProtectWrite);
    }
    auto p = memory->TranslateVirtual<uint8_t*>(address);
    xe::store_and_swap<uint32_t>(p + 0x0, 0x44000042);  // sc 2
    xe::store_and_swap<uint32_t>(p + 0x4, 0x4E800020);  // blr
    xe::store_and_swap<uint32_t>(p + 0x8, 0x60000000);
    xe::store_and_swap<uint32_t>(p + 0xC, 0x60000000);
    cpu::Function* function = nullptr;
    auto status = xex->DeclareFunction(address, &function);
    if (!function) {
      continue;
    }
    function->set_end_address(address + 16 - 4);
    function->set_name(hle->name);
    static_cast<cpu::GuestFunction*>(function)->SetupExtern(
        (cpu::GuestFunction::ExternHandler)hle->function_data.trampoline, hle);
    if (status == cpu::Symbol::Status::kNew) {
      function->set_status(cpu::Symbol::Status::kDeclared);
    }
    XELOGI("Basically360 xam: {} ({:03X}, {:08X}) runs Xenia's own{}",
           hle->name, ordinal, address,
           status == cpu::Symbol::Status::kNew ? "" : " (already declared)");
  }
}

// The calls, on a system-process thread.
int RunCalls() {
  auto thread = XThread::GetCurrentThread();
  auto processor = kernel_state()->processor();
  for (auto& item : xe::utf8::split(cvars::b360_xam_lle_calls, ",")) {
    auto spec = Trim(item);
    bool keep_going = false;
    if (!spec.empty() && spec.back() == '!') {
      keep_going = true;
      spec.remove_suffix(1);
    }
    // "~ms": a wait (for threads xam started to get going).
    if (!spec.empty() && spec.front() == '~') {
      uint32_t ms = 0;
      try {
        ms = static_cast<uint32_t>(std::stoul(std::string(spec.substr(1))));
      } catch (...) {
      }
      XELOGI("Basically360 xam: waiting {} ms", ms);
      xe::threading::Sleep(std::chrono::milliseconds(ms));
      continue;
    }
    // "@address": the word there logged (with what it points to).
    if (!spec.empty() && spec.front() == '@') {
      uint32_t at = 0;
      if (ParseHex(spec.substr(1), &at)) {
        auto memory = kernel_state()->memory();
        const uint32_t w =
            xe::load_and_swap<uint32_t>(memory->TranslateVirtual<uint8_t*>(at));
        uint32_t next[4] = {};
        if (w >= 0x10000 && memory->LookupHeap(w)) {
          for (int i = 0; i < 4; ++i) {
            next[i] = xe::load_and_swap<uint32_t>(
                memory->TranslateVirtual<uint8_t*>(w + 4 * i));
          }
        }
        XELOGI(
            "Basically360 xam: [{:08X}] = {:08X} -> {:08X} {:08X} {:08X} "
            "{:08X}",
            at, w, next[0], next[1], next[2], next[3]);
      }
      continue;
    }
    auto parts = xe::utf8::split(spec, ":");
    if (parts.empty()) {
      continue;
    }
    uint32_t address = 0;
    if (!ParseHex(parts[0], &address)) {
      continue;
    }
    std::vector<uint64_t> args;
    for (size_t i = 1; i < parts.size(); ++i) {
      uint32_t a = 0;
      if (Trim(parts[i]) == "h") {
        // xam's own module handle (as its DllMain gets it).
        a = module_->hmodule_ptr();
      } else {
        ParseHex(parts[i], &a);
      }
      args.push_back(a);
    }
    XELOGI("Basically360 xam: calling {:08X} ({} arguments)", address,
           args.size());
    const auto started = std::chrono::steady_clock::now();
    uint64_t result = processor->Execute(thread->thread_state(), address,
                                         args.data(), args.size());
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - started)
                        .count();
    const int32_t r = static_cast<int32_t>(result);
    XELOGI("Basically360 xam: {:08X} returned {:08X} ({} ms)", address,
           static_cast<uint32_t>(r), ms);
    // (0xDEADBABE: Xenia's answer when the routine couldn't be run at all.)
    if (static_cast<uint32_t>(r) == 0xDEADBABE) {
      XELOGW("Basically360 xam: {:08X} couldn't be run", address);
    }
    if (r < 0 && !keep_going) {
      XELOGW("Basically360 xam: stopping the calls after {:08X}", address);
      break;
    }
  }
  return 0;
}

}  // namespace

bool XamLleLoaded() { return loaded_.load(); }

bool XamLleUiActive() {
  if (!loaded_.load()) {
    return false;
  }
  // xam 17559's own XamIsUIActive (0x816C7D78): the word at 0x81AA2188.
  return xe::load_and_swap<uint32_t>(
             kernel_state()->memory()->TranslateVirtual<uint8_t*>(
                 0x81AA2188)) != 0;
}

bool XamLleCallerIsSystem() {
  if (!loaded_.load()) {
    return false;
  }
  XThread* thread = XThread::GetCurrentThread();
  if (!thread) {
    return false;
  }
  const uint32_t lr = uint32_t(thread->thread_state()->context()->lr);
  // xam.xex itself, or one of the console's system apps.
  return (lr >= 0x815F0000u && lr < 0x82000000u) ||
         (lr >= 0x90000000u && lr < 0x92000000u);
}

uint32_t XamLleExport(uint16_t ordinal) {
  if (!loaded_.load() || !module_) {
    return 0;
  }
  return module_->GetProcAddressByOrdinal(ordinal);
}

uint32_t XamLleSysAppImport(uint32_t module_base, std::string_view bound_path,
                            uint16_t ordinal) {
  if (!cvars::b360_xam_lle_sysapps || !loaded_.load() || !module_) {
    return 0;
  }
  // The console's system apps live from 0x90000000 up to the dashboard
  // (0x92000000), and are bound to the flash device.
  if (module_base < 0x90000000u || module_base >= 0x92000000u) {
    return 0;
  }
  static const std::string_view kFlash = "\\device\\flash\\";
  static const std::string_view kFlashName = "$flash_";
  const std::string lower = utf8::lower_ascii(bound_path);
  const bool on_flash = lower.compare(0, kFlash.size(), kFlash) == 0 ||
                        utf8::find_base_name_from_guest_path(lower).compare(
                            0, kFlashName.size(), kFlashName) == 0;
  if (!on_flash) {
    return 0;
  }
  static const std::vector<uint16_t> keep = [] {
    std::vector<uint16_t> list;
    std::string rest = cvars::b360_xam_lle_hle_imports;
    size_t start = 0;
    while (start <= rest.size()) {
      size_t end = rest.find(',', start);
      if (end == std::string::npos) {
        end = rest.size();
      }
      auto item = rest.substr(start, end - start);
      if (!item.empty()) {
        list.push_back(uint16_t(std::strtoul(item.c_str(), nullptr, 16)));
      }
      start = end + 1;
    }
    return list;
  }();
  for (auto k : keep) {
    if (k == ordinal) {
      return 0;
    }
  }
  const uint32_t address = module_->GetProcAddressByOrdinal(ordinal);
  static std::atomic<uint32_t> logged{0};
  if (logged.fetch_add(1) < 4) {
    XELOGI("Basically360 xam: system app import {:03X} -> {:08X}", ordinal,
           address);
  }
  return address;
}

// Runs a real xam.xex export from inside a host handler with the calling
// guest thread's own arguments (r3-r10 as they are; stack arguments copied to
// a fresh frame below the caller's - as Processor::Execute pads the stack,
// since guest code writes into its caller's frame).
bool CallRealExport(cpu::ThreadState* thread_state, uint32_t address) {
  cpu::ppc::PPCContext* context = thread_state->context();
  auto memory = kernel_state()->memory();
  const uint64_t old_r1 = context->r[1];
  const uint64_t old_lr = context->lr;
  constexpr uint32_t kPad = 64 + 112 + 0x80;
  const uint32_t new_r1 = uint32_t(old_r1) - kPad;
  // The caller's parameter area (stack arguments from the 9th on).
  std::memcpy(memory->TranslateVirtual(new_r1 + 0x50),
              memory->TranslateVirtual(uint32_t(old_r1) + 0x50), 0x40);
  uint64_t saved[32];
  std::memcpy(saved, context->r, sizeof(saved));
  context->r[1] = new_r1;
  const bool called =
      kernel_state()->processor()->ExecuteRaw(thread_state, address);
  context->r[1] = old_r1;
  context->lr = old_lr;
  // The callee keeps r13-r31 (the ABI's non-volatile registers).
  static std::atomic<uint32_t> mismatches{0};
  for (int i = 13; i < 32; ++i) {
    if (context->r[i] != saved[i]) {
      if (mismatches.fetch_add(1) < 8) {
        XELOGW("Basically360 xam: {:08X} changed r{} ({:X} -> {:X})", address,
               i, saved[i], context->r[i]);
      }
      context->r[i] = saved[i];
    }
  }
  return called;
}

namespace {

// Tracing the system apps' calls into the real xam.xex: each traced import
// gets its own host handler (one per slot), which logs and then runs the real
// export with the caller's own registers and stack.
constexpr size_t kTraceSlots = 768;
struct TraceSlot {
  uint16_t ordinal;
  uint32_t address;
  std::string name;
};
std::vector<TraceSlot> trace_slots_;
std::mutex trace_mutex_;

void TraceCall(size_t slot, cpu::ppc::PPCContext* context) {
  const TraceSlot& entry = trace_slots_[slot];
  XThread* thread = XThread::GetCurrentThread();
  if (!thread) {
    return;
  }
  const uint32_t caller = uint32_t(context->lr);
  const uint32_t r3 = uint32_t(context->r[3]), r4 = uint32_t(context->r[4]),
                 r5 = uint32_t(context->r[5]), r6 = uint32_t(context->r[6]);
  CallRealExport(thread->thread_state(), entry.address);
  XELOGI(
      "B360 sysapp {:08X} -> xam {} ({:03X}) ({:08X}, {:08X}, {:08X}, "
      "{:08X}) = {:08X}",
      caller, entry.name, entry.ordinal, r3, r4, r5, r6,
      uint32_t(context->r[3]));
}

template <size_t... I>
constexpr std::array<cpu::GuestFunction::ExternHandler, sizeof...(I)>
MakeTraceHandlers(std::index_sequence<I...>) {
  return {{[](cpu::ppc::PPCContext* context, KernelState*) {
    TraceCall(I, context);
  }...}};
}
const auto kTraceHandlers =
    MakeTraceHandlers(std::make_index_sequence<kTraceSlots>());

}  // namespace

void* XamLleTraceHandler(uint16_t ordinal, uint32_t address) {
  if (!cvars::b360_xam_lle_trace_sysapps) {
    return nullptr;
  }
  std::lock_guard<std::mutex> lock(trace_mutex_);
  if (trace_slots_.empty()) {
    trace_slots_.reserve(kTraceSlots);
  }
  for (size_t i = 0; i < trace_slots_.size(); ++i) {
    if (trace_slots_[i].ordinal == ordinal) {
      return reinterpret_cast<void*>(kTraceHandlers[i]);
    }
  }
  if (trace_slots_.size() >= kTraceSlots) {
    return nullptr;
  }
  std::string name = fmt::format("{:03X}", ordinal);
  if (auto hle =
          kernel_state()->processor()->export_resolver()->GetExportByOrdinal(
              "xam.xex", ordinal)) {
    name = hle->name;
  }
  trace_slots_.push_back({ordinal, address, name});
  return reinterpret_cast<void*>(kTraceHandlers[trace_slots_.size() - 1]);
}

bool XamLleForward(uint16_t ordinal, uint32_t& result) {
  if (!cvars::b360_xam_lle_forward || !loaded_.load() || !module_) {
    return false;
  }
  const uint32_t address = module_->GetProcAddressByOrdinal(ordinal);
  if (!address) {
    return false;
  }
  XThread* thread = XThread::GetCurrentThread();
  if (!thread) {
    return false;
  }
  cpu::ThreadState* thread_state = thread->thread_state();
  cpu::ppc::PPCContext* context = thread_state->context();
  // The title's arguments are still in r3-r10 and on its stack (the HLE
  // export only read them), and r1 is its stack pointer at the call - so the
  // real export runs just as if the title had called it directly.
  const bool called = CallRealExport(thread_state, address);
  if (!called) {
    return false;
  }
  result = uint32_t(context->r[3]);
  static std::atomic<uint32_t> logged{0};
  if (logged.fetch_add(1) < 64) {
    XELOGI(
        "Basically360 xam: xam ordinal {:03X} went to the real xam ({:08X})"
        " - {:08X}",
        ordinal, address, result);
  }
  return true;
}

bool StartXamLle() {
  static std::atomic<bool> started{false};
  if (!cvars::b360_xam_lle || started.exchange(true)) {
    return loaded_.load();
  }
  auto path = FindXam();
  if (path.empty() || !std::filesystem::exists(path)) {
    XELOGW(
        "Basically360 xam: no xam.xex to load (b360_xam_xex, or beside the "
        "title)");
    return false;
  }
  std::vector<uint8_t> file;
  {
    FILE* f = xe::filesystem::OpenFile(path, "rb");
    if (!f) {
      XELOGW("Basically360 xam: can't open {}", xe::path_to_utf8(path));
      return false;
    }
    std::fseek(f, 0, SEEK_END);
    file.resize(size_t(std::ftell(f)));
    std::fseek(f, 0, SEEK_SET);
    file.resize(std::fread(file.data(), 1, file.size(), f));
    std::fclose(f);
  }
  module_ = kernel_state()->LoadUserModuleFromMemory("xam.xex", file.data(),
                                                     file.size());
  if (!module_) {
    XELOGW("Basically360 xam: {} didn't load", xe::path_to_utf8(path));
    return false;
  }
  // Its imports and code range (as XexLoadImage does), without its DllMain.
  if (XFAILED(kernel_state()->FinishLoadingUserModule(module_, false))) {
    XELOGW("Basically360 xam: {} didn't finish loading",
           xe::path_to_utf8(path));
    module_ = nullptr;
    return false;
  }
  loaded_.store(true);

  // xam's \SystemRoot (huduiskin.xex, signin.xex...): the dashboard's folder,
  // as Xenia links it after the launch - needed now, before the title runs.
  if (auto exe = kernel_state()->GetExecutableModule()) {
    kernel_state()->file_system()->RegisterSymbolicLink(
        "\\SystemRoot", xe::utf8::find_base_guest_path(exe->path()));
  }
  XELOGI("Basically360 xam: {} loaded (entry {:08X}, not run)",
         xe::path_to_utf8(path), module_->entry_point());

  // XboxHardwareInfo flag 0x200: xam sets up its graphics and its screens
  // only with it (a console with video) - Xenia's kernel doesn't set it.
  {
    auto info =
        kernel_state()->memory()->TranslateVirtual<uint8_t*>(0x801D0030);
    xe::store_and_swap<uint32_t>(info,
                                 xe::load_and_swap<uint32_t>(info) | 0x200);
  }

  ApplyHleExports();
  ApplyPatches();

  if (!cvars::b360_xam_lle_calls.empty()) {
    auto done = std::make_shared<std::atomic<bool>>(false);
    auto thread = object_ref<XHostThread>(new XHostThread(
        kernel_state(), 256 * 1024, 0,
        [done]() {
          XThread::GetCurrentThread()->set_can_debugger_suspend(true);
          RunCalls();
          XELOGI("Basically360 xam: calls done");
          done->store(true);
          return 0;
        },
        kernel_state()->GetSystemProcess()));
    thread->set_name("Basically360 xam");
    thread->Create();
    const auto waited = std::chrono::steady_clock::now();
    while (!done->load() && std::chrono::steady_clock::now() - waited <
                                std::chrono::seconds(60)) {
      xe::threading::Sleep(std::chrono::milliseconds(20));
    }
    XELOGI("Basically360 xam: waited {} ms for the calls",
           std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now() - waited)
               .count());
    if (!done->load()) {
      XELOGW(
          "Basically360 xam: the calls are still running after 60 s - the "
          "title starts anyway");
    }
  }
  return true;
}

}  // namespace b360
}  // namespace xam
}  // namespace kernel
}  // namespace xe

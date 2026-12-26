/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Basically360: the console's own xam.xex code, run for its system screens. *
 ******************************************************************************
 */

#include "xenia/kernel/xam/b360_xamlle.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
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
#include "xenia/cpu/xex_module.h"
#include "xenia/emulator.h"
#include "xenia/hid/input.h"
#include "xenia/hid/input_system.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/title_id_utils.h"
#include "xenia/kernel/user_module.h"
#include "xenia/kernel/util/shim_utils.h"
#include "xenia/kernel/xam/b360_avatar_store.h"
#include "xenia/kernel/xam/b360_online.h"
#include "xenia/kernel/xam/b360_window_theme.h"
#include "xenia/kernel/xthread.h"
#include "xenia/vfs/devices/host_path_entry.h"

DECLARE_path(b360_xam_xex);
DECLARE_bool(b360_local_live);

DEFINE_bool(b360_console_windows, false,
            "Basically360: the console's own system windows (Sign In, the "
            "keyboard, message boxes, the Guide...) for the 360 dashboard - "
            "turns on b360_xam_lle and b360_xam_lle_forward with the start-up "
            "calls and patches tested with xam.xex 17559 (unless they're set).",
            "Kernel");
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
DEFINE_string(
    b360_xam_lle_trace_sysapps, "",
    "Basically360: log the system apps' calls into the real xam.xex (caller "
    "and first four arguments): \"all\", or \"noxui\" for all but the "
    "Xui* ones; empty (the default) for none.",
    "Kernel");
DEFINE_bool(b360_xam_lle_sysapps, true,
            "Basically360: with b360_xam_lle, the console's system apps "
            "(hud.xex, signin.xex... - bound to \\Device\\Flash\\ and "
            "loaded below the dashboard) get the real xam.xex's own exports "
            "for their xam imports instead of Xenia's (except the ordinals in "
            "b360_xam_lle_hle_imports).",
            "Kernel");
DEFINE_bool(
    b360_xam_lle_forward, false,
    "Basically360: with b360_xam_lle, the title's calls to xam's "
    "system screens (b360_xam_lle_forward_ordinals: XamShowSigninUI, "
    "XamShowKeyboardUI, XamShowMessageBoxUI, XamShowDeviceSelectorUI...) "
    "go straight to the real xam.xex, which shows the console's own, "
    "instead of Xenia's or Basically360's windows.",
    "Kernel");
DEFINE_string(b360_xam_lle_forward_ordinals,
              "2BC,2BD,2BE,2BF,2C1,2CA,2CB,2CF,2D5,2DC",
              "Basically360: with b360_xam_lle_forward, the xam ordinals (hex, "
              "comma-separated) of the title's imports that go to the real "
              "xam.xex - by default XamShowSigninUI(Ex/p), XamShowFriendsUI, "
              "XamShowKeyboardUI, XamShowMessageBoxUI(Ex), "
              "XamShowDeviceSelectorUI, XamShowCreateProfileUI and "
              "XamShowGamerCardUIForXUID.",
              "Kernel");
DEFINE_string(
    b360_xam_lle_forward_dash_ordinals,
    "2C0,2CC,2CE,2D6,2E4,2E9,301,305,306,624,6A4,7D6,B38,B39",
    "Basically360: with b360_xam_lle_forward, more xam ordinals (hex, "
    "comma-separated) that go to the real xam.xex when the title is the 360 "
    "dashboard (FFFE07D1) - by default the rest of its system screens "
    "(messages, composing a message, friend requests, the party and party "
    "invites, video chat, joining a session, friends of friends, beacons, "
    "posting to social sites, the avatar creator...), so none of its windows "
    "are Basically360's. Never the payment, Marketplace, Gold, Live sign-up, "
    "terms of use or two-factor ones (2D1, 2E8, 3BE, 543, 59C, 6A5, 6A8).",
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
DEFINE_string(b360_xam_lle_patches, "",
              "Basically360: words written into the loaded xam.xex before the "
              "calls - \"address=word\" (hex), or \"address=ret:value\" for "
              "li r3,value; blr (a routine made to return at once).",
              "Kernel");
DEFINE_double(b360_xam_title_level, 0.45,
              "Basically360: how bright the title stays behind xam's windows "
              "(0-1). xam's own 0.22 is for the console, which multiplies in "
              "linear light (about 0.45-0.5 on the screen; recordings of one "
              "give the same) - here it's the picture's values as they are, "
              "which 0.22 leaves nearly black. 0.22: xam's own.",
              "Kernel");
DEFINE_string(b360_xam_lle_hooks, "",
              "Basically360 (diagnostics): routines in the console's system "
              "apps (and the dashboard: \"dash\") logged each time they're "
              "entered, with their first arguments and caller - "
              "\"app@address\" items (hex, comma-separated, e.g. "
              "signin@901183e0,hud@913f0000,dash@921c3090). Each "
              "routine must start with mflr r12.",
              "Kernel");
DEFINE_string(b360_xam_lle_later, "",
              "Basically360 (testing): like b360_xam_lle_calls, but run on "
              "their own thread once the title has started, without holding "
              "it up (\"~ms\" waits between them). Arguments may also be "
              "w=text (a pointer to that text, UTF-16) or b=size (a pointer "
              "to that many zero bytes).",
              "Kernel");
DEFINE_bool(b360_xam_lle_sys_ui, true,
            "Basically360: with b360_xam_lle, tell the title XN_SYS_UI when "
            "one of xam.xex's own screens (message box, Sign In, keyboard, "
            "Guide) comes up or goes away, as the console does. Blades waits "
            "for it after a message box.",
            "Kernel");
DEFINE_bool(b360_xam_lle_guide, false,
            "Basically360: with b360_xam_lle, also call xam.xex's "
            "XamShowGuideUI when the Guide button goes down (always on with "
            "b360_console_windows: the HUD doesn't open it by itself in "
            "Xenia - Chris, 9 Dec; it's skipped if one of xam's screens is "
            "already up, or comes up by itself within 300 ms).",
            "Kernel");
DEFINE_string(b360_dump_threads, "",
              "Basically360 (diagnostics): times (ms after the console's xam "
              "starts, comma-separated) at which every guest thread's place "
              "is logged - its LR and the return addresses up its stack.",
              "Kernel");
DEFINE_string(b360_test_input, "",
              "Basically360 (testing): controller presses played to player 1 "
              "as if from a real controller - \"ms:button\" items, ms counted "
              "from when the console's xam.xex starts (buttons A B X Y UP DOWN "
              "LEFT RIGHT START BACK LB RB GUIDE), e.g. "
              "\"20000:DOWN,21000:A\". With it set, player 1's controller "
              "counts as connected.",
              "Kernel");

namespace xe {
namespace kernel {
namespace xam {
namespace b360 {

namespace {

void TestInputStart();
void StartThreadDumps();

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

// How bright the title stays behind xam's windows (b360_xam_title_level): the
// one constant its drawing loop (816CE108, 816CEB3C) takes it from.
void ApplyTitleLevel() {
  constexpr uint32_t kAddress = 0x815FA6BC;
  constexpr uint32_t kExpected = 0x3E6147AE;  // 0.22f
  const float level = float(std::clamp(cvars::b360_xam_title_level, 0.0, 1.0));
  auto memory = kernel_state()->memory();
  auto heap = memory->LookupHeap(kAddress);
  auto p = memory->TranslateVirtual<uint8_t*>(kAddress);
  if (!heap || xe::load_and_swap<uint32_t>(p) != kExpected) {
    XELOGW(
        "Basically360 xam: not the 17559 xam the title's level behind its "
        "windows is known for - left as it is");
    return;
  }
  const uint32_t page = heap->page_size();
  heap->Protect(kAddress & ~(page - 1), page,
                kMemoryProtectRead | kMemoryProtectWrite);
  xe::store_and_swap<float>(p, level);
}

// The real xam.xex's code for the ordinals of --b360_xam_lle_hle_exports
// replaced by Xenia's HLE export: its first words become the same "sc 2; blr"
// extern thunk an import of it gets, so xam's own calls (and the system apps'
// imports, which point at it) reach Xenia's implementation.
// The real XamEnumerate's first four instructions, moved (a relative branch
// among them re-aimed), then a branch on into the rest of it - put in the
// dead body (past its first 16 bytes) of another routine Xenia's code
// replaces, so it's inside xam's image. Built before anything is replaced.
uint32_t enumerate_fallback_ = 0;
bool console_avatars_ = false;
uint32_t message_box_ = 0;
uint32_t message_box_ex_ = 0;
uint32_t xmsg_fallback_ = 0;

bool MoveInstruction(uint32_t word, uint32_t from, uint32_t to, uint32_t* out) {
  const uint32_t op = word >> 26;
  if (op == 18 && !(word & 2)) {  // b/bl, relative
    int32_t li = int32_t(word & 0x03FFFFFC);
    if (li & 0x02000000) {
      li |= int32_t(0xFC000000);
    }
    const int64_t target = int64_t(from) + li;
    const int64_t d = target - int64_t(to);
    if (d < -0x2000000 || d >= 0x2000000) {
      return false;
    }
    *out = (word & 0xFC000003) | (uint32_t(d) & 0x03FFFFFC);
    return true;
  }
  if (op == 16 && !(word & 2)) {  // bc, relative: too short a reach to move
    return false;
  }
  *out = word;
  return true;
}

// The console's own code for a routine whose place Xenia's code takes
// (b360_xam_lle_hle_exports), still to be had for the calls Xenia leaves to
// it: its first four instructions moved into the body of another replaced
// routine (past its first 16 bytes, 20 bytes without a blr - never run now),
// then a branch back to the rest. 0 if there's no room.
uint32_t BuildFallback(uint16_t target, const char* name,
                       const std::vector<uint16_t>& replaced,
                       std::vector<uint32_t>* used) {
  auto memory = kernel_state()->memory();
  const uint32_t routine = module_->GetProcAddressByOrdinal(target);
  if (!routine) {
    return 0;
  }
  uint32_t space = 0;
  for (uint16_t ordinal : replaced) {
    if (ordinal == target) {
      continue;
    }
    const uint32_t a = module_->GetProcAddressByOrdinal(ordinal);
    if (!a || std::find(used->begin(), used->end(), a) != used->end()) {
      continue;
    }
    bool ok = true;
    for (uint32_t i = 0; i < 9; ++i) {  // its +0..+36: no blr before the end
      const uint32_t w = xe::load_and_swap<uint32_t>(
          memory->TranslateVirtual<uint8_t*>(a + i * 4));
      if (w == 0x4E800020) {
        ok = false;
      }
    }
    if (ok) {
      used->push_back(a);
      space = a + 16;
      break;
    }
  }
  if (!space) {
    XELOGW("Basically360 xam: no room for {}'s own code", name);
    return 0;
  }
  uint32_t words[5];
  for (uint32_t i = 0; i < 4; ++i) {
    const uint32_t w = xe::load_and_swap<uint32_t>(
        memory->TranslateVirtual<uint8_t*>(routine + i * 4));
    if (!MoveInstruction(w, routine + i * 4, space + i * 4, &words[i])) {
      XELOGW("Basically360 xam: {}'s start can't be moved", name);
      return 0;
    }
  }
  const int32_t back = int32_t((routine + 16) - (space + 16));
  words[4] = 0x48000000 | (uint32_t(back) & 0x03FFFFFC);  // b routine+16
  if (auto heap = memory->LookupHeap(space)) {
    const uint32_t page = heap->page_size();
    heap->Protect(space & ~(page - 1), page * 2,
                  kMemoryProtectRead | kMemoryProtectWrite);
  }
  for (uint32_t i = 0; i < 5; ++i) {
    xe::store_and_swap<uint32_t>(
        memory->TranslateVirtual<uint8_t*>(space + i * 4), words[i]);
  }
  XELOGI("Basically360 xam: {}'s own code for xam's calls at {:08X}", name,
         space);
  return space;
}

void ApplyHleExports() {
  auto memory = kernel_state()->memory();
  auto processor = kernel_state()->processor();
  auto xex = module_->xex_module();
  {
    std::vector<uint16_t> replaced;
    bool enumerate = false, xmsg = false;
    for (auto& item : xe::utf8::split(cvars::b360_xam_lle_hle_exports, ",")) {
      uint32_t ordinal = 0;
      if (ParseHex(Trim(item), &ordinal) && ordinal <= 0xFFFF) {
        replaced.push_back(uint16_t(ordinal));
        enumerate |= ordinal == 0x250;
        xmsg |= ordinal == 0x1F4;
      }
    }
    std::vector<uint32_t> used;
    if (enumerate) {
      enumerate_fallback_ =
          BuildFallback(0x250, "XamEnumerate", replaced, &used);
    }
    if (xmsg) {
      xmsg_fallback_ =
          BuildFallback(0x1F4, "XMsgInProcessCall", replaced, &used);
    }
  }
  for (auto& item : xe::utf8::split(cvars::b360_xam_lle_hle_exports, ",")) {
    uint32_t ordinal = 0;
    if (!ParseHex(Trim(item), &ordinal) || ordinal > 0xFFFF) {
      continue;
    }
    if (ordinal == 0x1F4 && !xmsg_fallback_) {
      // (its own code is still needed for nearly every message)
      XELOGW("Basically360 xam: XMsgInProcessCall left as it is");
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
int RunCalls(const std::string& list) {
  auto thread = XThread::GetCurrentThread();
  auto processor = kernel_state()->processor();
  for (auto& item : xe::utf8::split(list, ",")) {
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
      const auto part = Trim(parts[i]);
      if (part == "h") {
        // xam's own module handle (as its DllMain gets it).
        a = module_->hmodule_ptr();
      } else if (part.size() >= 2 && part[1] == '=' && part[0] == 'a') {
        // a=one|two: an array of pointers to UTF-16 copies of the texts.
        auto memory = kernel_state()->memory();
        auto texts = xe::utf8::split(part.substr(2), "|");
        a = memory->SystemHeapAlloc(uint32_t(texts.size() + 1) * 4);
        auto list = memory->TranslateVirtual<uint8_t*>(a);
        for (size_t k = 0; k < texts.size(); ++k) {
          const std::u16string text = xe::to_utf16(std::string(texts[k]));
          const uint32_t t =
              memory->SystemHeapAlloc(uint32_t(text.size() + 1) * 2);
          auto tp = memory->TranslateVirtual<uint8_t*>(t);
          for (size_t c = 0; c <= text.size(); ++c) {
            xe::store_and_swap<uint16_t>(tp + c * 2,
                                         c < text.size() ? text[c] : 0);
          }
          xe::store_and_swap<uint32_t>(list + k * 4, t);
        }
      } else if (part.size() >= 2 && part[1] == '=' &&
                 (part[0] == 'w' || part[0] == 'b')) {
        // w=text: a UTF-16 (big-endian) copy of the text; b=size: zeros.
        auto memory = kernel_state()->memory();
        if (part[0] == 'w') {
          const std::u16string text = xe::to_utf16(std::string(part.substr(2)));
          a = memory->SystemHeapAlloc(uint32_t(text.size() + 1) * 2);
          auto p = memory->TranslateVirtual<uint8_t*>(a);
          for (size_t k = 0; k <= text.size(); ++k) {
            xe::store_and_swap<uint16_t>(p + k * 2,
                                         k < text.size() ? text[k] : 0);
          }
        } else {
          uint32_t size = 0;
          ParseHex(part.substr(2), &size);
          size = std::max<uint32_t>(size, 4);
          a = memory->SystemHeapAlloc(size);
          std::memset(memory->TranslateVirtual<uint8_t*>(a), 0, size);
        }
      } else {
        // (Up to 64 bits - a XUID, say.)
        args.push_back(std::strtoull(std::string(part).c_str(), nullptr, 16));
        continue;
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

// xam.xex 17559's start-up routines (its UI thread, skin, fonts, the HUD and
// its tasks), run in place of its DllMain, and the patch that lets them run
// outside one of its tasks (its "should this task stop?" check, 0x816B7FB0,
// answers no).
constexpr char kConsoleWindowsCalls[] =
    "816e6618!,8168b920!,816fed30!,816ff008!,81699df0:816fee80!,816ba650!,"
    "816c9ea0!,816a17b8!,816a95a0!,8167ed90!,816c0698!,816a45f8!,816db788!,"
    "816f44d0!,81696808!,81696280!,81710d18!,81778f68!,816bb468!,"
    "816bde90:1!,816e0400:815f4c04:815f4c18!,816cebd8!,816e6870!,~3000";
// The list before 816E6870 (xam's title memory heap, which it makes when it
// starts a title - Xenia starts them itself, so the heap was never made and
// every message box xam was asked for answered "out of memory", 0xE: NXE's
// boxes never showed). A config that was written with it gets the new one.
constexpr char kOldConsoleWindowsCalls[] =
    "816e6618!,8168b920!,816fed30!,816ff008!,81699df0:816fee80!,816ba650!,"
    "816c9ea0!,816a17b8!,816a95a0!,8167ed90!,816c0698!,816a45f8!,816db788!,"
    "816f44d0!,81696808!,81696280!,81710d18!,81778f68!,816bb468!,"
    "816bde90:1!,816e0400:815f4c04:815f4c18!,816cebd8!,~3000";
constexpr char kConsoleWindowsPatches[] = "816b7fb0=ret:0";
// The ordinals the console's xam runs Xenia's own code for, with its windows:
// the controller reads (190, 191, 198, 2AD) and the signed-in profile - its
// XUID, gamertag, name, sign-in state and info, profile settings (gamerscore,
// gamerpic key, motto...), its tiles (the gamerpic), the games played and
// their achievements and avatar awards, and XamEnumerate for those (xam's own
// enumerators still go to its own code) - which xam would read from its own
// profile store, empty here (Xenia keeps profiles as folders) - and its Live
// status (user flags, membership tier, online enabled, online XUID: with
// b360_local_live a local profile counts as a Live one, fed locally). And the
// games' names (481, which 2B6 goes on to): xam asks Xbox LIVE for the ones it
// doesn't have, and without an answer its thread for them never rests.
constexpr char kConsoleWindowsHleExports[] =
    "190,191,198,2AD,20A,20C,20E,210,211,219,227,22A,2EE,2EF,2F3,2FC,250,"
    "216,217,21B,21C,221,222,4F0,1F4,838,839,802,481";
// earlier defaults (a config keeps whichever it was written with): taken as
// not set
constexpr const char* kOldHleExportsList[] = {
    "190,191,198,2AD",
    "190,191,198,2AD,20A,20C,20E,210,211,219,227,22A,2EE,2EF,2F3,2FC,250",
    "190,191,198,2AD,20A,20C,20E,210,211,219,227,22A,2EE,2EF,2F3,2FC,250,"
    "216,217,21B,21C,221,222,4F0",
    "190,191,198,2AD,20A,20C,20E,210,211,219,227,22A,2EE,2EF,2F3,2FC,250,"
    "216,217,21B,21C,221,222,4F0,1F4",
    "190,191,198,2AD,20A,20C,20E,210,211,219,227,22A,2EE,2EF,2F3,2FC,250,"
    "216,217,21B,21C,221,222,4F0,1F4,838,839",
    "190,191,198,2AD,20A,20C,20E,210,211,219,227,22A,2EE,2EF,2F3,2FC,250,"
    "216,217,21B,21C,221,222,4F0,1F4,802",
    "190,191,198,2AD,20A,20C,20E,210,211,219,227,22A,2EE,2EF,2F3,2FC,250,"
    "216,217,21B,21C,221,222,4F0,1F4,838,839,802"};
// The title's system screens that go to the console's own xam with its
// windows - the defaults (Sign In, the keyboard, message boxes, the device
// selector, creating a profile, a gamer card by XUID) and (Chris, 9 Dec: "the
// profile window still opens basically360's window") the dashboard's own
// gamer card (2C4), achievements (2C5), games (2D0), passcode checks (2D8,
// 46D), options (4ED) and creating a profile (5D9). Never the payment,
// Marketplace or Gold ones.
constexpr char kConsoleWindowsForward[] =
    "2BC,2BD,2BE,2BF,2C1,2C4,2C5,2CA,2CB,2CF,2D0,2D5,2D8,2DC,46D,4ED,5D9";
constexpr char kOldForward[] = "2BC,2BD,2BE,2BF,2C1,2CA,2CB,2CF,2D5,2DC";

void ApplyConsoleWindowsPreset() {
  if (!cvars::b360_console_windows) {
    return;
  }
  OVERRIDE_bool(b360_xam_lle, true);
  OVERRIDE_bool(b360_xam_lle_forward, true);
  if (cvars::b360_xam_lle_calls.empty() ||
      cvars::b360_xam_lle_calls == kOldConsoleWindowsCalls) {
    OVERRIDE_string(b360_xam_lle_calls, kConsoleWindowsCalls);
  }
  if (cvars::b360_xam_lle_patches.empty()) {
    OVERRIDE_string(b360_xam_lle_patches, kConsoleWindowsPatches);
  }
  // (the config keeps the old default once it's been written: that's taken as
  // not set)
  bool old_exports = cvars::b360_xam_lle_hle_exports.empty();
  for (const char* old : kOldHleExportsList) {
    old_exports |= cvars::b360_xam_lle_hle_exports == old;
  }
  if (old_exports) {
    OVERRIDE_string(b360_xam_lle_hle_exports, kConsoleWindowsHleExports);
  }
  if (cvars::b360_xam_lle_forward_ordinals.empty() ||
      cvars::b360_xam_lle_forward_ordinals == kOldForward) {
    OVERRIDE_string(b360_xam_lle_forward_ordinals, kConsoleWindowsForward);
  }
  XELOGI("Basically360: the console's own system windows are on");
}

bool XamLleLoaded() { return loaded_.load(); }

bool XamLleUiActive() {
  if (!loaded_.load()) {
    return false;
  }
  // xam 17559's own XamIsUIActive (0x816C7D78): the word at 0x81AA2188.
  const uint32_t active = xe::load_and_swap<uint32_t>(
      kernel_state()->memory()->TranslateVirtual<uint8_t*>(0x81AA2188));
  // (Logged when it changes: a screen of xam's that never lets go of the keys
  // shows up here.)
  static std::atomic<uint32_t> last_active{0};
  if (last_active.exchange(active) != active) {
    XELOGI("Basically360 xam: UI active word {:08X}", active);
  }
  return active != 0;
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

bool XamLleCallerIsSysApp() {
  if (!loaded_.load()) {
    return false;
  }
  XThread* thread = XThread::GetCurrentThread();
  if (!thread) {
    return false;
  }
  const uint32_t lr = uint32_t(thread->thread_state()->context()->lr);
  return lr >= 0x90000000u && lr < 0x92000000u;
}

uint32_t XamLleExport(uint16_t ordinal) {
  if (!loaded_.load() || !module_) {
    return 0;
  }
  return module_->GetProcAddressByOrdinal(ordinal);
}

namespace {

// Tracing the system apps' calls into the real xam.xex, without running guest
// code from a host handler: each traced import goes through a small stub in
// the tail padding of xam's last code page -
//   mflr r12 / bl log / mtlr r12 / lis r11 / ori r11 / mtctr r11 / bctr
//   log: sc 2 / blr     (an extern whose handler logs the call)
// so the export then runs as if called directly.
constexpr uint32_t kTraceStubStart = 0x81A76B00;
constexpr uint32_t kTraceStubEnd = 0x81A80000;
constexpr uint32_t kTraceStubSize = 0x24;
constexpr size_t kTraceSlots = 512;
struct TraceSlot {
  uint16_t ordinal;
  std::string name;
};
std::vector<TraceSlot> trace_slots_;
std::mutex trace_mutex_;

void TraceLog(size_t slot, cpu::ppc::PPCContext* context) {
  const TraceSlot& entry = trace_slots_[slot];
  XELOGI(
      "B360 sysapp {:08X} -> xam {} ({:03X}) ({:08X}, {:08X}, {:08X}, "
      "{:08X})",
      uint32_t(context->r[12]), entry.name, entry.ordinal,
      uint32_t(context->r[3]), uint32_t(context->r[4]), uint32_t(context->r[5]),
      uint32_t(context->r[6]));
}

template <size_t... I>
constexpr std::array<cpu::GuestFunction::ExternHandler, sizeof...(I)>
MakeTraceHandlers(std::index_sequence<I...>) {
  return {{[](cpu::ppc::PPCContext* context, KernelState*) {
    TraceLog(I, context);
  }...}};
}
const auto kTraceHandlers =
    MakeTraceHandlers(std::make_index_sequence<kTraceSlots>());

uint32_t TraceStub(uint16_t ordinal, uint32_t address) {
  std::lock_guard<std::mutex> lock(trace_mutex_);
  for (size_t i = 0; i < trace_slots_.size(); ++i) {
    if (trace_slots_[i].ordinal == ordinal) {
      return kTraceStubStart + uint32_t(i) * kTraceStubSize;
    }
  }
  const size_t slot = trace_slots_.size();
  const uint32_t stub = kTraceStubStart + uint32_t(slot) * kTraceStubSize;
  if (slot >= kTraceSlots || stub + kTraceStubSize > kTraceStubEnd) {
    return 0;
  }
  auto processor = kernel_state()->processor();
  std::string name = fmt::format("{:03X}", ordinal);
  if (auto hle = processor->export_resolver()->GetExportByOrdinal("xam.xex",
                                                                  ordinal)) {
    name = hle->name;
  }
  if (cvars::b360_xam_lle_trace_sysapps == "noxui" &&
      (name.compare(0, 3, "Xui") == 0 || name.compare(0, 3, "XUI") == 0)) {
    return 0;
  }
  auto memory = kernel_state()->memory();
  if (auto heap = memory->LookupHeap(stub)) {
    const uint32_t page = heap->page_size();
    heap->Protect(stub & ~(page - 1), page,
                  kMemoryProtectRead | kMemoryProtectWrite);
    if (((stub + kTraceStubSize - 1) & ~(page - 1)) != (stub & ~(page - 1))) {
      heap->Protect((stub + kTraceStubSize - 1) & ~(page - 1), page,
                    kMemoryProtectRead | kMemoryProtectWrite);
    }
  }
  auto p = memory->TranslateVirtual<uint8_t*>(stub);
  const uint32_t words[9] = {
      0x7D8802A6,                       // mflr r12
      0x48000019,                       // bl +0x18 (log)
      0x7D8803A6,                       // mtlr r12
      0x3D600000 | (address >> 16),     // lis r11, hi
      0x616B0000 | (address & 0xFFFF),  // ori r11, r11, lo
      0x7D6903A6,                       // mtctr r11
      0x4E800420,                       // bctr
      0x44000042,                       // log: sc 2
      0x4E800020,                       // blr
  };
  for (int i = 0; i < 9; ++i) {
    xe::store_and_swap<uint32_t>(p + i * 4, words[i]);
  }
  cpu::Function* function = nullptr;
  auto status = module_->xex_module()->DeclareFunction(stub + 0x1C, &function);
  if (!function) {
    return 0;
  }
  function->set_end_address(stub + 0x20);
  function->set_name("b360_trace_" + name);
  static_cast<cpu::GuestFunction*>(function)->SetupExtern(kTraceHandlers[slot],
                                                          nullptr);
  if (status == cpu::Symbol::Status::kNew) {
    function->set_status(cpu::Symbol::Status::kDeclared);
  }
  trace_slots_.push_back({ordinal, name});
  return stub;
}

}  // namespace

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
  // (The Guide's Friends app isn't on the flash: it's one of the online
  // modules, bound to the console's "SAP" partition.)
  const bool on_flash =
      lower.compare(0, kFlash.size(), kFlash) == 0 ||
      utf8::find_base_name_from_guest_path(lower).compare(0, kFlashName.size(),
                                                          kFlashName) == 0 ||
      IsOnlineSystemApp(utf8::find_name_from_guest_path(lower));
  if (!on_flash) {
    return 0;
  }
  // XMsgStartIORequest is always Xenia's: it answers the few requests that are
  // the dashboard's and hands the rest on to the real xam.
  if (ordinal == 0x1F7) {
    return 0;
  }
  // With Basically360's friends and messages, XamUserCheckPrivilege too (to the
  // real xam nobody is on Xbox LIVE, so nobody may write a message) and
  // XamShowVoiceMailUI (there's no sending voice or pictures).
  if ((ordinal == 0x212 || ordinal == 0x2C3) && cvars::b360_local_live) {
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
  uint32_t address = module_->GetProcAddressByOrdinal(ordinal);
  if (address && !cvars::b360_xam_lle_trace_sysapps.empty()) {
    if (uint32_t stub = TraceStub(ordinal, address)) {
      address = stub;
    }
  }
  static std::atomic<uint32_t> logged{0};
  if (logged.fetch_add(1) < 4) {
    XELOGI("Basically360 xam: system app import {:03X} -> {:08X}", ordinal,
           address);
  }
  return address;
}

namespace {
std::vector<uint16_t> ParseOrdinals(const std::string& text) {
  std::vector<uint16_t> list;
  for (auto& item : xe::utf8::split(text, ",")) {
    uint32_t ordinal = 0;
    if (ParseHex(Trim(item), &ordinal) && ordinal <= 0xFFFF) {
      list.push_back(uint16_t(ordinal));
    }
  }
  return list;
}
}  // namespace

uint32_t XamLleTitleImport(uint16_t ordinal, uint32_t title_id) {
  if (!cvars::b360_xam_lle_forward || !loaded_.load() || !module_) {
    return 0;
  }
  // Never these, whatever the lists say: payment, Marketplace, Gold, Live
  // sign-up, terms of use, two-factor.
  static const uint16_t kNever[] = {0x2D1, 0x2DA, 0x2E7, 0x2E8, 0x2C7,
                                    0x3BE, 0x543, 0x59C, 0x6A5, 0x6A7,
                                    0x6A8, 0x6A9, 0xB3A, 0xB3B};
  for (auto n : kNever) {
    if (n == ordinal) {
      return 0;
    }
  }
  static const std::vector<uint16_t> forward =
      ParseOrdinals(cvars::b360_xam_lle_forward_ordinals);
  static const std::vector<uint16_t> forward_dash =
      ParseOrdinals(cvars::b360_xam_lle_forward_dash_ordinals);
  bool listed = false;
  for (auto f : forward) {
    listed |= f == ordinal;
  }
  if (title_id == 0xFFFE07D1) {
    for (auto f : forward_dash) {
      listed |= f == ordinal;
    }
    // The dashboard's avatar calls (XamAvatarInitialize/Shutdown,
    // GetManifest..., GetAssets(ResultSize), GenerateMipMaps, LoadAnimation,
    // GetMetadataRandom, ManifestGetBodyType) when the asset pack is there.
    static const uint16_t kAvatar[] = {0x5DC, 0x5DD, 0x5DE, 0x5DF, 0x5E0,
                                       0x5E1, 0x5E2, 0x5E7, 0x5EB, 0x5F1};
    if (console_avatars_) {
      for (auto a : kAvatar) {
        listed |= a == ordinal;
      }
    }
  }
  if (title_id == kAvatarEditorID && console_avatars_) {
    // The console's Avatar Editor: xam's own avatar engine (all of it, with
    // XamAvatarGetAssetIcon/Binary, SetCustomAsset and the asset enumerators),
    // the PNG decoder and encoder its pictures go through, text and currency
    // formatting, and the system screens the dashboard gets.
    // XamAvatarSetManifest, ValidateAvatarManifest and WriteGamerTileEx stay
    // Xenia's: they're about Xenia's profile.
    static const uint16_t kEditor[] = {
        0x1E5, 0x2BC, 0x2BD, 0x2BE, 0x2BF, 0x2C1, 0x2C4, 0x2C5, 0x2CA, 0x2CB,
        0x2CF, 0x2D0, 0x2D5, 0x2D8, 0x2DC, 0x46D, 0x4ED, 0x53B, 0x53C, 0x5D9,
        0x5DC, 0x5DD, 0x5DE, 0x5DF, 0x5E0, 0x5E1, 0x5E2, 0x5E3, 0x5E7, 0x5E8,
        0x5E9, 0x5EA, 0x5EB, 0x5F1, 0x5F3, 0x5F5, 0x5F7, 0x835, 0x836};
    for (auto e : kEditor) {
      listed |= e == ordinal;
    }
  }
  if (!listed) {
    return 0;
  }
  const uint32_t address = module_->GetProcAddressByOrdinal(ordinal);
  // XamShowMessageBoxUI(Ex): kept on Xenia's export, which passes each box
  // with buttons on to the real xam (XamLleMessageBox) - a box with none
  // (the dashboards' "keep the new display settings?") fails there at once,
  // and the dashboard then takes the new resolution back and asks again,
  // over and over.
  if (ordinal == 0x2CA || ordinal == 0x2DC) {
    (ordinal == 0x2CA ? message_box_ : message_box_ex_) = address;
    XELOGI(
        "Basically360 xam: the title's xam import {:03X} goes to the real "
        "xam ({:08X}) for boxes with buttons",
        ordinal, address);
    return 0;
  }
  XELOGI(
      "Basically360 xam: the title's xam import {:03X} goes to the real xam "
      "({:08X})",
      ordinal, address);
  return address;
}

uint32_t XamLleMessageBox(bool ex) {
  return ex ? message_box_ex_ : message_box_;
}

bool LoadXamLle() {
  static std::atomic<bool> tried{false};
  if (!cvars::b360_xam_lle || loaded_.load() || tried.load()) {
    return loaded_.load();
  }
  auto path = FindXam();
  if (path.empty() || !std::filesystem::exists(path)) {
    // (Asked again later, by StartXamLle, if it's too early to find it.)
    XELOGW(
        "Basically360 xam: no xam.xex to load (b360_xam_xex, or beside the "
        "title)");
    return false;
  }
  if (tried.exchange(true)) {
    return loaded_.load();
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
  ApplyHleExports();
  loaded_.store(true);
  XELOGI("Basically360 xam: {} loaded (entry {:08X}, not run)",
         xe::path_to_utf8(path), module_->entry_point());
  return true;
}

namespace {
// Guest code run on a new system-process thread (never from a host handler).
void RunGuestAsync(const char* name, std::function<void()> work) {
  auto thread = object_ref<XHostThread>(new XHostThread(
      kernel_state(), 256 * 1024, 0,
      [work]() {
        XThread::GetCurrentThread()->set_can_debugger_suspend(true);
        work();
        return 0;
      },
      kernel_state()->GetSystemProcess()));
  thread->set_name(name);
  thread->Create();
}
}  // namespace

void XamLleRunAsync(const char* name, std::function<void()> work) {
  RunGuestAsync(name, std::move(work));
}

void XamLleBroadcast(uint32_t id, uint32_t data) {
  kernel_state()->BroadcastNotification(id, data);
  const uint32_t broadcast = XamLleExport(0x28E);  // XNotifyBroadcast
  XThread* thread = XThread::GetCurrentThread();
  if (broadcast && thread) {
    uint64_t args[] = {id, data};
    kernel_state()->processor()->Execute(thread->thread_state(), broadcast,
                                         args, xe::countof(args));
  }
}

namespace {
bool GuideWatchOn() {
  return cvars::b360_xam_lle_guide || cvars::b360_console_windows;
}
}  // namespace

void XamLleGuideButton(uint32_t user_index) {
  if (!GuideWatchOn() || !loaded_.load() || !module_) {
    return;
  }
  // One of xam's screens already up (the Guide itself among them): xam reads
  // the buttons then, as on the console.
  if (XamLleUiActive()) {
    return;
  }
  // Not while one is still opening.
  static std::atomic<int64_t> last{0};
  const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now().time_since_epoch())
                          .count();
  if (now - last.load() < 700) {
    return;
  }
  last = now;
  const uint32_t show_guide = module_->GetProcAddressByOrdinal(0x304);
  if (!show_guide) {
    return;
  }
  XELOGI("Basically360 xam: Guide button (player {}) - XamShowGuideUI",
         user_index + 1);
  RunGuestAsync("Basically360 Guide", [show_guide, user_index] {
    // (If the HUD saw the button and opened it itself, leave it at that.)
    xe::threading::Sleep(std::chrono::milliseconds(300));
    if (XamLleUiActive()) {
      XELOGI("Basically360 xam: the HUD opened the Guide itself");
      return;
    }
    uint64_t args[1] = {user_index};
    uint64_t r = kernel_state()->processor()->Execute(
        XThread::GetCurrentThread()->thread_state(), show_guide, args, 1);
    XELOGI("Basically360 xam: XamShowGuideUI returned {:08X}", uint32_t(r));
  });
}

namespace {
// The Guide button, watched on the host (the dashboard and xam read keystrokes,
// which have no Guide key): each press opens the console's own Guide.
void StartGuideWatch() {
  if (!GuideWatchOn()) {
    return;
  }
  std::thread([]() {
    bool down[4] = {};
    for (;;) {
      std::this_thread::sleep_for(std::chrono::milliseconds(30));
      auto input_system = kernel_state()->emulator()->input_system();
      if (!input_system) {
        continue;
      }
      for (uint32_t user = 0; user < 4; ++user) {
        hid::X_INPUT_STATE state = {};
        uint16_t buttons = 0;
        {
          auto lock = input_system->lock();
          if (input_system->GetState(user, hid::X_INPUT_FLAG_GAMEPAD, &state) ==
              X_ERROR_SUCCESS) {
            buttons = state.gamepad.buttons;
          }
        }
        if (user == 0) {
          buttons |= XamLleTestButtons();
        }
        const bool now_down = (buttons & 0x0400) != 0;
        if (now_down && !down[user]) {
          XamLleGuideButton(user);
        }
        down[user] = now_down;
      }
    }
  }).detach();
}
// The console's own screens (its message boxes, Sign In, the keyboard, the
// Guide) mark themselves in xam's UI-active word, and xam tells only its own
// listeners. Titles listen through Xenia, so each change is passed on as
// XN_SYS_UI. Blades 6770 waits for XN_SYS_UI = false after a message box
// before it reads the answer, and took no more presses until it came.
void StartUiWatch() {
  if (!cvars::b360_xam_lle_sys_ui) {
    return;
  }
  std::thread([]() {
    bool was_active = false;
    for (;;) {
      std::this_thread::sleep_for(std::chrono::milliseconds(30));
      const bool active = XamLleUiActive();
      if (active == was_active) {
        continue;
      }
      was_active = active;
      XELOGI("Basically360 xam: XN_SYS_UI {}", active);
      kernel_state()->BroadcastNotification(kXNotificationSystemUI,
                                            active ? 1 : 0);
    }
  }).detach();
}
}  // namespace

void XamLleUseConsoleAvatars() { console_avatars_ = true; }

namespace {
// xam 17559's avatar app finds its pack (AvatarAssetPack.toc) by asking its
// system-file service, which knows the files of the System Extended partition
// through the "file system extension" devices xam layers over it at start -
// kernel file-system controls Xenia doesn't have. Xenia mounts the pack itself
// (AvatarAssetPack:), so the two steps are passed: the lookup (8196B8EC, a call
// to 816E8D40) and the mount of the package found (8196B754, a call to
// 816EFD80) answer 0, success. And the name the app reads the pack by ("%s:\%s"
// with the pointer at 81B4AF68, "AvatarAssetPack") is set by one of xam's C++
// static initializers (81A70E60), which run in its DllMain - not run here.
void ApplyAvatarPatches() {
  if (!console_avatars_) {
    return;
  }
  auto memory = kernel_state()->memory();
  struct Patch {
    uint32_t address, expected, word;
  };
  static const Patch kPatches[] = {
      {0x8196B8EC, 0x4BD7D455, 0x38600000},  // bl 816E8D40 -> li r3, 0
      {0x8196B754, 0x4BD8462D, 0x38600000},  // bl 816EFD80 -> li r3, 0
  };
  for (const auto& patch : kPatches) {
    auto p = memory->TranslateVirtual<uint8_t*>(patch.address);
    if (xe::load_and_swap<uint32_t>(p) != patch.expected) {
      XELOGW(
          "Basically360 xam: not the 17559 xam the avatar patches are for - "
          "the console's avatars are off");
      console_avatars_ = false;
      return;
    }
  }
  for (const auto& patch : kPatches) {
    if (auto heap = memory->LookupHeap(patch.address)) {
      const uint32_t page = heap->page_size();
      heap->Protect(patch.address & ~(page - 1), page,
                    kMemoryProtectRead | kMemoryProtectWrite);
    }
    xe::store_and_swap<uint32_t>(
        memory->TranslateVirtual<uint8_t*>(patch.address), patch.word);
  }
  // 81A70E60: lwz r11, [81A97478] ("\System??\AvatarAssetPack"); addi 10;
  // stw r11, [81B4AF68] - done here, as it would have done.
  const uint32_t name = xe::load_and_swap<uint32_t>(
      memory->TranslateVirtual<uint8_t*>(0x81A97478));
  xe::store_and_swap<uint32_t>(memory->TranslateVirtual<uint8_t*>(0x81B4AF68),
                               name + 10);
  XELOGI(
      "Basically360 xam: the dashboard's avatars go to the console's own "
      "avatar app, with the pack at AvatarAssetPack:");
}
}  // namespace

bool StartXamLle() {
  static std::atomic<bool> started{false};
  if (!cvars::b360_xam_lle || started.exchange(true)) {
    return loaded_.load();
  }
  if (!LoadXamLle()) {
    return false;
  }
  TestInputStart();
  StartThreadDumps();
  StartGuideWatch();
  StartUiWatch();

  // xam's \SystemRoot (huduiskin.xex, signin.xex...): the dashboard's folder,
  // as Xenia links it after the launch - needed now, before the title runs.
  if (auto exe = kernel_state()->GetExecutableModule()) {
    kernel_state()->file_system()->RegisterSymbolicLink(
        "\\SystemRoot", xe::utf8::find_base_guest_path(exe->path()));
  }
  // XboxHardwareInfo flag 0x200: xam sets up its graphics and its screens
  // only with it (a console with video) - Xenia's kernel doesn't set it.
  {
    auto info =
        kernel_state()->memory()->TranslateVirtual<uint8_t*>(0x801D0030);
    xe::store_and_swap<uint32_t>(info,
                                 xe::load_and_swap<uint32_t>(info) | 0x200);
  }

  ApplyTitleLevel();
  ApplyPatches();
  ApplyAvatarPatches();
  ApplyWindowTheme(module_.get());
  b360store::ApplyXam(module_->xex_module());

  if (!cvars::b360_xam_lle_calls.empty()) {
    auto done = std::make_shared<std::atomic<bool>>(false);
    auto thread = object_ref<XHostThread>(new XHostThread(
        kernel_state(), 256 * 1024, 0,
        [done]() {
          XThread::GetCurrentThread()->set_can_debugger_suspend(true);
          RunCalls(cvars::b360_xam_lle_calls);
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
  if (!cvars::b360_xam_lle_later.empty()) {
    RunGuestAsync("Basically360 xam later",
                  [] { RunCalls(cvars::b360_xam_lle_later); });
  }
  return true;
}

namespace {

// --- Hooks on system-app routines (b360_xam_lle_hooks) ---------------------
// The routine's first instruction (mflr r12) becomes a branch to a stub in the
// module's own code padding (after its last import thunk) -
//   mflr r12 / bl log / mtlr r12 / lis r11 / ori r11 / mtctr r11 / bctr
//   log: sc 2 / blr
// which jumps on to the routine's second instruction with r12 = LR, as the
// replaced mflr would have left it.
constexpr size_t kHookSlots = 128;
constexpr uint32_t kHookStubSize = 0x24;
struct HookSlot {
  std::string app;
  uint32_t address;
};
std::vector<HookSlot> hook_slots_;
std::mutex hook_mutex_;

void HookLog(size_t slot, cpu::ppc::PPCContext* context) {
  const HookSlot& entry = hook_slots_[slot];
  XThread* thread = XThread::GetCurrentThread();
  XELOGI(
      "B360 hook {}@{:08X} from {:08X} ({:08X}, {:08X}, {:08X}, {:08X}, "
      "{:08X}) thread {:08X}",
      entry.app, entry.address, uint32_t(context->r[12]),
      uint32_t(context->r[3]), uint32_t(context->r[4]), uint32_t(context->r[5]),
      uint32_t(context->r[6]), uint32_t(context->r[7]),
      thread ? thread->handle() : 0u);
}

template <size_t... I>
constexpr std::array<cpu::GuestFunction::ExternHandler, sizeof...(I)>
MakeHookHandlers(std::index_sequence<I...>) {
  return {{[](cpu::ppc::PPCContext* context, KernelState*) {
    HookLog(I, context);
  }...}};
}
const auto kHookHandlers =
    MakeHookHandlers(std::make_index_sequence<kHookSlots>());

std::string AppName(std::string_view module_name) {
  std::string name = utf8::lower_ascii(
      utf8::find_base_name_from_guest_path(std::string(module_name)));
  static const std::string_view kFlashName = "$flash_";
  if (name.compare(0, kFlashName.size(), kFlashName) == 0) {
    name = name.substr(kFlashName.size());
  }
  auto dot = name.rfind('.');
  if (dot != std::string::npos) {
    name = name.substr(0, dot);
  }
  return name;
}

// --- Scripted controller presses (b360_test_input) --------------------------
struct TestPress {
  uint32_t ms;
  uint16_t vk;
  uint16_t button;
  std::string name;
};
std::vector<TestPress> test_presses_;
std::chrono::steady_clock::time_point test_start_;
std::atomic<bool> test_started_{false};
std::mutex test_mutex_;
size_t test_next_ = 0;
int test_pending_up_ = -1;

void TestInputStart() {
  if (cvars::b360_test_input.empty() || test_started_.exchange(true)) {
    return;
  }
  struct Button {
    const char* name;
    uint16_t vk;
    uint16_t bit;
  };
  static const Button kButtons[] = {
      {"A", 0x5800, 0x1000},     {"B", 0x5801, 0x2000},
      {"X", 0x5802, 0x4000},     {"Y", 0x5803, 0x8000},
      {"RB", 0x5804, 0x0200},    {"LB", 0x5805, 0x0100},
      {"UP", 0x5810, 0x0001},    {"DOWN", 0x5811, 0x0002},
      {"LEFT", 0x5812, 0x0004},  {"RIGHT", 0x5813, 0x0008},
      {"START", 0x5814, 0x0010}, {"BACK", 0x5815, 0x0020},
      {"GUIDE", 0x0000, 0x0400},
  };
  for (auto& item : xe::utf8::split(cvars::b360_test_input, ",")) {
    auto colon = item.find(':');
    if (colon == std::string_view::npos) {
      continue;
    }
    const uint32_t ms = uint32_t(
        std::strtoul(std::string(item.substr(0, colon)).c_str(), nullptr, 10));
    std::string name =
        utf8::upper_ascii(std::string(Trim(item.substr(colon + 1))));
    for (auto& b : kButtons) {
      if (name == b.name) {
        test_presses_.push_back({ms, b.vk, b.bit, name});
      }
    }
  }
  std::sort(test_presses_.begin(), test_presses_.end(),
            [](const TestPress& a, const TestPress& b) { return a.ms < b.ms; });
  test_start_ = std::chrono::steady_clock::now();
  XELOGI("Basically360 test input: {} presses", test_presses_.size());
}

uint32_t TestNowMs() {
  return uint32_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now() - test_start_)
                      .count());
}

}  // namespace

namespace {
void DumpThreads(uint32_t at_ms) {
  auto memory = kernel_state()->memory();
  auto valid = [](uint32_t a) {
    return a >= 0x70000000u && a < 0x7F000000u && !(a & 3);
  };
  auto threads = kernel_state()->ThreadsUnlocked();
  XELOGI("B360 threads at {} ms: {}", at_ms, threads.size());
  for (XThread* thread : threads) {
    if (!thread->is_guest_thread() || !thread->thread_state()) {
      continue;
    }
    auto ctx = thread->thread_state()->context();
    std::string chain;
    uint32_t sp = uint32_t(ctx->r[1]);
    for (int i = 0; i < 16 && valid(sp); ++i) {
      const uint32_t back =
          xe::load_and_swap<uint32_t>(memory->TranslateVirtual<uint8_t*>(sp));
      if (!valid(back) || back <= sp) {
        break;
      }
      const uint32_t lr = xe::load_and_swap<uint32_t>(
          memory->TranslateVirtual<uint8_t*>(back - 8));
      chain += fmt::format(" {:08X}", lr);
      sp = back;
    }
    XELOGI("B360 thread {:08X} '{}' lr {:08X} r1 {:08X} r3 {:08X} :{}",
           thread->handle(), thread->thread_name(), uint32_t(ctx->lr),
           uint32_t(ctx->r[1]), uint32_t(ctx->r[3]), chain);
  }
}

void StartThreadDumps() {
  if (cvars::b360_dump_threads.empty()) {
    return;
  }
  std::vector<uint32_t> times;
  for (auto& item : xe::utf8::split(cvars::b360_dump_threads, ",")) {
    times.push_back(
        uint32_t(std::strtoul(std::string(Trim(item)).c_str(), nullptr, 10)));
  }
  std::sort(times.begin(), times.end());
  std::thread([times]() {
    const auto start = std::chrono::steady_clock::now();
    for (uint32_t t : times) {
      std::this_thread::sleep_until(start + std::chrono::milliseconds(t));
      DumpThreads(t);
    }
  }).detach();
}
}  // namespace

void XamLleHookModule(cpu::XexModule* module) {
  if (cvars::b360_xam_lle_hooks.empty() || !module) {
    return;
  }
  const uint32_t base = module->base_address();
  const uint32_t size = module->image_size();
  const std::string app = AppName(module->name());
  const bool is_xam = base == 0x815F0000u && app == "xam";
  // System apps at 0x90000000-0x91FFFFFF, the dashboard's dash.xex at
  // 0x92000000 (app "dash").
  if ((base < 0x90000000u || base >= 0x94000000u || !size) && !is_xam) {
    return;
  }
  std::vector<uint32_t> wanted;
  for (auto& item : xe::utf8::split(cvars::b360_xam_lle_hooks, ",")) {
    auto at = item.find('@');
    if (at == std::string_view::npos) {
      continue;
    }
    if (utf8::lower_ascii(std::string(Trim(item.substr(0, at)))) != app) {
      continue;
    }
    uint32_t address = 0;
    if (ParseHex(Trim(item.substr(at + 1)), &address) && address >= base &&
        address < base + size) {
      wanted.push_back(address);
    }
  }
  if (wanted.empty()) {
    return;
  }
  auto memory = kernel_state()->memory();
  auto word = [&](uint32_t a) {
    return xe::load_and_swap<uint32_t>(memory->TranslateVirtual<uint8_t*>(a));
  };
  // The stubs' room: the zeros after the last import thunk (Xenia writes
  // each as sc 2 / blr / nop / nop).
  uint32_t room = 0, room_end = 0;
  for (uint32_t a = base + 16; a + 4 <= base + size; a += 4) {
    if (word(a) == 0 && word(a - 4) == 0x60000000 &&
        word(a - 8) == 0x60000000 && word(a - 12) == 0x4E800020 &&
        word(a - 16) == 0x44000042) {
      uint32_t e = a;
      while (e + 4 <= base + size && word(e) == 0) {
        e += 4;
      }
      if (e - a > room_end - room) {
        room = a;
        room_end = e;
      }
    }
  }
  room = (room + 0x1F) & ~0xFu;
  if (room_end <= room && !is_xam) {
    // No padding after the import thunks (the dashboard's are followed by
    // data): the zeros between the end of a code section (its PE header's
    // virtual size) and the next section.
    room = room_end = 0;
    auto byte_at = [&](uint32_t a) {
      return *memory->TranslateVirtual<uint8_t*>(a);
    };
    auto le32 = [&](uint32_t a) {
      return uint32_t(byte_at(a)) | uint32_t(byte_at(a + 1)) << 8 |
             uint32_t(byte_at(a + 2)) << 16 | uint32_t(byte_at(a + 3)) << 24;
    };
    auto le16 = [&](uint32_t a) {
      return uint32_t(byte_at(a)) | uint32_t(byte_at(a + 1)) << 8;
    };
    const uint32_t pe = base + le32(base + 0x3C);
    if (pe + 0x18 < base + size && le32(pe) == 0x00004550) {  // "PE\0\0"
      const uint32_t count = le16(pe + 6);
      const uint32_t table = pe + 0x18 + le16(pe + 0x14);
      for (uint32_t i = 0; i < count && table + i * 40 + 40 <= base + size;
           ++i) {
        const uint32_t entry = table + i * 40;
        const uint32_t va = le32(entry + 12), vsize = le32(entry + 8);
        if (!(le32(entry + 36) & 0x20)) {  // IMAGE_SCN_CNT_CODE
          continue;
        }
        const uint32_t start = (base + va + vsize + 0xF) & ~0xFu;
        uint32_t end = base + size;
        for (uint32_t j = 0; j < count; ++j) {
          const uint32_t other = base + le32(table + j * 40 + 12);
          if (other >= start && other < end) {
            end = other;
          }
        }
        uint32_t zeros = start;
        while (zeros + 4 <= end && word(zeros) == 0) {
          zeros += 4;
        }
        if (zeros - start > room_end - room) {
          room = start;
          room_end = zeros;
        }
      }
    }
  }
  if (is_xam) {
    // xam.xex's last code page's padding, above the trace stubs.
    room = 0x81A7C000u;
    room_end = 0x81A80000u;
  }
  if (!room || room_end <= room) {
    XELOGW("Basically360 hooks: no room for stubs in {}", app);
    return;
  }
  std::lock_guard<std::mutex> lock(hook_mutex_);
  uint32_t stub = room;
  for (uint32_t address : wanted) {
    if (stub + kHookStubSize > room_end) {
      XELOGW("Basically360 hooks: out of room in {}", app);
      break;
    }
    if (word(address) != 0x7D8802A6) {
      XELOGW("Basically360 hooks: {}@{:08X} doesn't start with mflr r12", app,
             address);
      continue;
    }
    size_t slot = hook_slots_.size();
    for (size_t i = 0; i < hook_slots_.size(); ++i) {
      if (hook_slots_[i].app == app && hook_slots_[i].address == address) {
        slot = i;
      }
    }
    if (slot == hook_slots_.size()) {
      if (slot >= kHookSlots) {
        break;
      }
      hook_slots_.push_back({app, address});
    }
    const uint32_t target = address + 4;
    const uint32_t words[9] = {
        0x7D8802A6,                      // mflr r12
        0x48000019,                      // bl +0x18 (log)
        0x7D8803A6,                      // mtlr r12
        0x3D600000 | (target >> 16),     // lis r11, hi
        0x616B0000 | (target & 0xFFFF),  // ori r11, r11, lo
        0x7D6903A6,                      // mtctr r11
        0x4E800420,                      // bctr
        0x44000042,                      // log: sc 2
        0x4E800020,                      // blr
    };
    auto p = memory->TranslateVirtual<uint8_t*>(stub);
    for (int i = 0; i < 9; ++i) {
      xe::store_and_swap<uint32_t>(p + i * 4, words[i]);
    }
    xe::store_and_swap<uint32_t>(memory->TranslateVirtual<uint8_t*>(address),
                                 0x48000000 | ((stub - address) & 0x03FFFFFC));
    cpu::Function* function = nullptr;
    auto status = module->DeclareFunction(stub + 0x1C, &function);
    if (function) {
      function->set_end_address(stub + 0x20);
      function->set_name(fmt::format("b360_hook_{}_{:08X}", app, address));
      static_cast<cpu::GuestFunction*>(function)->SetupExtern(
          kHookHandlers[slot], nullptr);
      if (status == cpu::Symbol::Status::kNew) {
        function->set_status(cpu::Symbol::Status::kDeclared);
      }
    }
    XELOGI("Basically360 hooks: {}@{:08X} (stub {:08X})", app, address, stub);
    stub += kHookStubSize;
  }
}

uint32_t XamLleEnumerateFallback() { return enumerate_fallback_; }
uint32_t XamLleXMsgFallback() { return xmsg_fallback_; }

bool XamLleTestInputActive() {
  return test_started_.load() && !test_presses_.empty();
}

bool XamLleTestKeystroke(uint16_t* virtual_key, uint16_t* flags) {
  if (!XamLleTestInputActive()) {
    return false;
  }
  std::lock_guard<std::mutex> lock(test_mutex_);
  if (test_pending_up_ >= 0) {
    *virtual_key = test_presses_[test_pending_up_].vk;
    *flags = 0x0002;  // KEYUP
    test_pending_up_ = -1;
    return true;
  }
  const uint32_t now = TestNowMs();
  while (test_next_ < test_presses_.size() &&
         now >= test_presses_[test_next_].ms) {
    const TestPress& press = test_presses_[test_next_++];
    XELOGI("Basically360 test input: {} at {} ms", press.name, now);
    if (auto input_system = kernel_state()->emulator()->input_system()) {
      input_system->NoteInput();
    }
    if (press.vk) {
      *virtual_key = press.vk;
      *flags = 0x0001;  // KEYDOWN
      test_pending_up_ = int(test_next_ - 1);
      return true;
    }
  }
  return false;
}

uint16_t XamLleTestButtons() {
  if (!XamLleTestInputActive()) {
    return 0;
  }
  const uint32_t now = TestNowMs();
  uint16_t buttons = 0;
  for (auto& press : test_presses_) {
    if (now >= press.ms && now < press.ms + 150) {
      buttons |= press.button;
    }
  }
  return buttons;
}

}  // namespace b360
}  // namespace xam
}  // namespace kernel
}  // namespace xe

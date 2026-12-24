/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Basically360: the console's own windows in the running dashboard's look.   *
 ******************************************************************************
 */

#include "xenia/kernel/xam/b360_window_theme.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "xenia/base/cvar.h"
#include "xenia/base/filesystem.h"
#include "xenia/base/logging.h"
#include "xenia/base/memory.h"
#include "xenia/base/string.h"
#include "xenia/base/utf8.h"
#include "xenia/cpu/function.h"
#include "xenia/cpu/ppc/ppc_context.h"
#include "xenia/cpu/xex_module.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/user_module.h"
#include "xenia/kernel/util/shim_utils.h"
#include "xenia/kernel/util/xex2_info.h"
#include "xenia/kernel/xam/b360_dash_switch.h"
#include "xenia/kernel/xmodule.h"
#include "xenia/memory.h"

DECLARE_bool(b360_local_live);
DECLARE_uint32(b360_return_kernel_build);
DECLARE_uint32(kernel_build_version);
DECLARE_string(b360_return_to);

DEFINE_path(b360_window_themes, "",
            "Basically360: the folder of looks for the console's own windows "
            "(Guide, message boxes, Sign In...), one folder per dashboard "
            "family - Blades, NXE, Kinect, MetroV1, Metro - each with a "
            "theme.ini and its package, as in ReLIVE's Themes folder. Empty: "
            "\"b360\\window themes\" beside xenia_canary.exe.",
            "Kernel");
DEFINE_string(b360_window_theme, "auto",
              "Basically360: which of b360_window_themes' looks the console's "
              "own windows have - \"auto\" (the running dashboard's family), "
              "a folder's name, or \"off\" (xam.xex's own, Metro).",
              "Kernel");

namespace xe {
namespace kernel {
namespace xam {
namespace b360 {

namespace {

// xam 17559's XuiResourceCanonicalizePath(path, wchar_t** full): every file
// its XUI opens - for xam itself and the console's system apps (hud.xex,
// signin.xex...), which import XUI from it - goes through here first. The
// dashboards carry their own XUI, so theirs don't.
constexpr uint32_t kCanonicalizePath = 0x817DA648;
constexpr uint32_t kCanonicalizeWords[2] = {0x7D8802A6, 0x4BF52D81};
// Room for the stub: xam.xex's last code page's padding, above the ones
// b360_xamlle.cc uses (trace stubs from 81A76B00, hooks from 81A7C000).
constexpr uint32_t kStub = 0x81A7E000;

constexpr size_t kPackageHeader = 0x16;

struct PackageFile {
  std::string name;
  std::vector<uint8_t> data;
};

struct Theme {
  std::string name;
  uint32_t address = 0;
  uint32_t size = 0;
  // Lower-case file name -> its full path for XUI ("memory://..#name"), a
  // UTF-16 string in guest memory.
  std::map<std::string, uint32_t> files;
  // theme.ini's [Hooks]: "package#file" or "#file" (any package) -> file.
  std::map<std::string, std::string> hooks;
  // xam.xex's own sections, opened by address ("memory://81ab0000,8000#..").
  std::map<uint32_t, std::string> sections;
};
// Set before xam's code runs, never changed after.
Theme theme_;

// A package of xam's or an app's own that a window came from, for the files a
// theme's scenes ask for beside them that the theme doesn't have.
struct Original {
  std::string prefix;  // "section://<module>,hud#", as XUI had it
  std::set<std::string> files;
};
std::mutex mutex_;                           // for these
std::vector<Original> originals_;            // latest last
std::map<std::string, uint32_t> fallbacks_;  // path -> UTF-16, guest memory
std::set<std::string> logged_;

uint32_t Be32(const uint8_t* p) { return xe::load_and_swap<uint32_t>(p); }

std::string Trimmed(std::string_view s) {
  const auto from = s.find_first_not_of(" \t\r\n");
  if (from == std::string_view::npos) {
    return {};
  }
  const auto to = s.find_last_not_of(" \t\r\n");
  return std::string(s.substr(from, to - from + 1));
}

bool EndsWith(std::string_view s, std::string_view end) {
  return s.size() >= end.size() &&
         s.compare(s.size() - end.size(), end.size(), end) == 0;
}

std::vector<uint8_t> ReadFile(const std::filesystem::path& path) {
  std::ifstream file(path, std::ios::binary);
  return std::vector<uint8_t>((std::istreambuf_iterator<char>(file)),
                              std::istreambuf_iterator<char>());
}

// A package (XUIZ): magic, version, total size, 0, table size (u32), count
// (u16), then {u32 size, u32 offset, u8 name length, name} for each file and
// the files. Version 3's names are 8-bit, version 1's UTF-16.
bool ReadPackage(const std::vector<uint8_t>& data,
                 std::vector<PackageFile>* files) {
  if (data.size() < kPackageHeader || std::memcmp(data.data(), "XUIZ", 4)) {
    return false;
  }
  const uint32_t version = Be32(&data[4]);
  const size_t base = kPackageHeader + size_t(Be32(&data[16]));
  const uint32_t count = xe::load_and_swap<uint16_t>(&data[20]);
  size_t at = kPackageHeader;
  for (uint32_t i = 0; i < count; ++i) {
    if (at + 9 > data.size()) {
      return false;
    }
    const size_t size = Be32(&data[at]);
    const size_t offset = Be32(&data[at + 4]);
    const size_t length = data[at + 8];
    const size_t unit = version == 1 ? 2 : 1;
    at += 9;
    if (at + length * unit > data.size() ||
        base + offset + size > data.size()) {
      return false;
    }
    PackageFile file;
    for (size_t c = 0; c < length; ++c) {
      file.name += char(data[at + c * unit + (unit - 1)]);
    }
    at += length * unit;
    file.data.assign(data.begin() + base + offset,
                     data.begin() + base + offset + size);
    files->push_back(std::move(file));
  }
  return true;
}

// In place of the one of that name (whatever its case), or added.
void PutFile(std::vector<PackageFile>* files, PackageFile file) {
  const std::string name = utf8::lower_ascii(file.name);
  for (auto& have : *files) {
    if (utf8::lower_ascii(have.name) == name) {
      have.data = std::move(file.data);
      return;
    }
  }
  files->push_back(std::move(file));
}

std::vector<uint8_t> WritePackage(const std::vector<PackageFile>& files) {
  size_t table = 0, total = 0;
  for (const auto& file : files) {
    table += 9 + file.name.size();
    total += file.data.size();
  }
  std::vector<uint8_t> out(kPackageHeader + table + total);
  std::memcpy(out.data(), "XUIZ", 4);
  xe::store_and_swap<uint32_t>(&out[4], 3);
  xe::store_and_swap<uint32_t>(&out[8], uint32_t(out.size()));
  xe::store_and_swap<uint32_t>(&out[16], uint32_t(table));
  xe::store_and_swap<uint16_t>(&out[20], uint16_t(files.size()));
  size_t at = kPackageHeader, offset = 0;
  const size_t base = kPackageHeader + table;
  for (const auto& file : files) {
    xe::store_and_swap<uint32_t>(&out[at], uint32_t(file.data.size()));
    xe::store_and_swap<uint32_t>(&out[at + 4], uint32_t(offset));
    out[at + 8] = uint8_t(file.name.size());
    std::memcpy(&out[at + 9], file.name.data(), file.name.size());
    at += 9 + file.name.size();
    if (!file.data.empty()) {
      std::memcpy(&out[base + offset], file.data.data(), file.data.size());
    }
    offset += file.data.size();
  }
  return out;
}

// A path of XUI's, lower case, as {package, file}:
//   section://<module>,hud#status.xur     -> hud, status.xur
//   memory://<a section of xam's>#x.xur   -> that section's name, x.xur
//   file://media:/friends.xzp#x.xur       -> friends, x.xur
//   xam://x.png, sharedres://x.png        -> xam / shrdres, x.png
//   gamercrd#x.xur, x.xur (in theme.ini)  -> gamercrd / nothing, x.xur
// The theme's own package is "*".
std::pair<std::string, std::string> SplitPath(const std::string& path) {
  std::string package, file;
  const size_t scheme = path.find("://");
  const size_t hash = path.rfind('#');
  if (hash != std::string::npos) {
    file = path.substr(hash + 1);
    package = path.substr(0, hash);
    if (package.compare(0, 9, "memory://") == 0) {
      const uint32_t address =
          uint32_t(std::strtoul(package.c_str() + 9, nullptr, 16));
      const auto section = theme_.sections.find(address);
      if (theme_.address && address == theme_.address) {
        package = "*";
      } else if (section != theme_.sections.end()) {
        package = section->second;
      }
    } else {
      const size_t from = package.find_last_of(",/\\");
      if (from != std::string::npos) {
        package = package.substr(from + 1);
      }
      if (EndsWith(package, ".xzp")) {
        package.resize(package.size() - 4);
      }
    }
  } else if (scheme != std::string::npos) {
    package = path.substr(0, scheme);
    file = path.substr(scheme + 3);
    if (package == "file") {
      const size_t from = file.find_last_of("/\\");
      if (from != std::string::npos) {
        file = file.substr(from + 1);
      }
    }
  } else {
    file = path;
  }
  if (package == "sharedres") {
    package = "shrdres";
  }
  return {package, file};
}

// A string in guest memory, UTF-16, for good. 0 without room.
uint32_t GuestString(std::string_view s) {
  auto memory = kernel_state()->memory();
  const uint32_t at = memory->SystemHeapAlloc(uint32_t(s.size() + 1) * 2);
  if (at) {
    auto p = memory->TranslateVirtual<uint8_t*>(at);
    for (size_t i = 0; i <= s.size(); ++i) {
      xe::store_and_swap<uint16_t>(p + i * 2, i < s.size() ? uint8_t(s[i]) : 0);
    }
  }
  return at;
}

// The names in the package a path (section://<module>,<name>#... or
// memory://<address>,<size>#...) is in.
std::set<std::string> PackageNames(const std::string& path) {
  auto memory = kernel_state()->memory();
  uint32_t address = 0, size = 0;
  char* end = nullptr;
  if (path.compare(0, 9, "memory://") == 0) {
    address = uint32_t(std::strtoul(path.c_str() + 9, &end, 16));
    size = *end == ',' ? uint32_t(std::strtoul(end + 1, nullptr, 16)) : 0;
  } else if (path.compare(0, 10, "section://") == 0 && path[10] != '@') {
    const uint32_t handle = uint32_t(std::strtoul(path.c_str() + 10, &end, 16));
    const size_t hash = path.rfind('#');
    if (*end == ',' && handle >= 0x10000 && memory->LookupHeap(handle)) {
      const size_t from = size_t(end + 1 - path.c_str());
      auto module = XModule::GetFromHModule(kernel_state(),
                                            memory->TranslateVirtual(handle));
      if (module && from < hash) {
        module->GetSection(path.substr(from, hash - from), &address, &size);
      }
    }
  }
  std::set<std::string> names;
  if (address < 0x10000 || size < kPackageHeader || size > 0x4000000 ||
      !memory->LookupHeap(address) || !memory->LookupHeap(address + size)) {
    return names;
  }
  const auto p = memory->TranslateVirtual<const uint8_t*>(address);
  std::vector<PackageFile> files;
  if (ReadPackage(std::vector<uint8_t>(p, p + size), &files)) {
    for (const auto& file : files) {
      names.insert(utf8::lower_ascii(file.name));
    }
  }
  return names;
}

// Remembers which package a window of xam's or an app's came from.
void NoteOriginal(const std::string& path) {
  const size_t hash = path.rfind('#');
  if (hash == std::string::npos) {
    return;
  }
  const std::string prefix = path.substr(0, hash + 1);
  std::lock_guard<std::mutex> lock(mutex_);
  for (size_t i = originals_.size(); i--;) {
    if (originals_[i].prefix == prefix) {
      std::rotate(originals_.begin() + i, originals_.begin() + i + 1,
                  originals_.end());
      return;
    }
  }
  originals_.push_back({prefix, PackageNames(path)});
}

// For a file a theme's scene asks for beside it that the theme hasn't got: the
// console's own, from the package last used that has one of that name.
uint32_t OriginalPath(const std::string& file) {
  std::lock_guard<std::mutex> lock(mutex_);
  for (size_t i = originals_.size(); i--;) {
    if (originals_[i].files.count(file)) {
      uint32_t& at = fallbacks_[originals_[i].prefix + file];
      if (!at) {
        at = GuestString(originals_[i].prefix + file);
      }
      return at;
    }
  }
  return 0;
}

// The theme's file for a path xam's XUI is opening: its place in
// theme_.files, or 0 for the console's own.
uint32_t ThemedPath(const std::string& path) {
  const auto [package, file] = SplitPath(path);
  if (file.empty() || (package == "*" && theme_.files.count(file))) {
    return 0;
  }
  std::string target;
  auto hook = theme_.hooks.find(package + "#" + file);
  if (hook == theme_.hooks.end()) {
    hook = theme_.hooks.find("#" + file);
  }
  if (hook != theme_.hooks.end()) {
    target = hook->second;
  } else if (!EndsWith(file, ".xur") && !EndsWith(file, ".xus")) {
    // A picture or sound: the theme's of that name, if it has one. Scenes and
    // text only when theme.ini lists them - they have to fit xam's code.
    target = file;
  }
  const auto found = theme_.files.find(target);
  if (found != theme_.files.end()) {
    return found->second;
  }
  return package == "*" ? OriginalPath(file) : 0;
}

void CanonicalizePathHook(cpu::ppc::PPCContext* context, KernelState*) {
  const uint32_t guest = uint32_t(context->r[3]);
  auto memory = kernel_state()->memory();
  if (guest < 0x10000 || !memory->LookupHeap(guest)) {
    return;
  }
  std::string path;
  auto p = memory->TranslateVirtual<const uint8_t*>(guest);
  for (size_t i = 0; i < 512; ++i) {
    const uint16_t c = xe::load_and_swap<uint16_t>(p + i * 2);
    if (!c) {
      break;
    }
    path += c < 0x80 ? char(c) : '?';
  }
  const std::string name = utf8::lower_ascii(path);
  const bool in_theme = SplitPath(name).first == "*";
  if (!in_theme) {
    NoteOriginal(path);
  }
  const uint32_t instead = ThemedPath(name);
  if (instead) {
    context->r[3] = instead;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  if (logged_.size() < 2000 && logged_.insert(name).second) {
    std::string what = "as it is";
    if (instead) {
      auto q = memory->TranslateVirtual<const uint8_t*>(instead);
      what.clear();
      while (const uint16_t c = xe::load_and_swap<uint16_t>(q)) {
        what += char(c);
        q += 2;
      }
    } else if (in_theme && !theme_.files.count(SplitPath(name).second)) {
      what = "MISSING";
    }
    XELOGI("Basically360 window theme: {} -> {}", name, what);
  }
}

const char* FamilyOf(uint32_t build) {
  if (build < 7000) {
    return "Blades";  // 1888-6770
  }
  if (build < 11000) {
    return "NXE";  // 7258-9199
  }
  if (build < 14000) {
    return "Kinect";  // 11025-13604
  }
  return build < 16000 ? "MetroV1" : "Metro";
}

std::filesystem::path ThemeFolder() {
  if (cvars::b360_window_theme == "off") {
    return {};
  }
  auto root = cvars::b360_window_themes;
  if (root.empty()) {
    root = xe::filesystem::GetExecutableFolder() / "b360" / "window themes";
  }
  if (cvars::b360_window_theme != "auto" && !cvars::b360_window_theme.empty()) {
    return root / xe::to_path(cvars::b360_window_theme);
  }
  uint32_t build = DashBuild();
  if (!build) {
    // A game started from a dashboard keeps that one's windows; it runs with
    // that dashboard's kernel version.
    if (cvars::b360_return_to.empty()) {
      return {};
    }
    // (The Avatar Editor runs with its own.)
    build = cvars::b360_return_kernel_build ? cvars::b360_return_kernel_build
                                            : cvars::kernel_build_version;
  }
  return root / FamilyOf(build);
}

struct ThemeIni {
  std::string package = "res.xzp";
  std::string skin = "skin.xur";
  std::string font;  // empty: xam's own
  std::vector<std::pair<std::string, std::string>> hooks;
  // [Layout]: what 17559's code does to a window that an older one needs done
  // differently.
  bool fixed_legend = false;      // the button labels stay where the scene has
                                  // them (Blades: two corners, not one row)
  bool guide_gamer_card = false;  // the Guide's page has a gamer card, for the
                                  // player whose Guide it is
};

bool ReadThemeIni(const std::filesystem::path& path, ThemeIni* ini) {
  std::ifstream file(path);
  if (!file) {
    return false;
  }
  std::string line, section, font;
  bool font_on = false;
  while (std::getline(file, line)) {
    line = Trimmed(line);
    if (line.empty() || line.front() == ';') {
      continue;
    }
    if (line.front() == '[') {
      section = utf8::lower_ascii(line);
      continue;
    }
    const size_t equals = line.find('=');
    if (equals == std::string::npos) {
      continue;
    }
    const std::string name =
        utf8::lower_ascii(Trimmed(std::string_view(line).substr(0, equals)));
    const std::string value =
        Trimmed(std::string_view(line).substr(equals + 1));
    if (section == "[hooks]") {
      ini->hooks.emplace_back(name, utf8::lower_ascii(value));
    } else if (section == "[resources]" && name == "xzp") {
      ini->package = value;
    } else if (section == "[resources]" && name == "visuals") {
      ini->skin = value;
    } else if (section == "[layout]" && name == "fixedlegend") {
      ini->fixed_legend = utf8::lower_ascii(value) == "true";
    } else if (section == "[layout]" && name == "guidegamercard") {
      ini->guide_gamer_card = utf8::lower_ascii(value) == "true";
    } else if (section == "[typeface]" && name == "path") {
      font = value;
    } else if (section == "[typeface]" && name == "enabled") {
      font_on = utf8::lower_ascii(value) == "true";
    }
  }
  if (font_on) {
    ini->font = font;
  }
  return true;
}

bool InstallHook(cpu::XexModule* xam) {
  auto memory = kernel_state()->memory();
  auto word = [&](uint32_t a) {
    return xe::load_and_swap<uint32_t>(memory->TranslateVirtual<uint8_t*>(a));
  };
  if (word(kCanonicalizePath) != kCanonicalizeWords[0] ||
      word(kCanonicalizePath + 4) != kCanonicalizeWords[1] ||
      word(kStub) != 0) {
    XELOGW(
        "Basically360 window theme: not the 17559 xam.xex this is for - its "
        "windows keep their own look");
    return false;
  }
  for (uint32_t address : {kCanonicalizePath, kStub}) {
    if (auto heap = memory->LookupHeap(address)) {
      const uint32_t page = heap->page_size();
      heap->Protect(address & ~(page - 1), page,
                    kMemoryProtectRead | kMemoryProtectWrite);
    }
  }
  // The routine's first instruction (mflr r12) branches to the stub, which
  // calls the hook (it may change r3, the path) and goes on with the second,
  // r12 = LR as the replaced one would have left it.
  const uint32_t next = kCanonicalizePath + 4;
  const uint32_t words[9] = {
      0x7D8802A6,                    // mflr r12
      0x48000019,                    // bl +0x18 (the hook)
      0x7D8803A6,                    // mtlr r12
      0x3D600000 | (next >> 16),     // lis r11, hi
      0x616B0000 | (next & 0xFFFF),  // ori r11, r11, lo
      0x7D6903A6,                    // mtctr r11
      0x4E800420,                    // bctr
      0x44000042,                    // the hook: sc 2
      0x4E800020,                    // blr
  };
  for (uint32_t i = 0; i < 9; ++i) {
    xe::store_and_swap<uint32_t>(
        memory->TranslateVirtual<uint8_t*>(kStub + i * 4), words[i]);
  }
  xe::store_and_swap<uint32_t>(
      memory->TranslateVirtual<uint8_t*>(kCanonicalizePath),
      0x48000000 | ((kStub - kCanonicalizePath) & 0x03FFFFFC));
  cpu::Function* function = nullptr;
  const auto status = xam->DeclareFunction(kStub + 0x1C, &function);
  if (!function) {
    return false;
  }
  function->set_end_address(kStub + 0x20);
  function->set_name("b360_window_theme");
  static_cast<cpu::GuestFunction*>(function)->SetupExtern(CanonicalizePathHook,
                                                          nullptr);
  if (status == cpu::Symbol::Status::kNew) {
    function->set_status(cpu::Symbol::Status::kDeclared);
  }
  return true;
}

// A change to xam's code: the instruction there, and the one put in its place.
struct Patch {
  uint32_t address;
  uint32_t from;
  uint32_t to;
};

// All of them, or none if xam.xex isn't as expected.
bool ApplyPatches(const std::vector<Patch>& patches) {
  auto memory = kernel_state()->memory();
  for (const auto& patch : patches) {
    if (!memory->LookupHeap(patch.address) ||
        xe::load_and_swap<uint32_t>(
            memory->TranslateVirtual<uint8_t*>(patch.address)) != patch.from) {
      XELOGW("Basically360 window theme: xam.xex isn't as expected at {:08X}",
             patch.address);
      return false;
    }
  }
  for (const auto& patch : patches) {
    auto heap = memory->LookupHeap(patch.address);
    const uint32_t page = heap->page_size();
    heap->Protect(patch.address & ~(page - 1), page,
                  kMemoryProtectRead | kMemoryProtectWrite);
    xe::store_and_swap<uint32_t>(
        memory->TranslateVirtual<uint8_t*>(patch.address), patch.to);
  }
  return true;
}

constexpr uint32_t Branch(uint32_t from, uint32_t to, bool link = false) {
  return 0x48000000 | ((to - from) & 0x03FFFFFC) | (link ? 1 : 0);
}

// 17559's Guide writes its button labels in one row, left to right, moving
// each picture and text after the one before (they're in the "Legend" group of
// hudbkgnd.xur), and its message boxes put Back right after Select. The
// Blades' labels are in two corners and slide with the blade: with this, xam
// fills in and shows them, but leaves them where the scene has them, and finds
// them in the scene itself, so each has its own animation.
void ApplyFixedLegend() {
  constexpr uint32_t kNop = 0x60000000;
  std::vector<Patch> patches = {
      {0x81692D8C, 0x4812A425, kNop},        // the picture's place
      {0x81692DE0, 0x4812A2F9, kNop},        // the text's size
      {0x81692DEC, 0x4812A3C5, kNop},        // the text's place
      {0x81692E4C, 0x4099010C, 0x4800010C},  // (and no squeezing to fit)
      {0x816939D0, 0x481297E1, kNop},        // a message box's Back
  };
  // AButton.., AText..: lwz r3, 0x2C(r31) (the group) -> 8(r31) (the scene)
  for (uint32_t address : {0x81694890, 0x816948A8, 0x816948BC, 0x816948D0,
                           0x816948E4, 0x816948F8, 0x8169490C, 0x81694920}) {
    patches.push_back({address, 0x807F002C, 0x807F0008});
  }
  ApplyPatches(patches);
}

// The Blades' Guide has a gamer card on its page. 17559's Guide has none, and
// its small ("Mini") card stays empty until it's told whose it is.
void ApplyGuideGamerCard() {
  // As the card is made (XuiGamerCard's XM_INIT, after its scene loads: r31 =
  // the card, +0x10 = the scene's object, +0x24 = its format, +0x2C = its
  // player's data): the Guide's player's.
  constexpr uint32_t kCard = kStub + 0x40;
  constexpr uint32_t kLoad = 0x81727890;
  constexpr uint32_t kGetUserIndex = 0x81692440;  // XamHudGetUserIndex
  const uint32_t card[] = {
      0x7D8802A6,                                 // mflr r12
      0x9181FFF8,                                 // stw r12, -8(r1)
      0x9421FF90,                                 // stwu r1, -0x70(r1)
      Branch(kCard + 0x0C, kLoad, true),          // bl load
      0x2C030000,                                 // cmpwi r3, 0
      0x41800054,                                 // blt done
      0x817F0010,                                 // lwz r11, 0x10(r31)
      0x280B0000,                                 // cmplwi r11, 0
      0x41820048,                                 // beq done
      0x814B0024,                                 // lwz r10, 0x24(r11)
      0x280A0002,                                 // cmplwi r10, 2 (Mini)
      0x4082003C,                                 // bne done
      0x814B002C,                                 // lwz r10, 0x2C(r11)
      0x280A0000,                                 // cmplwi r10, 0
      0x40820030,                                 // bne done
      Branch(kCard + 0x3C, kGetUserIndex, true),  // bl XamHudGetUserIndex
      0x28030004,                                 // cmplwi r3, 4
      0x40800020,                                 // bge loaded
      0x7C641B78,                                 // mr r4, r3
      0x817F0010,                                 // lwz r11, 0x10(r31)
      0x386B000C,                                 // addi r3, r11, 0xC
      0x816B000C,                                 // lwz r11, 0xC(r11)
      0x816B0008,                                 // lwz r11, 8(r11) (SetUser)
      0x7D6903A6,                                 // mtctr r11
      0x4E800421,                                 // bctrl
      0x38600000,                                 // loaded: li r3, 0
      0x38210070,                                 // done: addi r1, r1, 0x70
      0x8181FFF8,                                 // lwz r12, -8(r1)
      0x7D8803A6,                                 // mtlr r12
      0x4E800020,                                 // blr
  };
  // The card asks for the names of the player's last games. xam looks for
  // those it doesn't know without a rest until it's on Xbox LIVE (xam itself
  // is told it isn't): a tenth of a second's rest between tries.
  constexpr uint32_t kRest = kStub + 0xC0;
  constexpr uint32_t kSleep = 0x81721C58;
  constexpr uint32_t kNextName = 0x816A41A0;
  const uint32_t rest[] = {
      0x38600064,                       // li r3, 100
      Branch(kRest + 4, kSleep, true),  // bl Sleep
      Branch(kRest + 8, kNextName),     // b (the next one)
  };
  std::vector<Patch> patches = {
      {0x81727D84, 0x4BFFFB0D, Branch(0x81727D84, kCard, true)},
      {0x816A3F00, 0x480002A0, Branch(0x816A3F00, kRest)},
  };
  for (uint32_t i = 0; i < xe::countof(card); ++i) {
    patches.push_back({kCard + i * 4, 0, card[i]});
  }
  for (uint32_t i = 0; i < xe::countof(rest); ++i) {
    patches.push_back({kRest + i * 4, 0, rest[i]});
  }
  if (cvars::b360_local_live) {
    // A player signed in to Xbox LIVE (the pretend one) is "Online" on it.
    patches.push_back({0x818C876C, 0x3C800005, 0x3BC0000D});  // li r30, 0xD
    patches.push_back({0x818C8770, 0x38C00000, Branch(0x818C8770, 0x818C8804)});
  }
  ApplyPatches(patches);
}

}  // namespace

void ApplyWindowTheme(UserModule* xam) {
  const auto folder = ThemeFolder();
  if (!xam || folder.empty()) {
    return;
  }
  ThemeIni ini;
  if (!ReadThemeIni(folder / "theme.ini", &ini)) {
    XELOGI(
        "Basically360 window theme: no {} - the console's windows keep their "
        "own look",
        xe::path_to_utf8(folder / "theme.ini"));
    return;
  }
  std::vector<PackageFile> files;
  if (!ReadPackage(ReadFile(folder / xe::to_path(ini.package)), &files)) {
    XELOGW("Basically360 window theme: {} isn't a package (XUIZ) - not used",
           xe::path_to_utf8(folder / xe::to_path(ini.package)));
    return;
  }
  // Loose files in the theme's "files" folder go over the package's.
  std::error_code error;
  for (const auto& entry :
       std::filesystem::directory_iterator(folder / "files", error)) {
    if (entry.is_regular_file(error)) {
      PutFile(&files,
              {xe::path_to_utf8(entry.path().filename()), ReadFile(entry)});
    }
  }
  if (!ini.font.empty()) {
    PackageFile font{ini.font, ReadFile(folder / xe::to_path(ini.font))};
    if (font.data.empty()) {
      ini.font.clear();
    } else {
      PutFile(&files, std::move(font));
    }
  }

  auto memory = kernel_state()->memory();
  const std::vector<uint8_t> package = WritePackage(files);
  const uint32_t address =
      memory->SystemHeapAlloc(uint32_t(package.size()), 0x1000);
  if (!address) {
    XELOGW("Basically360 window theme: no room for {} bytes", package.size());
    return;
  }
  std::memcpy(memory->TranslateVirtual(address), package.data(),
              package.size());
  theme_.name = xe::path_to_utf8(folder.filename());
  theme_.address = address;
  theme_.size = uint32_t(package.size());

  // Each file's full path, ready for XUI.
  for (const auto& file : files) {
    theme_.files[utf8::lower_ascii(file.name)] = GuestString(fmt::format(
        "memory://{:X},{:X}#{}", theme_.address, theme_.size, file.name));
  }

  xex2_opt_resource_info* info = nullptr;
  xam->xex_module()->GetOptHeader(XEX_HEADER_RESOURCE_INFO, &info);
  if (info) {
    const uint32_t count = (info->size - 4) / sizeof(xex2_resource);
    for (uint32_t i = 0; i < count; ++i) {
      const auto& r = info->resources[i];
      const char* end = std::find(r.name, r.name + 8, '\0');
      theme_.sections[r.address] = utf8::lower_ascii(std::string(r.name, end));
    }
  }

  auto add_hook = [&](const std::string& from, const std::string& to) {
    if (!theme_.files.count(to)) {
      XELOGW("Basically360 window theme: {} has no {} (for {})", theme_.name,
             to, from);
      return;
    }
    const auto [in, file] = SplitPath(from);
    theme_.hooks[in + "#" + file] = to;
  };
  add_hook("skin.xur", utf8::lower_ascii(ini.skin));
  for (const auto& [from, to] : ini.hooks) {
    add_hook(from, to);
  }
  if (!ini.font.empty()) {
    for (const char* font :
         {"xenonclatin.xtt", "xenonjklatin.xtt", "xenonsclatin.xtt"}) {
      add_hook(font, utf8::lower_ascii(ini.font));
    }
  }
  if (InstallHook(xam->xex_module())) {
    XELOGI(
        "Basically360 window theme: the console's windows look like {}'s ({} "
        "files at {:08X}, {} replaced by name)",
        theme_.name, files.size(), theme_.address, theme_.hooks.size());
    if (ini.fixed_legend) {
      ApplyFixedLegend();
    }
    if (ini.guide_gamer_card) {
      ApplyGuideGamerCard();
    }
  }
}

}  // namespace b360
}  // namespace xam
}  // namespace kernel
}  // namespace xe

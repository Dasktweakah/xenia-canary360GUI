/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Basically360: switching between the 360's own dashboards (Blades, NXE,    *
 * Kinect, Metro) from a Dashboard screen inside their own settings.         *
 ******************************************************************************
 */

#include "xenia/kernel/xam/b360_dash_switch.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

#include "xenia/base/cvar.h"
#include "xenia/base/filesystem.h"
#include "xenia/base/logging.h"
#include "xenia/base/math.h"
#include "xenia/base/string.h"
#include "xenia/emulator.h"
#include "xenia/gpu/graphics_system.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/title_id_utils.h"
#include "xenia/kernel/user_module.h"
#include "xenia/kernel/util/shim_utils.h"
#include "xenia/kernel/util/xex2_info.h"
#include "xenia/kernel/xam/b360_live_web.h"
#include "xenia/kernel/xam/b360_relaunch.h"
#include "xenia/kernel/xam/xam_module.h"
#include "xenia/memory.h"
#include "xenia/ui/presenter.h"
#include "xenia/ui/window.h"
#include "xenia/ui/windowed_app_context.h"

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

DEFINE_uint32(b360_dash_fade_ms, 500,
              "Basically360: switching dashboards from the Dashboard screen "
              "fades the picture to black over this long (milliseconds), the "
              "next dashboard takes over the same window behind the black, "
              "and it fades back in over this long once the new dashboard has "
              "drawn. 0: no fade (Xenia just starts again).",
              "Kernel");

DEFINE_uint32(b360_dash_fade_hold_ms, 500,
              "Basically360: after a dashboard switch, how long the picture "
              "stays black after the new dashboard's first frame before "
              "fading in (milliseconds).",
              "Kernel");

DEFINE_uint32(b360_fade_from_pid, 0,
              "Basically360: set by a dashboard switch - the Xenia (process "
              "ID) this one takes over from. This one starts black, tells "
              "that one to close once its window is up, and fades in when "
              "the dashboard has drawn.",
              "Kernel");

DECLARE_path(b360_dash_support_dir);
DECLARE_bool(b360_local_live);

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

// The fade around a switch (DashFadeLevel), in steady-clock milliseconds:
// when this one started fading out to switch away (0: not), and when a switch
// that failed started fading back in (0: not).
std::atomic<int64_t> fade_out_since_{0};
std::atomic<int64_t> fade_back_since_{0};
// Taking over from another Xenia (b360_fade_from_pid) - UI thread only: when
// the fade drawer first painted, when the dashboard's first frame was seen
// there, and whether the fade in is over.
int64_t fade_in_first_paint_ = 0;
int64_t fade_in_first_frame_ = 0;
bool fade_in_done_ = false;
bool fade_in_signalled_ = false;

int64_t NowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

// The window painted again (the fade drawer keeps it going while the fade
// moves), from any thread.
void RequestRepaint() {
  auto* emulator = kernel_state()->emulator();
  auto* window = emulator ? emulator->display_window() : nullptr;
  auto* graphics = emulator ? emulator->graphics_system() : nullptr;
  if (!window || !graphics) {
    return;
  }
  window->app_context().CallInUIThread([graphics]() {
    if (ui::Presenter* presenter = graphics->presenter()) {
      presenter->RequestUIPaintFromUIThread();
    }
  });
}

// 0 -> 1 over ms from since.
float Ramp(int64_t now, int64_t since, uint32_t ms) {
  if (!ms) {
    return 1.0f;
  }
  return std::clamp(float(now - since) / float(ms), 0.0f, 1.0f);
}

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

// The version lists' rows: <b360_dash_patches>\versions.txt, one line each,
// "<N>|<build>|<path of its dash.xex>", written by the tool that makes the
// patched packages. N -> (build, path).
std::map<uint32_t, std::pair<uint32_t, std::string>> Versions() {
  std::map<uint32_t, std::pair<uint32_t, std::string>> out;
  std::ifstream file(PatchesFolder() / "versions.txt");
  std::string line;
  while (std::getline(file, line)) {
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) {
      line.pop_back();
    }
    const size_t a = line.find('|');
    const size_t b = a == std::string::npos ? a : line.find('|', a + 1);
    if (b == std::string::npos) {
      continue;
    }
    const uint32_t number =
        static_cast<uint32_t>(std::strtoul(line.c_str(), nullptr, 10));
    const uint32_t build =
        static_cast<uint32_t>(std::strtoul(line.c_str() + a + 1, nullptr, 10));
    if (build) {
      out[number] = {build, line.substr(b + 1)};
    }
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

namespace {
// A package file (XUIZ) copied into guest memory, once per key: {address,
// size}, or {0, 0} when none of paths is a package. Call with mutex_ held.
std::pair<uint32_t, uint32_t> PackageCopy(
    const std::string& key, const std::vector<std::filesystem::path>& paths,
    uint32_t build, const std::string& name) {
  auto it = sections_.find(key);
  if (it != sections_.end()) {
    return it->second;
  }
  std::pair<uint32_t, uint32_t> copy = {0, 0};
  for (const auto& path : paths) {
    std::error_code error;
    if (!std::filesystem::is_regular_file(path, error)) {
      continue;
    }
    std::ifstream file(path, std::ios::binary);
    std::vector<char> data((std::istreambuf_iterator<char>(file)),
                           std::istreambuf_iterator<char>());
    // A package (XUIZ) at all? (A wrong file would only break the screens.)
    if (data.size() <= 0x16 || std::memcmp(data.data(), "XUIZ", 4) != 0) {
      XELOGW("Basically360: {} isn't a dashboard package (XUIZ) - not used",
             xe::path_to_utf8(path));
      continue;
    }
    auto* memory = kernel_state()->memory();
    const uint32_t guest =
        memory->SystemHeapAlloc(static_cast<uint32_t>(data.size()), 0x1000);
    if (!guest) {
      break;
    }
    std::memcpy(memory->TranslateVirtual(guest), data.data(), data.size());
    copy = {guest, static_cast<uint32_t>(data.size())};
    XELOGI(
        "Basically360: dashboard {}'s package {} from {} ({} bytes, copy at "
        "{:08X})",
        build, name, xe::path_to_utf8(path), data.size(), guest);
    break;
  }
  sections_.emplace(key, copy);
  return copy;
}
}  // namespace

uint32_t PatchDashSection(const std::string& name, uint32_t address,
                          uint32_t* size) {
  const uint32_t build = DashBuild();
  if (!build || name.empty()) {
    return address;
  }
  const std::string key = Lower(name);
  std::lock_guard<std::mutex> lock(mutex_);
  const auto copy = PackageCopy(
      key, {PatchesFolder() / std::to_string(build) / (key + ".xzp")}, build,
      name);
  if (!copy.first) {
    return address;
  }
  *size = copy.second;
  return copy.first;
}

uint32_t PatchXamSection(const std::string& name, uint32_t address,
                         uint32_t* size) {
  const uint32_t build = DashBuild();
  if (!build || name.empty()) {
    return address;
  }
  const std::string key = Lower(name);
  std::vector<std::filesystem::path> paths = {
      PatchesFolder() / std::to_string(build) / "xam" / (key + ".xzp")};
  if (build < kFirstDashWithOwnGamercard) {
    paths.push_back(PatchesFolder() / "xam before 6683" / (key + ".xzp"));
  }
  std::lock_guard<std::mutex> lock(mutex_);
  const auto copy = PackageCopy("xam:" + key, paths, build, "xam:" + name);
  if (!copy.first) {
    return address;
  }
  *size = copy.second;
  return copy.first;
}

bool StartFaded(const std::string& target,
                const std::vector<std::string>& options) {
  bool started;
  if (cvars::b360_dash_fade_ms) {
    // Fade to black (the dashboard's other threads keep running meanwhile,
    // so its select sound plays out), then the next Xenia takes the window
    // over behind the black and fades in itself.
    fade_back_since_ = 0;
    fade_out_since_ = NowMs();
    RequestRepaint();
    std::this_thread::sleep_for(
        std::chrono::milliseconds(cvars::b360_dash_fade_ms + 50));
    started = HandOffXenia(target, options);
    if (!started) {
      // Still here: back to the dashboard that was running.
      fade_out_since_ = 0;
      fade_back_since_ = NowMs();
      RequestRepaint();
    }
  } else {
    started = RelaunchXenia(target, "", options);
  }
  return started;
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
  const char* key = path.c_str() + at + 1;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (switching_) {
      return true;
    }
  }
  uint32_t build = 0;
  std::string target;
  if (*key == 'v') {
    // A row of the version lists: v<N>, looked up in versions.txt.
    const uint32_t number =
        static_cast<uint32_t>(std::strtoul(key + 1, nullptr, 10));
    const auto versions = Versions();
    const auto it = versions.find(number);
    if (it == versions.end()) {
      XELOGE("Basically360: version v{} isn't in {}", number,
             xe::path_to_utf8(PatchesFolder() / "versions.txt"));
      return true;
    }
    build = it->second.first;
    target = it->second.second;
    XELOGI("Basically360: the Dashboard screen picked v{}: {} ({})", number,
           build, target);
    if (xe::path_to_utf8(xe::to_path(target)) ==
        xe::path_to_utf8(xe::to_path(CommandLineTarget()))) {
      // The one running now: nothing to do.
      return true;
    }
  } else {
    build = static_cast<uint32_t>(std::strtoul(key, nullptr, 10));
    XELOGI("Basically360: the Dashboard screen picked dashboard {} ({})", build,
           guest_path);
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
    target = it->second;
  }
  if (!build) {
    return true;
  }
  std::error_code error;
  if (!std::filesystem::is_regular_file(xe::to_path(target), error)) {
    XELOGE("Basically360: dashboard {}'s dash.xex isn't there: {}", build,
           target);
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
    file << build << "\r\n" << target << "\r\n";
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
  // As if the console were started on that version: its boot animation.
  options.push_back("--b360_switched_dash=true");
  XELOGI("Basically360: switching to dashboard {} ({})", build, target);
  if (!StartFaded(target, options)) {
    std::lock_guard<std::mutex> lock(mutex_);
    switching_ = false;
  }
  return true;
}

bool CheckDashReload(std::string_view module_path) {
  if (kernel_state()->title_id() != kDashboardID) {
    return false;
  }
  // Only the dashboard itself (xam asks for \SystemRoot\dash.xex).
  const std::string path = Lower(module_path);
  const size_t slash = path.find_last_of("\\/");
  const std::string name =
      slash == std::string::npos ? path : path.substr(slash + 1);
  if (name != "dash.xex") {
    return false;
  }
  XELOGI(
      "Basically360: xam asked to start the dashboard again ({}) - Xbox Home",
      module_path);
  return RestartDash(false);
}

bool RestartDash(bool keep_launch_data) {
  const std::string target = CommandLineTarget();
  std::error_code error;
  if (target.empty() ||
      !std::filesystem::is_regular_file(xe::to_path(target), error)) {
    XELOGE(
        "Basically360: the dashboard can't start again - this Xenia wasn't "
        "started on a dash.xex file");
    return false;
  }
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (switching_) {
      return true;
    }
    switching_ = true;
  }
  if (keep_launch_data) {
    // The next Xenia picks it up (and runs its command line's dash.xex, not a
    // title from here).
    auto xam = kernel_state()->GetKernelModule<XamModule>("xam.xex");
    xam->loader_data().host_path.clear();
    xam->loader_data().launch_path.clear();
    xam->SaveLoaderData();
  }
  XELOGI("Basically360: starting {} again", target);
  if (!StartFaded(target, {})) {
    std::lock_guard<std::mutex> lock(mutex_);
    switching_ = false;
    return false;
  }
  return true;
}

float DashFadeLevel() {
  const int64_t now = NowMs();
  float level = 0.0f;
  if (cvars::b360_fade_from_pid && !fade_in_done_) {
    if (!fade_in_first_paint_) {
      fade_in_first_paint_ = now;
    }
    // Black until the new dashboard draws (or, if it never does, two
    // minutes), then held a little, then faded in.
    if (!fade_in_first_frame_ &&
        (gpu::GraphicsSystem::swap_count.load(std::memory_order_relaxed) ||
         now - fade_in_first_paint_ > 120000)) {
      fade_in_first_frame_ = now;
      XELOGI("Basically360: the new dashboard drew - fading in");
    }
    if (!fade_in_first_frame_) {
      level = 1.0f;
    } else {
      const int64_t start =
          fade_in_first_frame_ + int64_t(cvars::b360_dash_fade_hold_ms);
      level = now < start ? 1.0f
                          : 1.0f - Ramp(now, start, cvars::b360_dash_fade_ms);
      if (level <= 0.0f) {
        fade_in_done_ = true;
      }
    }
  }
  const int64_t out = fade_out_since_.load();
  if (out) {
    level = std::max(level, Ramp(now, out, cvars::b360_dash_fade_ms));
  }
  const int64_t back = fade_back_since_.load();
  if (back) {
    const float back_level = 1.0f - Ramp(now, back, cvars::b360_dash_fade_ms);
    if (back_level <= 0.0f) {
      fade_back_since_ = 0;
    }
    level = std::max(level, back_level);
  }
  return level;
}

void DashFadeFirstPaint() {
  if (!cvars::b360_fade_from_pid || fade_in_signalled_) {
    return;
  }
  fade_in_signalled_ = true;
  XELOGI("Basically360: window up and black - Xenia {} can close now",
         cvars::b360_fade_from_pid);
  SignalHandOff(cvars::b360_fade_from_pid);
}

namespace {
// Where in each dashboard's code (all guest addresses; the words there are
// checked first, so another build of dash.xex is left alone).
struct DashCode {
  uint32_t build;
  uint32_t index_at;     // li r4, <Initial Setup's row>
  uint16_t index_old;    // that row, 0-based
  uint32_t call_at;      // bl SetItemEnable(list, row, enabled)
  uint32_t set_enable;   // XuiListSetItemEnable
  uint32_t get_count;    // XuiListGetItemCount
  uint16_t list_offset;  // the scene's list: lwz r3, list_offset(r31)
  uint16_t system_rows;  // System Settings' rows with the Dashboard row
  uint32_t cave;         // free words, in .reloc
  // The scene's press handler: it picks what a row does by its position
  // (row index_old ran Initial Setup), for any of the scene's lists.
  uint32_t press_at;    // li r4, 0 before bl GetCurSel (its list's row)
  uint32_t get_cursel;  // XuiListGetCurSel
  uint8_t this_reg;     // the scene, in the handler
  uint32_t press_none;  // li r3, 0 - "not handled" (the list's own NavPath)
  uint8_t handled_reg;  // the handler's "handled" out pointer (stw rN, 0(it))
};
constexpr DashCode kDashCode[] = {
    {13604, 0x92263B70, 6, 0x92263B78, 0x92263A60, 0x922E1D60, 0x8, 8,
     0x92A36E00, 0x92263D10, 0x92261150, 27, 0x92263EF8, 30},
    {17502, 0x92285558, 7, 0x92285560, 0x922E7EF8, 0x923094D0, 0xC, 9,
     0x92AE1B00, 0x922856C8, 0x92337E68, 28, 0x922857CC, 30},
    // Metro V1 15574 (found by 17502's code patterns, 12 Dec): the same
    // scene code, but its press handler keeps "handled" in r29.
    {15574, 0x92272A50, 7, 0x92272A58, 0x922784B0, 0x92760E00, 0xC, 9,
     0x92A78100, 0x92272BC8, 0x9226B618, 28, 0x92272D74, 29},
};

uint32_t Branch(uint32_t from, uint32_t to, bool link) {
  return 0x48000000 | ((to - from) & 0x03FFFFFC) | (link ? 1 : 0);
}
}  // namespace

namespace {
// Blades' gamercard (seen in 1888 and 6770): a message handler of its
// gamercard element loads the scene GamerCard.xur (XamBuildGamercardResource-
// Locator, then XuiSceneCreate) and, without checking that it loaded, calls a
// method of the scene object it keeps at [element+0xC]. The only gamercard
// layout around is 17559 xam's, an XUI v8 scene the Blades XUI (v5) can't
// read, so the load fails, [element+0xC] stays 0 and 1888 crashes at boot
// (6770 the first time it shows a gamercard). Each such call gets a check:
// with no scene, the handler returns its own "can't" error (the path it
// already takes for an element it can't find) instead of crashing.
//
//   lwz r11, 0(r31)         ; the message
//   cmpwi cr6, r11, N
//   bne cr6, +0x2C          ; -> error (lis r3, 0x8007; ori r3, r3, 0x57)
//   bl LoadGamerCardScene   ; -> b cave
//   lwz r11, 0x50(r1)       ; the element
//   lwz r4, 4(r31)
//   lwz r11, 0xC(r11)       ; its scene - 0 if it didn't load
//   addi r3, r11, 8
//   lwz r11, 0(r3)          ; crash
void GuardGamercardScene(UserModule* module, uint32_t build) {
  auto* memory = kernel_state()->memory();
  const uint32_t base = module->xex_module()->base_address();
  auto word = [&](uint32_t address) {
    return xe::load_and_swap<uint32_t>(memory->TranslateVirtual(address));
  };
  auto write = [&](uint32_t address, uint32_t value) {
    // Code pages are read-only once loaded.
    if (auto heap = memory->LookupHeap(address)) {
      const uint32_t page = heap->page_size();
      heap->Protect(address & ~(page - 1), page,
                    kMemoryProtectRead | kMemoryProtectWrite);
    }
    xe::store_and_swap<uint32_t>(memory->TranslateVirtual(address), value);
  };
  // The code section and the free (zero) words past its end, from the image's
  // own PE header (little-endian).
  auto le32 = [&](uint32_t address) {
    return xe::load<uint32_t>(memory->TranslateVirtual(address));
  };
  auto le16 = [&](uint32_t address) {
    return xe::load<uint16_t>(memory->TranslateVirtual(address));
  };
  if (le16(base) != 0x5A4D) {  // MZ
    return;
  }
  const uint32_t pe = base + le32(base + 0x3C);
  if (le32(pe) != 0x00004550) {  // PE\0\0
    return;
  }
  const uint32_t section_count = le16(pe + 6);
  const uint32_t sections = pe + 24 + le16(pe + 20);
  uint32_t text_start = 0, text_end = 0, next_start = 0;
  for (uint32_t i = 0; i < section_count; ++i) {
    const uint32_t header = sections + i * 40;
    if (std::memcmp(memory->TranslateVirtual(header), ".text\0", 6) == 0) {
      text_start = base + le32(header + 12);
      text_end = text_start + le32(header + 8);
      if (i + 1 < section_count) {
        next_start = base + le32(header + 40 + 12);
      }
      break;
    }
  }
  if (!text_start || next_start <= text_end) {
    return;
  }
  const uint32_t kPattern[] = {0x81610050u, 0x809F0004u, 0x816B000Cu,
                               0x386B0008u, 0x81630000u};
  constexpr uint32_t kCaveWords = 8;
  uint32_t cave = xe::round_up(text_end, 16u);
  uint32_t guarded = 0;
  for (uint32_t at = text_start + 12; at + 24 <= text_end; at += 4) {
    if (word(at + 4) != kPattern[0] || word(at - 12) != 0x817F0000u ||
        (word(at - 8) & 0xFFFF0000u) != 0x2F0B0000u ||
        word(at - 4) != 0x409A002Cu ||
        (word(at) & 0xFC000003u) != 0x48000001u) {
      continue;
    }
    bool match = true;
    for (uint32_t i = 1; i < xe::countof(kPattern); ++i) {
      match &= word(at + 4 + i * 4) == kPattern[i];
    }
    if (!match) {
      continue;
    }
    if (cave + kCaveWords * 4 > next_start) {
      XELOGW(
          "Basically360: dashboard {}: no room left for the gamercard check "
          "at {:08X}",
          build, at);
      break;
    }
    bool free = true;
    for (uint32_t i = 0; i < kCaveWords; ++i) {
      free &= word(cave + i * 4) == 0;
    }
    if (!free) {
      break;
    }
    // bl's target, sign-extended from its 26-bit field.
    const int32_t offset = int32_t((word(at) & 0x03FFFFFCu) << 6) >> 6;
    const uint32_t load = at + uint32_t(offset);
    const uint32_t error = at - 4 + 0x2C;
    const uint32_t code[kCaveWords] = {
        Branch(cave + 0x00, load, true),     // bl LoadGamerCardScene
        0x81610050u,                         // lwz r11, 0x50(r1)
        0x816B000Cu,                         // lwz r11, 0xC(r11)
        0x2B0B0000u,                         // cmplwi cr6, r11, 0
        0x409A0008u,                         // bne cr6, +8
        Branch(cave + 0x14, error, false),   // b error (no scene)
        Branch(cave + 0x18, at + 4, false),  // b back (as before)
        0x4E800020u,  // blr (never reached; ends the code for Xenia's scan)
    };
    for (uint32_t i = 0; i < kCaveWords; ++i) {
      write(cave + i * 4, code[i]);
    }
    write(at, Branch(at, cave, false));
    cave += kCaveWords * 4;
    ++guarded;
  }
  if (guarded) {
    XELOGI(
        "Basically360: dashboard {}: {} gamercard handler(s) now check that "
        "GamerCard.xur loaded",
        build, guarded);
  }
}

// The media player's software WMA decoder (seen in Kinect 13604: the class
// the dashboard's Media Foundation picks for WMA audio, subtypes 0x160-0x163
// and 0x168) inherits a helper class that keeps a critical section at its
// +0xAC and exposes a second interface at its +4. That interface's vtable in
// the helper class has, in slot 3, a thunk (addi r3, r3, -4; b Method) that
// moves "this" back to the helper before calling Method, which locks
// [this+0xAC]. The decoder's own copy of that vtable has Method itself in
// slot 3, without the thunk, so its GetStreamCount / GetStreamLimits lock
// [helper+4+0xAC] - 4 bytes into the real critical section. There the "lock
// count" is the real one's recursion count (0, so "taken") and the event is
// never signalled, so the first such call waits forever: the playback
// session stops while building the sound path and every video with a sound
// track stays on "opening". (A console's kernel happens to let that wait
// through - the misread event's "signal state" is the real one's non-empty
// wait list head - which is why the dashboard shipped like this.)
//
// Repair: find each helper vtable slot that is such a thunk, then any other
// vtable that holds the thunk's target in the same slot with the same next
// four slots (the same interface, built from the same helper), and put the
// thunk there.
void RepairMissingThisThunks(UserModule* module, uint32_t build) {
  auto* memory = kernel_state()->memory();
  const uint32_t base = module->xex_module()->base_address();
  auto le32 = [&](uint32_t address) {
    return xe::load<uint32_t>(memory->TranslateVirtual(address));
  };
  auto le16 = [&](uint32_t address) {
    return xe::load<uint16_t>(memory->TranslateVirtual(address));
  };
  if (le16(base) != 0x5A4D) {  // MZ
    return;
  }
  const uint32_t pe = base + le32(base + 0x3C);
  if (le32(pe) != 0x00004550) {  // PE\0\0
    return;
  }
  const uint32_t section_count = le16(pe + 6);
  const uint32_t sections = pe + 24 + le16(pe + 20);
  uint32_t text_start = 0, text_end = 0;
  struct Range {
    uint32_t start, end;
  };
  std::vector<Range> data;
  for (uint32_t i = 0; i < section_count; ++i) {
    const uint32_t header = sections + i * 40;
    const uint32_t start = base + le32(header + 12);
    const uint32_t end = start + le32(header + 8);
    if (std::memcmp(memory->TranslateVirtual(header), ".text\0", 6) == 0) {
      text_start = start;
      text_end = end;
    } else if (std::memcmp(memory->TranslateVirtual(header), ".rdata\0", 7) ==
               0) {
      data.push_back({start, end});
    }
  }
  if (!text_start || data.empty()) {
    return;
  }
  auto word = [&](uint32_t address) {
    return xe::load_and_swap<uint32_t>(memory->TranslateVirtual(address));
  };
  auto in_text = [&](uint32_t address) {
    return address >= text_start && address + 8 <= text_end && !(address & 3);
  };
  // Target of an "addi r3, r3, -4; b Target" thunk, or 0.
  auto thunk_target = [&](uint32_t address) -> uint32_t {
    if (!in_text(address) || word(address) != 0x3863FFFCu) {
      return 0;
    }
    const uint32_t b = word(address + 4);
    if ((b & 0xFC000003u) != 0x48000000u) {
      return 0;
    }
    const int32_t offset = int32_t((b & 0x03FFFFFCu) << 6) >> 6;
    return address + 4 + uint32_t(offset);
  };
  // Target -> the vtable slots that hold a thunk to it.
  constexpr uint32_t kSameSlotsAfter = 4;
  std::map<uint32_t, std::vector<uint32_t>> thunk_slots;
  for (const auto& range : data) {
    for (uint32_t at = range.start; at + 4 <= range.end; at += 4) {
      const uint32_t value = word(at);
      if (!in_text(value)) {
        continue;
      }
      const uint32_t target = thunk_target(value);
      if (target && at + 4 + kSameSlotsAfter * 4 <= range.end) {
        thunk_slots[target].push_back(at);
      }
    }
  }
  uint32_t repaired = 0;
  for (const auto& range : data) {
    for (uint32_t at = range.start; at + 4 + kSameSlotsAfter * 4 <= range.end;
         at += 4) {
      auto found = thunk_slots.find(word(at));
      if (found == thunk_slots.end()) {
        continue;
      }
      for (const uint32_t slot : found->second) {
        // The same next slots, all different methods (not a row of
        // pure-virtual stubs, which many unrelated vtables share)...
        bool same = true;
        for (uint32_t i = 1; i <= kSameSlotsAfter && same; ++i) {
          const uint32_t method = word(at + i * 4);
          same = method == word(slot + i * 4) && in_text(method);
          for (uint32_t j = 1; j < i && same; ++j) {
            same = method != word(at + j * 4);
          }
        }
        // ...in a vtable of a second interface: its own IUnknown slots
        // before this one are thunks too.
        bool secondary = false;
        for (uint32_t i = 1; i <= 3 && at - i * 4 >= range.start; ++i) {
          secondary |= thunk_target(word(at - i * 4)) != 0;
        }
        if (!same || !secondary) {
          continue;
        }
        const uint32_t thunk = word(slot);
        XELOGI(
            "Basically360: dashboard {}: vtable slot {:08X} called {:08X} "
            "without moving \"this\" (as {:08X} does) - now goes through "
            "{:08X}",
            build, at, found->first, slot, thunk);
        if (auto heap = memory->LookupHeap(at)) {
          const uint32_t page = heap->page_size();
          heap->Protect(at & ~(page - 1), page,
                        kMemoryProtectRead | kMemoryProtectWrite);
        }
        xe::store_and_swap<uint32_t>(memory->TranslateVirtual(at), thunk);
        ++repaired;
        break;
      }
    }
  }
  if (repaired) {
    XELOGI("Basically360: dashboard {}: {} vtable slot(s) repaired", build,
           repaired);
  }
}

// NXE 7356 to 7371 check Microsoft's signature on every Epix page themselves
// (a "YTGR" header verified through XeKeysVerifyRSASignature) instead of
// asking xam (XamVerifyXSignerSignature, as 8495 and later do). The pretend
// Xbox LIVE's pages carry no signature, so the check fails and the dash shows
// "Some Xbox LIVE content is temporarily unavailable (8b010008)" with an
// empty Xbox LIVE channel. Their own checker already takes an unsigned page
// (TRUST_E_NOSIGNATURE) on a development console when "signedcontentonly"
// is off:
//   rlwinm r11, r11, 0, 27, 27   ; XboxHardwareInfo->Flags & 0x10
//   cmplwi cr6, r11, 0x10
//   bne    cr6, fail             ; <- not a development console
//   lis/addi r11, settings
//   lwz    r11, 0x24(r11)        ; signedcontentonly
//   cmpwi  cr6, r11, 0
//   bne    cr6, fail
//   lis/ori r11, 0x800B0100      ; TRUST_E_NOSIGNATURE -> accepted
// Drop the console check (only the first bne), so the pages are taken as
// they are, as xam's XamVerifyXSignerSignature does for later dashboards.
void AcceptUnsignedEpixPages(UserModule* module, uint32_t build) {
  if (!cvars::b360_local_live) {
    return;
  }
  auto* memory = kernel_state()->memory();
  const uint32_t base = module->xex_module()->base_address();
  auto le32 = [&](uint32_t address) {
    return xe::load<uint32_t>(memory->TranslateVirtual(address));
  };
  auto le16 = [&](uint32_t address) {
    return xe::load<uint16_t>(memory->TranslateVirtual(address));
  };
  if (le16(base) != 0x5A4D) {  // MZ
    return;
  }
  const uint32_t pe = base + le32(base + 0x3C);
  if (le32(pe) != 0x00004550) {  // PE\0\0
    return;
  }
  const uint32_t section_count = le16(pe + 6);
  const uint32_t sections = pe + 24 + le16(pe + 20);
  uint32_t text_start = 0, text_end = 0;
  for (uint32_t i = 0; i < section_count; ++i) {
    const uint32_t header = sections + i * 40;
    if (std::memcmp(memory->TranslateVirtual(header), ".text\0", 6) == 0) {
      text_start = base + le32(header + 12);
      text_end = text_start + le32(header + 8);
      break;
    }
  }
  if (!text_start) {
    return;
  }
  struct Word {
    uint32_t mask, value;
  };
  static constexpr Word kPattern[] = {
      {0xFFFFFFFFu, 0x556B06F6u},  // rlwinm r11, r11, 0, 27, 27
      {0xFFFFFFFFu, 0x2B0B0010u},  // cmplwi cr6, r11, 0x10
      {0xFFFF0003u, 0x409A0000u},  // bne cr6, fail
      {0xFFFF0000u, 0x3D600000u},  // lis r11, settings@h
      {0xFFFF0000u, 0x396B0000u},  // addi r11, r11, settings@l
      {0xFFFFFFFFu, 0x816B0024u},  // lwz r11, 0x24(r11)
      {0xFFFFFFFFu, 0x2F0B0000u},  // cmpwi cr6, r11, 0
      {0xFFFF0003u, 0x409A0000u},  // bne cr6, fail
      {0xFFFFFFFFu, 0x3D60800Bu},  // lis r11, 0x800B
      {0xFFFFFFFFu, 0x616B0100u},  // ori r11, r11, 0x0100
  };
  constexpr uint32_t kLength = uint32_t(std::size(kPattern)) * 4;
  for (uint32_t at = text_start; at + kLength <= text_end; at += 4) {
    bool match = true;
    for (uint32_t i = 0; match && i < std::size(kPattern); ++i) {
      const uint32_t w =
          xe::load_and_swap<uint32_t>(memory->TranslateVirtual(at + i * 4));
      match = (w & kPattern[i].mask) == kPattern[i].value;
    }
    if (!match) {
      continue;
    }
    const uint32_t branch = at + 8;
    if (auto heap = memory->LookupHeap(branch)) {
      const uint32_t page = heap->page_size();
      heap->Protect(branch & ~(page - 1), page,
                    kMemoryProtectRead | kMemoryProtectWrite);
    }
    xe::store_and_swap<uint32_t>(memory->TranslateVirtual(branch),
                                 0x60000000u);  // nop
    XELOGI(
        "Basically360: dashboard {}: Epix pages without Microsoft's "
        "signature accepted (check at {:08X})",
        build, at);
  }
}
// Kinect beta 12209's home page (XM_INIT at 0x921C3090) gives up when its
// AvatarWaveIndicatorScene can't be made (0x921C23E8, its call at
// 0x921C328C): that scene's init loads controlpack's Wavatar.AvatarAnimation,
// which fails while avatars are off (XamAvatarInitialize fails), so the hub
// is torn down and the dash sits on the loading spinner. 12275 and every
// later build ignore that result; make 12209 do the same (the blt after the
// call becomes a nop - r31 is set again by the next call).
void IgnoreWaveIndicatorFailure(UserModule* module, uint32_t build) {
  if (build != 12209) {
    return;
  }
  auto* memory = kernel_state()->memory();
  auto word = [&](uint32_t address) {
    return xe::load_and_swap<uint32_t>(memory->TranslateVirtual(address));
  };
  constexpr uint32_t kCall = 0x921C328C;
  if (word(kCall - 4) != 0x7FA3EB78u ||  // mr r3, r29
      word(kCall) != 0x4BFFF15Du ||      // bl 0x921C23E8
      word(kCall + 4) != 0x7C7F1B79u ||  // or. r31, r3, r3
      word(kCall + 8) != 0x4180006Cu) {  // blt 0x921C3300
    return;
  }
  const uint32_t branch = kCall + 8;
  if (auto heap = memory->LookupHeap(branch)) {
    const uint32_t page = heap->page_size();
    heap->Protect(branch & ~(page - 1), page,
                  kMemoryProtectRead | kMemoryProtectWrite);
  }
  xe::store_and_swap<uint32_t>(memory->TranslateVirtual(branch),
                               0x60000000u);  // nop
  XELOGI(
      "Basically360: dashboard 12209: home page no longer needs the avatar "
      "wave indicator (check at {:08X})",
      branch);
}

// Kinect dashboards (12416 and later) start their LivePack (livepack.xex +
// mediasite.xzp: the Friends channel, Marketplace details, the friends and
// messages counted by the gamertag) only when
// XamPackageManagerGetExperienceMode gives flag 2 (the "full experience"
// package). That flag also starts Kinect first-time setup
// (dash.firstuse.xex, which isn't there), so instead the check in front of
// the LivePack start (13604: 0x9216F654) becomes a nop, when the pretend Xbox
// LIVE's files have a Kinect livepack for this build or an older one (Xbox LIVE
// web\storage\system\<build>).
// rlwinm. rX, rX, 0, 30, 30; beq skip; li r4, 5; mr r3, rY; bl
// The first Metro dashboards (up to 15574: 0x92173ED4) have the same check in
// front of a smaller LivePack of their own, which only counts the friends and
// messages. They ask it whether it fits (LivePack_CheckVersion) before using
// it, so a newer build's will do.
void StartLivePack(UserModule* module, uint32_t build) {
  if (build < 11000 || build >= 16000 || !cvars::b360_local_live) {
    return;
  }
  const bool metro = build >= 14000;
  bool have_livepack = false;
  std::error_code error;
  const auto system = b360web::WebRoot() / "storage" / "system";
  for (auto it = std::filesystem::directory_iterator(system, error);
       !error && it != std::filesystem::directory_iterator();
       it.increment(error)) {
    // Only a Kinect livepack made for this build or an older one: 12416
    // crashes with 12581's (newer) or 9199's (NXE).
    const std::string folder = xe::path_to_utf8(it->path().filename());
    if (folder.empty() || folder.size() > 6 ||
        folder.find_first_not_of("0123456789") != std::string::npos) {
      continue;
    }
    const uint32_t pack = uint32_t(std::stoul(folder));
    if (metro ? pack < 14000 || pack >= 16000 : pack > build || pack < 11000) {
      continue;
    }
    if (std::filesystem::is_regular_file(it->path() / "livepack.xex", error)) {
      have_livepack = true;
      break;
    }
  }
  if (!have_livepack) {
    return;
  }
  auto* memory = kernel_state()->memory();
  const uint32_t base = module->xex_module()->base_address();
  auto le32 = [&](uint32_t address) {
    return xe::load<uint32_t>(memory->TranslateVirtual(address));
  };
  auto le16 = [&](uint32_t address) {
    return xe::load<uint16_t>(memory->TranslateVirtual(address));
  };
  if (le16(base) != 0x5A4D || le32(base + 0x3C) == 0) {  // MZ
    return;
  }
  const uint32_t pe = base + le32(base + 0x3C);
  if (le32(pe) != 0x00004550) {  // PE\0\0
    return;
  }
  const uint32_t section_count = le16(pe + 6);
  const uint32_t sections = pe + 24 + le16(pe + 20);
  uint32_t text_start = 0, text_end = 0;
  for (uint32_t i = 0; i < section_count; ++i) {
    const uint32_t header = sections + i * 40;
    if (std::memcmp(memory->TranslateVirtual(header), ".text\0", 6) == 0) {
      text_start = base + le32(header + 12);
      text_end = text_start + le32(header + 8);
      break;
    }
  }
  if (!text_start) {
    return;
  }
  static const struct {
    uint32_t mask, value;
  } kPattern[] = {
      {0xFC00FFFFu, 0x540007BDu},  // rlwinm. rX, rX, 0, 30, 30
      {0xFFFF0003u, 0x41820000u},  // beq skip
      {0xFFFFFFFFu, 0x38800005u},  // li r4, 5
      {0xFC1F07FFu, 0x7C030378u},  // mr r3, rY
      {0xFC000003u, 0x48000001u},  // bl
  };
  constexpr uint32_t kLength = uint32_t(std::size(kPattern)) * 4;
  for (uint32_t at = text_start; at + kLength <= text_end; at += 4) {
    bool match = true;
    for (uint32_t i = 0; match && i < std::size(kPattern); ++i) {
      const uint32_t w =
          xe::load_and_swap<uint32_t>(memory->TranslateVirtual(at + i * 4));
      match = (w & kPattern[i].mask) == kPattern[i].value;
    }
    if (!match) {
      continue;
    }
    const uint32_t branch = at + 4;
    if (auto heap = memory->LookupHeap(branch)) {
      const uint32_t page = heap->page_size();
      heap->Protect(branch & ~(page - 1), page,
                    kMemoryProtectRead | kMemoryProtectWrite);
    }
    xe::store_and_swap<uint32_t>(memory->TranslateVirtual(branch),
                                 0x60000000u);  // nop
    XELOGI(
        "Basically360: dashboard {}: LivePack starts without the full "
        "experience flag (check at {:08X})",
        build, branch);
    break;
  }
}
}  // namespace

void PatchDashCode(UserModule* module) {
  if (!module || module->title_id() != kDashboardID || !module->xex_module()) {
    return;
  }
  const xex2_opt_execution_info* info =
      module->xex_module()->opt_execution_info();
  if (!info) {
    return;
  }
  const uint32_t build = info->version().build;
  GuardGamercardScene(module, build);
  RepairMissingThisThunks(module, build);
  AcceptUnsignedEpixPages(module, build);
  IgnoreWaveIndicatorFailure(module, build);
  StartLivePack(module, build);
  // Only with the patched package (the one with the Dashboard row) in place.
  std::error_code error;
  if (!std::filesystem::is_regular_file(
          PatchesFolder() / std::to_string(build) / "consoles.xzp", error)) {
    return;
  }
  auto* memory = kernel_state()->memory();
  for (const auto& c : kDashCode) {
    if (c.build != build) {
      continue;
    }
    auto word = [&](uint32_t address) {
      return xe::load_and_swap<uint32_t>(memory->TranslateVirtual(address));
    };
    if (word(c.index_at) != (0x38800000u | c.index_old) ||
        word(c.call_at) != Branch(c.call_at, c.set_enable, true) ||
        word(c.press_at) != 0x38800000u ||
        word(c.press_at + 4) != Branch(c.press_at + 4, c.get_cursel, true)) {
      XELOGW(
          "Basically360: dashboard {}'s code isn't the one expected; "
          "Initial Setup and the Dashboard screens left as they are",
          build);
      return;
    }
    // The scene class (System Settings') also runs the Dashboard screens,
    // whose lists have other rows: only System Settings' list (its row count
    // tells it apart) gets its Initial Setup row greyed. r5 (enabled or not)
    // waits in the caller's frame across the count call.
    const uint32_t list = 0x807F0000u | c.list_offset;  // lwz r3, off(r31)
    const uint32_t back = c.call_at + 4;
    const uint32_t cave[] = {
        0x90A10058u,                                // stw r5, 0x58(r1)
        list,                                       // lwz r3, list(r31)
        Branch(c.cave + 0x08, c.get_count, true),   // bl XuiListGetItemCount
        0x2C030000u | c.system_rows,                // cmpwi r3, system_rows
        0x40820014u,                                // bne +0x14 (to the b)
        list,                                       // lwz r3, list(r31)
        0x38800000u | (c.index_old + 1),            // li r4, Initial Setup
        0x80A10058u,                                // lwz r5, 0x58(r1)
        Branch(c.cave + 0x20, c.set_enable, true),  // bl XuiListSetItemEnable
        Branch(c.cave + 0x24, back, false),         // b back
        0x4E800020u,  // blr (never reached; ends the code for Xenia's scan)
    };
    auto write = [&](uint32_t address, uint32_t value) {
      // Code (and .reloc) pages are read-only once loaded.
      if (auto heap = memory->LookupHeap(address)) {
        const uint32_t page = heap->page_size();
        heap->Protect(address & ~(page - 1), page,
                      kMemoryProtectRead | kMemoryProtectWrite);
      }
      xe::store_and_swap<uint32_t>(memory->TranslateVirtual(address), value);
    };
    for (uint32_t i = 0; i < xe::countof(cave); ++i) {
      write(c.cave + i * 4, cave[i]);
    }
    write(c.call_at, Branch(c.call_at, c.cave, false));
    // Pressing a row: in System Settings, the Dashboard row (index_old, where
    // Initial Setup was) is left to its NavPath and Initial Setup (one lower)
    // runs as index_old did; in any other list of the scene (the Dashboard
    // screens) the handler's own rows don't apply - every row goes to its
    // NavPath.
    const uint32_t p = c.cave + 0x40;
    const uint32_t list_of_this =
        0x80600000u | (uint32_t(c.this_reg) << 16) | c.list_offset;
    const uint32_t stw_handled = 0x91600000u | (uint32_t(c.handled_reg) << 16);
    const uint32_t press[] = {
        list_of_this,                             // 00 lwz r3, list(this)
        Branch(p + 0x04, c.get_count, true),      // 04 bl XuiListGetItemCount
        0x2C030000u | c.system_rows,              // 08 cmpwi r3, system_rows
        0x41820010u,                              // 0C beq 1C
        0x39600000u,                              // 10 li r11, 0
        stw_handled,                              // 14 stw r11, 0(handled)
        Branch(p + 0x18, c.press_none, false),    // 18 b "not handled"
        list_of_this,                             // 1C lwz r3, list(this)
        0x38800000u,                              // 20 li r4, 0
        Branch(p + 0x24, c.get_cursel, true),     // 24 bl XuiListGetCurSel
        0x2C030000u | c.index_old,                // 28 cmpwi r3, Dashboard
        0x4182FFE4u,                              // 2C beq 10
        0x2C030000u | (c.index_old + 1),          // 30 cmpwi r3, Initial Setup
        0x40820008u,                              // 34 bne 3C
        0x38600000u | c.index_old,                // 38 li r3, index_old
        Branch(p + 0x3C, c.press_at + 8, false),  // 3C b back
        0x4E800020u,                              // 40 blr (end for the scan)
    };
    for (uint32_t i = 0; i < xe::countof(press); ++i) {
      write(p + i * 4, press[i]);
    }
    write(c.press_at, Branch(c.press_at, p, false));
    XELOGI(
        "Basically360: dashboard {}: Initial Setup's greying and press moved "
        "to row {} of System Settings ({} rows) only",
        build, c.index_old + 2, c.system_rows);
    return;
  }
}

}  // namespace b360
}  // namespace xam
}  // namespace kernel
}  // namespace xe

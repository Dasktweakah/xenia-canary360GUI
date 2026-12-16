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
#include "xenia/kernel/xam/b360_relaunch.h"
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

// Starts Xenia again on target (a dash.xex) with options added to this one's
// command line: faded over (b360_dash_fade_ms) or a plain restart. Doesn't
// return when that works; false if it couldn't start (still running here).
static bool StartDashboard(const std::string& target,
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
  XELOGI("Basically360: switching to dashboard {} ({})", build, target);
  if (!StartDashboard(target, options)) {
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
  const std::string target = CommandLineTarget();
  std::error_code error;
  if (target.empty() ||
      !std::filesystem::is_regular_file(xe::to_path(target), error)) {
    XELOGE(
        "Basically360: xam asked to start the dashboard again ({}), but this "
        "Xenia wasn't started on a dash.xex file it can start again",
        module_path);
    return false;
  }
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (switching_) {
      return true;
    }
    switching_ = true;
  }
  XELOGI(
      "Basically360: xam asked to start the dashboard again ({}) - Xbox Home: "
      "starting {} again",
      module_path, target);
  if (!StartDashboard(target, {})) {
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
// Blades' gamercard (seen in 1888 and 6770). Its XuiGamerCard element loads
// the scene GamerCard.xur (XamBuildGamercardResourceLocator, then
// XuiSceneCreate) and keeps the scene's object at [element+0xC]. The only
// gamercard layout around is 17559 xam's, an XUI v8 scene the Blades XUI (v5)
// can't read, so the load always fails, and then:
//  - creating the element fails (its create handler returns the load's
//    error), which makes every signed-in blade page (they all hold a
//    gamercard) come up empty;
//  - its message and property handlers use [element+0xC] without checking
//    it, so 1888 crashed at boot (PC 921A5C14).
// When the load fails, the loader now gives the element a stand-in scene
// object - a vtable whose methods all return S_OK, and zero properties - and
// returns S_OK. The element's interface query (asked by the blades for real
// gamercard work) still answers "no gamercard" for the stand-in. The blades
// then show their pages, without a gamercard.
//
// The loader's tail (r29 = the element, r30 = &[element+8], the handle):
//   addi r4, r29, 0xC       ; XuiObjectFromHandle(handle, &[element+0xC])
//   lwz r3, 0(r30)
//   bl XuiObjectFromHandle
//   or. r31, r3, r3
//   bge +0x14
//   lwz r3, 0(r30)          ; failed: destroy the scene
//   bl XuiDestroyObject
//   li r11, 0
//   stw r11, 0(r30)
//   mr r3, r31
//   addi r1, r1, frame      ; <- every path out of the loader (r3 < 0: failed)
//   b __restgprlr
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
  struct Word {
    uint32_t value, mask;
  };
  const Word kTail[] = {
      {0x389D000Cu, 0xFFFFFFFFu}, {0x807E0000u, 0xFFFFFFFFu},
      {0x48000001u, 0xFC000003u}, {0x7C7F1B79u, 0xFFFFFFFFu},
      {0x40800014u, 0xFFFFFFFFu}, {0x807E0000u, 0xFFFFFFFFu},
      {0x48000001u, 0xFC000003u}, {0x39600000u, 0xFFFFFFFFu},
      {0x917E0000u, 0xFFFFFFFFu}, {0x7FE3FB78u, 0xFFFFFFFFu},
      {0x38210000u, 0xFFFF0000u}, {0x48000000u, 0xFC000003u},
  };
  // The element's query for its gamercard's interface (message 0x08000003,
  // answered with [element+0xC]+8, or 0 with no scene): the stand-in has to
  // answer 0 there, or the blades call into it for real gamercard work and
  // stop taking input.
  const Word kQuery[] = {
      {0x3D200800u, 0xFFFFFFFFu}, {0x61290003u, 0xFFFFFFFFu},
      {0x7F0A4840u, 0xFFFFFFFFu}, {0x409A0000u, 0xFFFF0003u},
      {0x39200001u, 0xFFFFFFFFu}, {0x814B0010u, 0xFFFFFFFFu},
      {0x912B0008u, 0xFFFFFFFFu}, {0x8163000Cu, 0xFFFFFFFFu},
      {0x280B0000u, 0xFFFFFFFFu}, {0x396B0008u, 0xFFFFFFFFu},
  };
  auto find = [&](const Word* pattern, size_t count) -> uint32_t {
    for (uint32_t at = text_start; at + count * 4 <= text_end; at += 4) {
      bool match = true;
      for (uint32_t i = 0; match && i < count; ++i) {
        match = (word(at + i * 4) & pattern[i].mask) == pattern[i].value;
      }
      if (match) {
        return at;
      }
    }
    return 0;
  };
  constexpr uint32_t kCaveBytes = 0x70;
  const uint32_t cave = xe::round_up(text_end, 16u);
  const uint32_t at = find(kTail, xe::countof(kTail));
  const uint32_t query = find(kQuery, xe::countof(kQuery));
  if (!at || !query) {
    return;
  }
  if (cave + kCaveBytes > next_start) {
    XELOGW("Basically360: dashboard {}: no room for the gamercard stand-in",
           build);
    return;
  }
  for (uint32_t i = 0; i < kCaveBytes; i += 4) {
    if (word(cave + i) != 0) {
      return;
    }
  }
  const uint32_t exit = at + 0x28;  // addi r1, r1, frame
  // The stand-in object (o): its methods (one "li r3, 0; blr") at o+0, its
  // vtable pointer at o+8, the vtable at o+0x10, and zero properties up to
  // o+0x30 (the property handlers read o+0x20 and o+0x24).
  const uint32_t o = cave + 0x20;
  // clang-format off
  const uint32_t code[] = {
      // The loader's exit: a failed load leaves the stand-in, and S_OK.
      0x2C030000u,                            // 00 cmpwi r3, 0
      0x40800014u,                            // 04 bge 18 (loaded)
      0x3D600000u | (o >> 16),                // 08 lis r11, o@h
      0x616B0000u | (o & 0xFFFF),             // 0C ori r11, r11, o@l
      0x917D000Cu,                            // 10 stw r11, 0xC(r29)
      0x38600000u,                            // 14 li r3, 0
      word(exit),                             // 18 addi r1, r1, frame
      Branch(cave + 0x1C, exit + 4, false),   // 1C b __restgprlr
      // The stand-in.
      0x38600000u,                            // 20 o: li r3, 0
      0x4E800020u,                            // 24    blr
      o + 0x10,                               // 28 o+8: its vtable
      0,                                      // 2C
      o, o, o, o,                             // 30 the vtable
      0, 0, 0, 0,                             // 40 o+0x20 (properties)
      // The interface query: the stand-in counts as no scene.
      0x8163000Cu,                            // 50 lwz r11, 0xC(r3)
      0x3D800000u | (o >> 16),                // 54 lis r12, o@h
      0x618C0000u | (o & 0xFFFF),             // 58 ori r12, r12, o@l
      0x7F0B6040u,                            // 5C cmplw cr6, r11, r12
      0x409A0008u,                            // 60 bne cr6, 68
      0x39600000u,                            // 64 li r11, 0
      0x280B0000u,                            // 68 cmplwi r11, 0
      Branch(cave + 0x6C, query + 0x24, false),  // 6C b back (addi r11, 8)
  };
  // clang-format on
  static_assert(sizeof(code) == kCaveBytes);
  for (uint32_t i = 0; i < xe::countof(code); ++i) {
    write(cave + i * 4, code[i]);
  }
  write(exit, Branch(exit, cave, false));
  write(query + 0x1C, Branch(query + 0x1C, cave + 0x50, false));
  XELOGI(
      "Basically360: dashboard {}: the gamercard gets a stand-in when "
      "GamerCard.xur can't load (loader {:08X}, query {:08X})",
      build, at, query);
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

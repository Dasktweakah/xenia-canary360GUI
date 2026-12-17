/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Basically360: the console's boot animation before the dashboard.          *
 ******************************************************************************
 */

#include "xenia/kernel/xam/b360_boot_anim.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "xenia/base/clock.h"
#include "xenia/base/cvar.h"
#include "xenia/base/filesystem.h"
#include "xenia/base/logging.h"
#include "xenia/base/string.h"
#include "xenia/base/threading.h"
#include "xenia/cpu/thread_state.h"
#include "xenia/gpu/graphics_system.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/title_id_utils.h"
#include "xenia/kernel/util/shim_utils.h"
#include "xenia/kernel/util/xex2_info.h"
#include "xenia/kernel/xam/b360_startup_hold.h"

DEFINE_string(
    b360_boot_animation, "auto",
    "Basically360: the console's boot animation, played before a dashboard "
    "starts (as the 360 does at power-on). \"auto\": the one of the "
    "dashboard's era from \"b360\\Boot animations\" beside xenia_canary.exe - "
    "Original\\bootanim.xex for Blades and NXE (before 11000), "
    "Kinect\\bootanim.xex for Kinect (11000-13999), Metro\\bootanim.xex for "
    "Metro (14000 and up); skipped if that file isn't there. A path to a "
    "bootanim.xex: always that one. \"off\": none. Also played after "
    "switching dashboard versions (b360_boot_animation_on_switch), not after "
    "Xbox Home (the screen fades over instead).",
    "Kernel");

DEFINE_uint32(
    b360_boot_animation_ms, 12000,
    "Basically360: how long the boot animation may hold its last pose "
    "before the dashboard takes over, counted (in milliseconds of the "
    "360's own time) from its first frame. The Kinect and Metro ones end by "
    "themselves sooner; the original (Blades/NXE) one holds its logo until "
    "told.",
    "Kernel");

DEFINE_bool(
    b360_boot_animation_overlap, true,
    "Basically360: as on the console, the dashboard loads while the boot "
    "animation plays (its first graphics call waits for the animation to "
    "end). false: the dashboard only starts once the animation is over.",
    "Kernel");

DEFINE_bool(
    b360_boot_animation_on_switch, true,
    "Basically360: play the boot animation (and the dashboard's loading "
    "screen) after switching to another dashboard version too, as if the "
    "console had been started on that version.",
    "Kernel");

DEFINE_bool(b360_switched_dash, false,
            "Basically360: set by a dashboard version switch for the Xenia "
            "it starts (the boot animation plays there, see "
            "b360_boot_animation_on_switch).",
            "Kernel");

DECLARE_uint32(b360_fade_from_pid);

namespace xe {
namespace kernel {
namespace xam {
namespace b360 {

namespace {

using Clock = std::chrono::steady_clock;

// While the boot animation plays: its image (calls from its code go
// through), and the dashboard's graphics calls wait on over_cv_.
std::mutex mutex_;
std::condition_variable over_cv_;
bool playing_ = false;
uint32_t anim_begin_ = 0;
uint32_t anim_end_ = 0;

// Longest the animation may take in real time, whatever the guest clock says.
constexpr auto kMaxAnimation = std::chrono::seconds(300);
// Longest to wait for its first frame before telling it to finish.
constexpr auto kMaxFirstFrame = std::chrono::seconds(60);

std::string Lower(std::string s) {
  std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  return s;
}

const char* EraFolder(uint32_t dash_build) {
  if (dash_build < 11000) {
    return "Original";  // Blades and NXE (up to 9199): the 2005 animation.
  }
  if (dash_build < 14000) {
    return "Kinect";  // Kinect (betas from 11025, retail to 13604): 2010.
  }
  return "Metro";  // Metro V1 (14xxx-15574) and V2: the 17559 update's.
}

std::filesystem::path PickBootAnimation(uint32_t dash_build) {
  const std::string setting = cvars::b360_boot_animation;
  const std::string lower = Lower(setting);
  if (lower.empty() || lower == "off" || lower == "none" || lower == "0" ||
      lower == "false") {
    return {};
  }
  if (lower != "auto") {
    return xe::to_path(setting);
  }
  return xe::filesystem::GetExecutableFolder() / "b360" / "Boot animations" /
         EraFolder(dash_build) / "bootanim.xex";
}

// Runs one of the boot animation's exports on a guest thread of its own with
// r3 = arg, and waits for it to return (up to timeout).
bool CallExport(uint32_t address, uint32_t arg,
                std::chrono::milliseconds timeout, const char* name) {
  auto call = object_ref<XThread>(
      new XThread(kernel_state(), 64 * 1024, 0, address, arg, 0, true, false));
  call->set_name(name);
  if (XFAILED(call->Create())) {
    XELOGE("Basically360: boot animation - couldn't start {}", name);
    return false;
  }
  return xe::threading::Wait(call->thread(), false, timeout) ==
         xe::threading::WaitResult::kSuccess;
}

}  // namespace

void WaitForBootAnimation(const char* call) {
  std::unique_lock<std::mutex> lock(mutex_);
  if (!playing_) {
    return;
  }
  auto* thread = XThread::GetCurrentThread();
  if (!thread || !thread->thread_state()) {
    return;
  }
  const uint32_t lr = uint32_t(thread->thread_state()->context()->lr);
  if (lr >= anim_begin_ && lr < anim_end_) {
    return;  // The boot animation's own call.
  }
  XELOGI(
      "Basically360: {} (from {:08X}, thread {}) waits for the boot "
      "animation to end",
      call, lr, thread->thread_name());
  over_cv_.wait(lock, [] { return !playing_; });
  XELOGI("Basically360: {} goes on", call);
}

namespace {
bool PlayBootAnimation(const object_ref<UserModule>& dash,
                       const object_ref<XThread>& dash_thread);
}  // namespace

namespace {
// The console's start-up: a fresh Xenia, or one started by a dashboard
// version switch (not Xbox Home, which only restarts the same dashboard).
bool ConsoleStartUp() {
  return !cvars::b360_fade_from_pid ||
         (cvars::b360_switched_dash && cvars::b360_boot_animation_on_switch);
}
}  // namespace

bool StartBootAnimation(const object_ref<UserModule>& dash,
                        const object_ref<XThread>& dash_thread) {
  if (PlayBootAnimation(dash, dash_thread)) {
    return true;
  }
  // No animation: the dashboard's loading screen still comes first, but
  // only at the console's start-up (not for a game or a dashboard switch).
  if (dash && kernel_state()->title_id() == kDashboardID && ConsoleStartUp()) {
    BeginStartupHold();
  } else {
    SkipStartupHold();
  }
  return false;
}

namespace {
bool PlayBootAnimation(const object_ref<UserModule>& dash,
                       const object_ref<XThread>& dash_thread) {
  if (!dash || !dash_thread) {
    return false;
  }
  // Only before a dashboard, and not when this Xenia takes over from another
  // for Xbox Home (that one fades over); a version switch plays it.
  if (kernel_state()->title_id() != kDashboardID || !ConsoleStartUp()) {
    return false;
  }
  // A boot animation launched on its own (no entry point) plays by itself.
  if (!dash->entry_point()) {
    return false;
  }

  uint32_t dash_build = 0;
  xex2_opt_execution_info* exec_info = nullptr;
  if (XSUCCEEDED(dash->GetOptHeader(XEX_HEADER_EXECUTION_INFO, &exec_info)) &&
      exec_info) {
    dash_build = exec_info->version().build;
  }

  const std::filesystem::path path = PickBootAnimation(dash_build);
  if (path.empty()) {
    return false;
  }
  std::error_code ec;
  if (!std::filesystem::is_regular_file(path, ec)) {
    XELOGI("Basically360: no boot animation for dashboard {} ({} isn't there)",
           dash_build, xe::path_to_utf8(path));
    return false;
  }

  std::vector<uint8_t> data;
  {
    std::ifstream file(path, std::ios::binary);
    data.assign(std::istreambuf_iterator<char>(file),
                std::istreambuf_iterator<char>());
  }
  if (data.empty()) {
    XELOGE("Basically360: couldn't read the boot animation {}",
           xe::path_to_utf8(path));
    return false;
  }

  // Loaded as the console's flash holds it (it is never the title's module).
  auto anim = kernel_state()->LoadUserModuleFromMemory(
      "bootanim.xex", data.data(), data.size());
  if (!anim) {
    XELOGE("Basically360: couldn't load the boot animation {}",
           xe::path_to_utf8(path));
    return false;
  }
  if (XFAILED(kernel_state()->FinishLoadingUserModule(anim, false))) {
    XELOGE("Basically360: couldn't set up the boot animation {}",
           xe::path_to_utf8(path));
    return false;
  }
  const uint32_t play = anim->GetProcAddressByOrdinal(1);
  const uint32_t finish = anim->GetProcAddressByOrdinal(2);
  if (anim->entry_point() || !play) {
    XELOGE("Basically360: {} isn't a boot animation (no export 1)",
           xe::path_to_utf8(path));
    return false;
  }

  const uint64_t swaps_before =
      gpu::GraphicsSystem::swap_count.load(std::memory_order_relaxed);
  auto anim_thread = object_ref<XThread>(new XThread(
      kernel_state(), std::max<uint32_t>(anim->stack_size(), 256 * 1024), 0,
      play, anim->hmodule_ptr(), 0, true, false));
  anim_thread->set_name("Boot animation");
  if (XFAILED(anim_thread->Create())) {
    XELOGE("Basically360: couldn't start the boot animation thread");
    return false;
  }

  // As on the console, the dashboard starts loading at once; its first
  // graphics call (WaitForBootAnimation in the Vd* exports) waits for the
  // animation to be over. Without b360_boot_animation_overlap, the
  // dashboard doesn't start until then (one more suspend: the launcher's
  // Resume only takes this one back off).
  const bool overlap = cvars::b360_boot_animation_overlap;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    anim_begin_ = anim->xex_module()->base_address();
    anim_end_ = anim_begin_ + anim->xex_module()->image_size();
    playing_ = true;
  }
  if (!overlap) {
    dash_thread->Suspend();
  }

  XELOGI(
      "Basically360: playing the boot animation {} (export 1 {:08X}) before "
      "dashboard {}",
      xe::path_to_utf8(path), play, dash_build);

  std::thread([anim, anim_thread, dash_thread, finish, swaps_before,
               overlap]() {
    xe::threading::set_name("Basically360 boot animation");
    const auto start = Clock::now();

    // Its first frame: by then it has set up what export 2 writes to.
    while (gpu::GraphicsSystem::swap_count.load(std::memory_order_relaxed) ==
               swaps_before &&
           Clock::now() - start < kMaxFirstFrame &&
           xe::threading::Wait(anim_thread->thread(), false,
                               std::chrono::milliseconds(10)) ==
               xe::threading::WaitResult::kTimeout) {
    }

    // As the console does when the dashboard is ready: finish at the end of
    // the animation (not cut short), then export 1 returns.
    if (finish) {
      CallExport(finish, 0, std::chrono::seconds(5), "Boot animation - finish");
    }

    // The 2010 animations (Kinect, Metro) end by themselves; the original
    // one can keep holding its logo, so it's told to stop once it has had
    // its length (guest time, so a slow PC doesn't cut it short).
    const uint32_t guest_start = xe::Clock::QueryGuestUptimeMillis();
    bool over = false;
    while (!(over = xe::threading::Wait(anim_thread->thread(), false,
                                        std::chrono::milliseconds(50)) ==
                    xe::threading::WaitResult::kSuccess)) {
      if (xe::Clock::QueryGuestUptimeMillis() - guest_start >=
              cvars::b360_boot_animation_ms ||
          Clock::now() - start >= kMaxAnimation) {
        break;
      }
    }
    if (!over) {
      XELOGI("Basically360: boot animation at its end - stopping it");
      if (finish) {
        CallExport(finish, 1, std::chrono::seconds(5), "Boot animation - stop");
      }
      xe::threading::Wait(anim_thread->thread(), false,
                          std::chrono::seconds(10));
    }

    XELOGI(
        "Basically360: boot animation over after {} ms - starting the "
        "dashboard",
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() -
                                                              start)
            .count());
    {
      std::lock_guard<std::mutex> lock(mutex_);
      playing_ = false;
    }
    over_cv_.notify_all();
    BeginStartupHold();
    if (!overlap) {
      dash_thread->Resume();
    }
  }).detach();

  return true;
}
}  // namespace

}  // namespace b360
}  // namespace xam
}  // namespace kernel
}  // namespace xe

/**
 ******************************************************************************
 * Basically360: the dashboard's loading screen after the boot animation.    *
 ******************************************************************************
 */

#include "xenia/kernel/xam/b360_startup_hold.h"

#include <algorithm>
#include <chrono>
#include <mutex>
#include <string>
#include <thread>

#include "xenia/base/cvar.h"
#include "xenia/base/logging.h"
#include "xenia/base/platform.h"
#include "xenia/base/threading.h"
#include "xenia/base/utf8.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/util/shim_utils.h"
#include "xenia/kernel/xam/xam_state.h"
#include "xenia/xbox.h"

#if XE_PLATFORM_WIN32
#include "xenia/base/platform_win.h"
#endif

DEFINE_string(
    b360_startup_signin, "web",
    "Basically360: the dashboard's loading screen after the boot animation, "
    "as on the console (where its Xbox LIVE home page takes a while to come "
    "in). web = its Xbox LIVE pages (b360_local_live) are answered once "
    "start-up is done; live = that, and the profile is also signed in to "
    "Xbox LIVE only then; off = no loading screen.",
    "Kernel");
DEFINE_uint32(b360_startup_hold_min_ms, 2000,
              "Basically360: shortest time the dashboard's loading screen "
              "stays up (ms, from the end of the boot animation).",
              "Kernel");
DEFINE_uint32(b360_startup_hold_max_ms, 7000,
              "Basically360: longest time the dashboard's loading screen "
              "waits for Basically360's start-up work (ms).",
              "Kernel");

namespace xe {
namespace kernel {
namespace xam {
namespace b360 {

namespace {

enum class Mode { kOff, kWeb, kLive };

std::mutex mutex_;
bool begun_ = false;
bool released_ = false;

Mode GetMode() {
  const std::string mode = xe::utf8::lower_ascii(cvars::b360_startup_signin);
  if (mode == "live") {
    return Mode::kLive;
  }
  if (mode == "web") {
    return Mode::kWeb;
  }
  return Mode::kOff;
}

// Basically360 creates this event (not set) before it starts Xenia and sets
// it when its own start-up work is done. No event: nothing to wait for.
bool StartupWorkDone() {
#if XE_PLATFORM_WIN32
  HANDLE event =
      OpenEventW(SYNCHRONIZE, FALSE, L"Local\\Basically360StartupReady");
  if (!event) {
    return true;
  }
  const bool done = WaitForSingleObject(event, 0) == WAIT_OBJECT_0;
  CloseHandle(event);
  return done;
#else
  return true;
#endif
}

void Release(const char* why, int64_t held_ms) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (released_) {
      return;
    }
    released_ = true;
  }
  const Mode mode = GetMode();
  if (mode == Mode::kOff) {
    return;
  }
  XELOGI("Basically360: start-up hold over after {} ms ({}){}", held_ms, why,
         mode == Mode::kLive ? " - signing in to Xbox LIVE" : "");
  if (mode == Mode::kLive) {
    uint32_t slots = 0;
    for (uint32_t i = 0; i < XUserMaxUserCount; ++i) {
      if (kernel_state()->xam_state()->IsUserSignedIn(i)) {
        slots |= 1u << i;
      }
    }
    if (slots) {
      kernel_state()->BroadcastNotification(kXNotificationSystemSignInChanged,
                                            slots);
    }
  }
}

}  // namespace

bool HoldingLiveSignIn() {
  if (GetMode() != Mode::kLive) {
    return false;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  return !released_;
}

void WaitForStartupHold(const char* what) {
  if (GetMode() == Mode::kOff) {
    return;
  }
  const auto start = std::chrono::steady_clock::now();
  bool logged = false;
  while (true) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (released_) {
        break;
      }
    }
    if (!logged) {
      XELOGI("Basically360: {} waits for start-up to finish", what);
      logged = true;
    }
    // (never for good: the hold always ends, this is only a backstop)
    if (std::chrono::steady_clock::now() - start > std::chrono::minutes(5)) {
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
}

void SkipStartupHold() { Release("not the console's start-up", 0); }

void BeginStartupHold() {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (begun_ || released_) {
      return;
    }
    begun_ = true;
  }
  if (GetMode() == Mode::kOff) {
    Release("off", 0);
    return;
  }
  XELOGI(
      "Basically360: the dashboard starts - its loading screen stays up "
      "{}-{} ms while start-up finishes",
      cvars::b360_startup_hold_min_ms, cvars::b360_startup_hold_max_ms);
  std::thread([]() {
    xe::threading::set_name("Basically360 start-up hold");
    const auto start = std::chrono::steady_clock::now();
    const int64_t min_ms = cvars::b360_startup_hold_min_ms;
    const int64_t max_ms =
        std::max<int64_t>(cvars::b360_startup_hold_max_ms, min_ms);
    while (true) {
      const int64_t held =
          std::chrono::duration_cast<std::chrono::milliseconds>(
              std::chrono::steady_clock::now() - start)
              .count();
      if (held >= min_ms && StartupWorkDone()) {
        Release("start-up work done", held);
        return;
      }
      if (held >= max_ms) {
        Release("longest wait", held);
        return;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
  }).detach();
}

}  // namespace b360
}  // namespace xam
}  // namespace kernel
}  // namespace xe

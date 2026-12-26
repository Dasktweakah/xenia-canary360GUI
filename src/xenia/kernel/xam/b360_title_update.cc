/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Basically360: a game's update offered as the 360's own dashboard starts   *
 * it, in the console's own window.                                          *
 ******************************************************************************
 */

#include "xenia/kernel/xam/b360_title_update.h"

#include <atomic>
#include <vector>

#include "third_party/fmt/include/fmt/format.h"
#include "xenia/base/logging.h"
#include "xenia/kernel/xam/b360_bridge.h"
#include "xenia/kernel/xam/b360_console_box.h"
#include "xenia/kernel/xam/b360_relaunch.h"
#include "xenia/kernel/xam/b360_xamlle.h"

namespace xe {
namespace kernel {
namespace xam {
namespace b360 {

namespace {

std::atomic<bool> asking_{false};
std::atomic<bool> start_{false};

std::vector<std::string> Fields(const std::string& line) {
  std::vector<std::string> out;
  size_t start = 0;
  for (;;) {
    const size_t tab = line.find('\t', start);
    out.push_back(
        line.substr(start, tab == std::string::npos ? tab : tab - start));
    if (tab == std::string::npos) {
      return out;
    }
    start = tab + 1;
  }
}

// (On its own thread.)
void Offer(const std::string& title_id, const std::string& name,
           const std::string& size) {
  int pick = -1;
  {
    ConsoleBox box(
        "Update Required",
        fmt::format("An update is available for this game or app. Do you "
                    "want to download the update now?\n\n{}\nSize: {}",
                    name, size),
        {"Download Now", "Cancel"});
    if (box.open()) {
      pick = box.Wait();
    }
  }
  XELOGI("Basically360: update for {}: {}", title_id,
         pick == 0 ? "download" : "not now");
  bool ok = true;
  if (pick == 0) {
    ConsoleBox box(
        "Update in Progress",
        "Please don't turn off your console. The game starts when the "
        "update is done.\n\nDownloading...",
        {"OK"});
    std::string reply;
    ok = Ask({"TITLEUPDATEINSTALL", title_id}, &reply) &&
         reply.compare(0, 2, "OK") == 0;
    XELOGI("Basically360: update for {}: {}", title_id, ok ? "done" : reply);
  }
  if (!ok) {
    ConsoleBox("Update Failed",
               "The update couldn't be installed. The game will start without "
               "it.",
               {"OK"})
        .Wait();
  }
  start_ = true;  // (the dashboard's next frame starts it)
}

}  // namespace

bool StartGameFromDash(uint32_t title_id, const std::string& path) {
  if (asking_.load()) {
    return true;  // (pressed again while the question is coming up)
  }
  std::string reply;
  if (!ConsoleBox::Available() || !Available() ||
      !Ask({"TITLEUPDATE", title_id ? fmt::format("{:08X}", title_id) : "",
            path},
           &reply)) {
    return RunGameBeside("");
  }
  // "NEW", title ID, the game's name, the update's size; anything else: none.
  const auto fields = Fields(reply);
  if (fields.size() < 4 || fields[0] != "NEW") {
    return RunGameBeside("");
  }
  XELOGI("Basically360: there's an update for {} ({})", fields[1], fields[3]);
  asking_ = true;
  XamLleRunAsync("Basically360 title update",
                 [fields] { Offer(fields[1], fields[2], fields[3]); });
  return true;
}

void StartPendingGame() {
  if (start_.load(std::memory_order_relaxed) && start_.exchange(false)) {
    asking_ = false;
    RunGameBeside("");
  }
}

}  // namespace b360
}  // namespace xam
}  // namespace kernel
}  // namespace xe

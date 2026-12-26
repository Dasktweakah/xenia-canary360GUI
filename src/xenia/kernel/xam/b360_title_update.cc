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
#include <chrono>
#include <cstring>
#include <vector>

#include "third_party/fmt/include/fmt/format.h"
#include "xenia/base/logging.h"
#include "xenia/base/string.h"
#include "xenia/base/threading.h"
#include "xenia/cpu/processor.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/util/shim_utils.h"
#include "xenia/kernel/xam/b360_bridge.h"
#include "xenia/kernel/xam/b360_relaunch.h"
#include "xenia/kernel/xam/b360_xamlle.h"
#include "xenia/kernel/xthread.h"
#include "xenia/memory.h"

namespace xe {
namespace kernel {
namespace xam {
namespace b360 {

namespace {

constexpr uint16_t kMessageBoxOrdinal = 0x2CA;     // XamShowMessageBoxUI
constexpr uint16_t kCancelRequestOrdinal = 0x1F8;  // XMsgCancelIORequest
constexpr uint32_t kAnyUser = 0xFF;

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

// One of the console's own message boxes (the real xam.xex's), on a thread of
// Xenia's own while the dashboard goes on.
class Box {
 public:
  Box(const std::string& title, const std::string& text,
      const std::vector<std::string>& buttons) {
    auto memory = kernel_state()->memory();
    std::vector<std::u16string> texts = {xe::to_utf16(title),
                                         xe::to_utf16(text)};
    for (const auto& b : buttons) {
      texts.push_back(xe::to_utf16(b));
    }
    // Overlapped, result, the buttons' addresses, the texts.
    const uint32_t list = 0x40;
    uint32_t size = list + uint32_t(buttons.size()) * 4;
    for (const auto& t : texts) {
      size += uint32_t(t.size() + 1) * 2;
    }
    block_ = memory->SystemHeapAlloc(size);
    if (!block_) {
      return;
    }
    std::memset(memory->TranslateVirtual(block_), 0, size);
    std::vector<uint32_t> at;
    uint32_t next = block_ + list + uint32_t(buttons.size()) * 4;
    for (const auto& t : texts) {
      at.push_back(next);
      auto p = memory->TranslateVirtual<uint8_t*>(next);
      for (size_t i = 0; i < t.size(); ++i) {
        xe::store_and_swap<uint16_t>(p + i * 2, uint16_t(t[i]));
      }
      next += uint32_t(t.size() + 1) * 2;
    }
    for (size_t i = 0; i < buttons.size(); ++i) {
      xe::store_and_swap<uint32_t>(
          memory->TranslateVirtual(block_ + list + uint32_t(i) * 4), at[i + 2]);
    }
    const uint32_t result = Call(
        kMessageBoxOrdinal, {kAnyUser, at[0], at[1], buttons.size(),
                             block_ + list, 0, 0, block_ + kResult, block_});
    open_ = result == X_ERROR_IO_PENDING;
    if (!open_) {
      XELOGW("Basically360: the console's message box said {:08X}", result);
    }
  }
  ~Box() {
    if (open_ && !Done()) {
      // Taken down again; its memory only once xam is through with it.
      Call(kCancelRequestOrdinal, {block_, 0});
      for (int i = 0; i < 100 && !Done(); ++i) {
        xe::threading::Sleep(std::chrono::milliseconds(50));
      }
    }
    if (block_ && (!open_ || Done())) {
      kernel_state()->memory()->SystemHeapFree(block_);
    }
  }
  bool open() const { return open_; }
  // Waits for a button: its number, or -1 (B).
  int Wait() {
    while (!Done()) {
      xe::threading::Sleep(std::chrono::milliseconds(50));
    }
    return Word(0) == X_ERROR_SUCCESS ? int(Word(kResult)) : -1;
  }

 private:
  static constexpr uint32_t kResult = 0x30;
  static uint32_t Call(uint16_t ordinal, std::vector<uint64_t> args) {
    const uint32_t routine = XamLleExport(ordinal);
    return routine ? uint32_t(kernel_state()->processor()->Execute(
                         XThread::GetCurrentThread()->thread_state(), routine,
                         args.data(), args.size()))
                   : uint32_t(X_ERROR_NOT_FOUND);
  }
  uint32_t Word(uint32_t offset) const {
    return xe::load_and_swap<uint32_t>(
        kernel_state()->memory()->TranslateVirtual(block_ + offset));
  }
  bool Done() const { return Word(0) != X_ERROR_IO_PENDING; }

  uint32_t block_ = 0;
  bool open_ = false;
};

// (On its own thread.)
void Offer(const std::string& title_id, const std::string& name,
           const std::string& size) {
  int pick = -1;
  {
    Box box("Update Required",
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
  if (pick == 0) {
    Box box("Update in Progress",
            "Please don't turn off your console. The game starts when the "
            "update is done.\n\nDownloading...",
            {"OK"});
    std::string reply;
    const bool ok = Ask({"TITLEUPDATEINSTALL", title_id}, &reply) &&
                    reply.compare(0, 2, "OK") == 0;
    XELOGI("Basically360: update for {}: {}", title_id, ok ? "done" : reply);
  }
  RunGameBeside("");
}

}  // namespace

bool StartGameFromDash(uint32_t title_id, const std::string& path) {
  static std::atomic<bool> asking{false};
  if (asking.load()) {
    return true;  // (pressed again while the question is coming up)
  }
  std::string reply;
  if (!XamLleLoaded() || !XamLleExport(kMessageBoxOrdinal) || !Available() ||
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
  asking = true;
  XamLleRunAsync("Basically360 title update", [fields] {
    Offer(fields[1], fields[2], fields[3]);
    asking = false;
  });
  return true;
}

}  // namespace b360
}  // namespace xam
}  // namespace kernel
}  // namespace xe

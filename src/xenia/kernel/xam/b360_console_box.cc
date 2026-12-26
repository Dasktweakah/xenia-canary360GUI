/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Basically360: the console's own message boxes, shown by Xenia.             *
 ******************************************************************************
 */

#include "xenia/kernel/xam/b360_console_box.h"

#include <atomic>
#include <chrono>
#include <cstring>

#include "xenia/base/logging.h"
#include "xenia/base/string.h"
#include "xenia/base/threading.h"
#include "xenia/cpu/processor.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/util/shim_utils.h"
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

// The guest memory of a box: its XOVERLAPPED, the button pressed, the buttons'
// addresses, then the texts.
constexpr uint32_t kResult = 0x30;
constexpr uint32_t kButtons = 0x40;

uint32_t CallXam(uint16_t ordinal, std::vector<uint64_t> args) {
  const uint32_t routine = XamLleExport(ordinal);
  return routine ? uint32_t(kernel_state()->processor()->Execute(
                       XThread::GetCurrentThread()->thread_state(), routine,
                       args.data(), args.size()))
                 : uint32_t(X_ERROR_NOT_FOUND);
}

uint32_t Word(uint32_t address) {
  return xe::load_and_swap<uint32_t>(
      kernel_state()->memory()->TranslateVirtual(address));
}

}  // namespace

ConsoleBox::ConsoleBox(const std::string& title, const std::string& text,
                       const std::vector<std::string>& buttons) {
  auto memory = kernel_state()->memory();
  std::vector<std::u16string> texts = {xe::to_utf16(title), xe::to_utf16(text)};
  for (const auto& button : buttons) {
    texts.push_back(xe::to_utf16(button));
  }
  uint32_t size = kButtons + uint32_t(buttons.size()) * 4;
  for (const auto& t : texts) {
    size += uint32_t(t.size() + 1) * 2;
  }
  block_ = memory->SystemHeapAlloc(size);
  if (!block_) {
    return;
  }
  std::memset(memory->TranslateVirtual(block_), 0, size);
  std::vector<uint32_t> at;
  uint32_t next = block_ + kButtons + uint32_t(buttons.size()) * 4;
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
        memory->TranslateVirtual(block_ + kButtons + uint32_t(i) * 4),
        at[i + 2]);
  }
  const uint32_t result = CallXam(
      kMessageBoxOrdinal, {kAnyUser, at[0], at[1], buttons.size(),
                           block_ + kButtons, 0, 0, block_ + kResult, block_});
  open_ = result == X_ERROR_IO_PENDING;
  if (!open_) {
    XELOGW("Basically360: the console's message box said {:08X}", result);
  }
}

ConsoleBox::~ConsoleBox() {
  if (open_ && !Done()) {
    // Taken down again; its memory only once xam is through with it.
    CallXam(kCancelRequestOrdinal, {block_, 0});
    for (int i = 0; i < 100 && !Done(); ++i) {
      xe::threading::Sleep(std::chrono::milliseconds(50));
    }
  }
  if (block_ && (!open_ || Done())) {
    kernel_state()->memory()->SystemHeapFree(block_);
  }
}

bool ConsoleBox::Available() {
  return XamLleLoaded() && XamLleExport(kMessageBoxOrdinal);
}

int ConsoleBox::Wait() {
  if (!open_) {
    return -1;
  }
  while (!Done()) {
    xe::threading::Sleep(std::chrono::milliseconds(50));
  }
  return Word(block_) == X_ERROR_SUCCESS ? int(Word(block_ + kResult)) : -1;
}

bool ConsoleBox::Done() const { return Word(block_) != X_ERROR_IO_PENDING; }

void ShowNote(const std::string& title, const std::string& text) {
  static std::atomic<bool> up{false};
  if (!ConsoleBox::Available() || up.exchange(true)) {
    return;
  }
  XamLleRunAsync("Basically360 note", [title, text] {
    {
      ConsoleBox box(title, text, {"OK"});
      box.Wait();
    }
    up = false;
  });
}

}  // namespace b360
}  // namespace xam
}  // namespace kernel
}  // namespace xe

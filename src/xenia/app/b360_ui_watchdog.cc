/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Basically360: logs where Xenia is stuck when its window stops answering.  *
 ******************************************************************************
 */

#include "xenia/app/b360_ui_watchdog.h"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#include "xenia/base/cvar.h"
#include "xenia/base/filesystem.h"
#include "xenia/base/logging.h"
#include "xenia/base/mutex.h"
#include "xenia/base/platform.h"
#include "xenia/base/string.h"
#include "xenia/base/threading.h"
#include "xenia/cpu/function.h"
#include "xenia/cpu/processor.h"
#include "xenia/cpu/stack_walker.h"
#include "xenia/emulator.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/xthread.h"
#include "xenia/ui/windowed_app_context.h"

#if XE_PLATFORM_WIN32
#include "xenia/base/platform_win.h"
#endif  // XE_PLATFORM_WIN32

DEFINE_bool(b360_ui_watchdog, false,
            "Basically360: when Xenia's window stops answering for 2 seconds "
            "or more, write to the log where its window thread and every "
            "emulator thread are (call stacks), and how long the freeze "
            "lasted. For finding what freezes the window (Windows only).",
            "Logging");

namespace xe {
namespace app {
namespace b360 {

#if XE_PLATFORM_WIN32 && XE_ARCH_AMD64

namespace {

constexpr auto kPingInterval = std::chrono::milliseconds(250);
constexpr uint64_t kStuckAfterMs = 2000;
// Full dumps (every thread) for the first few freezes; the window thread's
// stack alone for the next ones, then just the freeze lengths.
constexpr uint32_t kFullDumps = 3;
constexpr uint32_t kUiDumps = 10;
constexpr size_t kMaxFrames = 32;

std::atomic<bool> stop_requested{false};
std::atomic<bool> started{false};
std::atomic<uint64_t> last_answer_ms{0};
std::atomic<bool> ping_pending{false};

uint64_t NowMs() {
  static const auto start = std::chrono::steady_clock::now();
  return uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now() - start)
                      .count());
}

// Walks the stack of a suspended thread with the system's unwind tables
// (Xenia registers its generated code's tables, so guest frames walk too).
// Nothing here allocates or takes a lock the stopped thread could hold.
size_t WalkSuspendedStack(CONTEXT* context, uint64_t* pcs, size_t max_count) {
  size_t count = 0;
  __try {
    while (count < max_count && context->Rip) {
      pcs[count++] = context->Rip;
      DWORD64 image_base = 0;
      PRUNTIME_FUNCTION function =
          RtlLookupFunctionEntry(context->Rip, &image_base, nullptr);
      if (!function) {
        // A leaf function: the return address is on top of the stack.
        context->Rip = *reinterpret_cast<const DWORD64*>(context->Rsp);
        context->Rsp += 8;
      } else {
        PVOID handler_data = nullptr;
        DWORD64 establisher_frame = 0;
        RtlVirtualUnwind(UNW_FLAG_NHANDLER, image_base, context->Rip, function,
                         context, &handler_data, &establisher_frame, nullptr);
      }
    }
  } __except (EXCEPTION_EXECUTE_HANDLER) {
  }
  return count;
}

size_t CaptureThreadStack(HANDLE thread, uint64_t* pcs, size_t max_count) {
  if (SuspendThread(thread) == DWORD(-1)) {
    return 0;
  }
  CONTEXT context = {};
  context.ContextFlags = CONTEXT_FULL;
  size_t count = 0;
  if (GetThreadContext(thread, &context)) {
    count = WalkSuspendedStack(&context, pcs, max_count);
  }
  ResumeThread(thread);
  return count;
}

std::string HostFrameText(const cpu::StackFrame& frame) {
  std::string module_name = "?";
  uint64_t offset = frame.host_pc;
  HMODULE module = nullptr;
  if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                             GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                         reinterpret_cast<LPCWSTR>(frame.host_pc), &module) &&
      module) {
    wchar_t path[MAX_PATH];
    DWORD length = GetModuleFileNameW(module, path, MAX_PATH);
    if (length) {
      module_name = xe::path_to_utf8(
          std::filesystem::path(std::wstring(path, length)).filename());
    }
    offset = frame.host_pc - reinterpret_cast<uint64_t>(module);
  }
  std::string text = fmt::format("{}+0x{:X}", module_name, offset);
  if (frame.host_symbol.name[0]) {
    text += fmt::format(" {}", frame.host_symbol.name);
  }
  return text;
}

void LogStack(Emulator* emulator, HANDLE thread, const std::string& label) {
  uint64_t pcs[kMaxFrames];
  const size_t count = CaptureThreadStack(thread, pcs, kMaxFrames);
  if (!count) {
    XELOGI("B360 watchdog: {}: (no stack)", label);
    return;
  }
  std::vector<cpu::StackFrame> frames(count);
  cpu::StackWalker* walker =
      emulator->processor() ? emulator->processor()->stack_walker() : nullptr;
  if (!walker || !walker->ResolveStack(pcs, frames.data(), count)) {
    for (size_t i = 0; i < count; ++i) {
      frames[i] = {};
      frames[i].type = cpu::StackFrame::Type::kHost;
      frames[i].host_pc = pcs[i];
    }
  }
  std::string text = fmt::format("B360 watchdog: {}:", label);
  for (size_t i = 0; i < count; ++i) {
    const auto& frame = frames[i];
    if (frame.type == cpu::StackFrame::Type::kGuest) {
      auto function = frame.guest_symbol.function;
      text += fmt::format("\n    guest {:08X} {}", frame.guest_pc,
                          function ? function->name() : std::string("?"));
    } else {
      text += "\n    " + HostFrameText(frame);
    }
  }
  XELOGI("{}", text);
}

// The emulator's threads (guest threads and Xenia's own kernel threads, such
// as the GPU command processor), read while the window still answers: the
// list needs the global lock, which a freeze may be waiting on.
std::vector<kernel::object_ref<kernel::XThread>> cached_threads;

bool RefreshThreads(Emulator* emulator, bool wait) {
  auto kernel_state = emulator->kernel_state();
  if (!kernel_state) {
    return false;
  }
  auto lock = global_critical_region::TryAcquire();
  for (int i = 0; wait && !lock.owns_lock() && i < 20; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
    lock = global_critical_region::TryAcquire();
  }
  if (!lock.owns_lock()) {
    return false;
  }
  cached_threads =
      kernel_state->object_table()->GetObjectsByType<kernel::XThread>();
  return true;
}

void DumpStacks(Emulator* emulator, HANDLE ui_thread, bool all_threads) {
  LogStack(emulator, ui_thread, "window (UI) thread");
  if (!all_threads) {
    return;
  }
  const bool fresh = RefreshThreads(emulator, true);
  XELOGI("B360 watchdog: the global lock is {} - emulator threads ({}{}):",
         fresh ? "free" : "HELD by another thread for 0.5 s or more",
         cached_threads.size(), fresh ? "" : ", list from before the freeze");
  for (auto& thread : cached_threads) {
    if (!thread || !thread->thread()) {
      continue;
    }
    auto handle = static_cast<HANDLE>(thread->thread()->native_handle());
    if (!handle) {
      continue;
    }
    LogStack(emulator, handle,
             fmt::format("thread {:08X} \"{}\"{}", thread->thread_id(),
                         thread->name(),
                         thread->is_guest_thread() ? "" : " (host)"));
  }
}

void WatchdogThread(ui::WindowedAppContext* app_context, Emulator* emulator,
                    HANDLE ui_thread) {
  xe::threading::set_name("B360 UI watchdog");
  XELOGI("B360 watchdog: watching the window thread");
  last_answer_ms = NowMs();
  bool stuck = false;
  uint64_t stuck_from = 0;
  uint32_t freezes = 0;
  uint64_t last_refresh = 0;
  while (!stop_requested.load()) {
    std::this_thread::sleep_for(kPingInterval);
    if (stop_requested.load()) {
      break;
    }
    if (!ping_pending.exchange(true)) {
      if (!app_context->CallInUIThread([]() {
            last_answer_ms = NowMs();
            ping_pending = false;
          })) {
        break;  // Shutting down.
      }
    }
    const uint64_t now = NowMs();
    const uint64_t answered = last_answer_ms.load();
    const uint64_t late = now > answered ? now - answered : 0;
    if (!stuck && late >= kStuckAfterMs) {
      stuck = true;
      stuck_from = answered;
      ++freezes;
      XELOGW(
          "B360 watchdog: freeze {} - the window hasn't answered for {} ms "
          "(last answer at {}.{:03} s)",
          freezes, late, answered / 1000, answered % 1000);
      if (freezes <= kUiDumps) {
        DumpStacks(emulator, ui_thread, freezes <= kFullDumps);
      }
    } else if (stuck && late < kStuckAfterMs) {
      stuck = false;
      const uint64_t length = answered - stuck_from;
      XELOGW("B360 watchdog: freeze {} over - the window was stuck {}.{:03} s",
             freezes, length / 1000, length % 1000);
    } else if (!stuck && now - last_refresh >= 2000) {
      last_refresh = now;
      RefreshThreads(emulator, false);
    }
  }
  cached_threads.clear();
}

}  // namespace

void StartUiWatchdog(ui::WindowedAppContext& app_context, Emulator* emulator) {
  if (!cvars::b360_ui_watchdog || !emulator || started.exchange(true)) {
    return;
  }
  HANDLE ui_thread = nullptr;
  if (!DuplicateHandle(
          GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(),
          &ui_thread,
          THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION,
          FALSE, 0)) {
    XELOGW("B360 watchdog: can't open the window thread");
    return;
  }
  std::thread(WatchdogThread, &app_context, emulator, ui_thread).detach();
}

void StopUiWatchdog() { stop_requested = true; }

#else

void StartUiWatchdog(ui::WindowedAppContext&, Emulator*) {}
void StopUiWatchdog() {}

#endif  // XE_PLATFORM_WIN32 && XE_ARCH_AMD64

}  // namespace b360
}  // namespace app
}  // namespace xe

/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Basically360: the 360's own dashboard (dash.xex) starting a game and the  *
 * game going back to it - Xenia runs one title at a time, so it starts      *
 * itself again on the next one.                                             *
 ******************************************************************************
 */

#include "xenia/kernel/xam/b360_relaunch.h"

#include <string>
#include <vector>

#include "xenia/base/cvar.h"
#include "xenia/base/logging.h"
#include "xenia/base/mutex.h"
#include "xenia/base/platform.h"
#include "xenia/base/string.h"
#include "xenia/config.h"
#include "xenia/emulator.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/util/shim_utils.h"
#include "xenia/kernel/xam/user_profile.h"
#include "xenia/kernel/xam/xam_state.h"
#include "xenia/kernel/xobject.h"
#include "xenia/kernel/xthread.h"
#include "xenia/xbox.h"

#if XE_PLATFORM_WIN32
#include "xenia/base/platform_win.h"  // (with shellapi.h)
#include "xenia/ui/window_win.h"
#endif

DEFINE_string(b360_return_to, "",
              "Basically360: the title (the 360's dashboard) to start again "
              "when this one asks to go back to the dashboard.",
              "Kernel");

DEFINE_bool(b360_dash_resident, false,
            "Basically360: the 360's own dashboard stays running while a game "
            "plays - the game starts in a second Xenia, this one hidden and "
            "paused until it closes, then back at once (no restart).",
            "Kernel");

DEFINE_string(b360_prior_title, "",
              "Basically360: the title (its ID, in hex) that ran before this "
              "one - set when Xenia starts itself again on the next title; "
              "XamLoaderGetPriorTitleId answers with it.",
              "Kernel");

namespace xe {
namespace kernel {
namespace xam {
namespace b360 {

#if XE_PLATFORM_WIN32

// The command line's arguments after the program.
static std::vector<std::wstring> Arguments() {
  std::vector<std::wstring> out;
  int count = 0;
  LPWSTR* args = CommandLineToArgvW(GetCommandLineW(), &count);
  if (!args) {
    return out;
  }
  for (int i = 1; i < count; i++) {
    out.emplace_back(args[i]);
  }
  LocalFree(args);
  return out;
}

static bool IsOption(const std::wstring& a) {
  return a.size() > 2 && a[0] == L'-' && a[1] == L'-';
}

static bool StartsWith(const std::wstring& a, const wchar_t* prefix) {
  return a.rfind(prefix, 0) == 0;
}

static std::wstring Quote(const std::wstring& a) {
  if (!a.empty() && a.find_first_of(L" \t\"") == std::wstring::npos) {
    return a;
  }
  std::wstring out = L"\"";
  for (wchar_t c : a) {
    if (c == L'"') {
      out += L'\\';
    }
    out += c;
  }
  return out + L"\"";
}

static std::wstring Wide(const std::string& s) {
  const auto u = xe::to_utf16(s);
  return std::wstring(u.begin(), u.end());
}

std::string CommandLineTarget() {
  for (const auto& a : Arguments()) {
    if (!IsOption(a)) {
      return xe::to_utf8(std::u16string(a.begin(), a.end()));
    }
  }
  return "";
}

// The command line for the next Xenia: this one's program and options, the
// profiles signed in now, the title running now as the prior title, where to
// go back, and the target. A game started beside the resident dashboard
// (for_game_beside) doesn't get the dashboard's own options (resident, off
// the taskbar).
static std::wstring NextCommandLine(
    const std::string& target, const std::string& return_to,
    bool for_game_beside, const std::vector<std::string>& options = {}) {
  // The options given here, and their names ("--name=").
  std::vector<std::wstring> replaced, names;
  for (const auto& option : options) {
    replaced.push_back(Wide(option));
    const size_t equals = replaced.back().find(L'=');
    names.push_back(replaced.back().substr(
        0, equals == std::wstring::npos ? replaced.back().size() : equals + 1));
  }
  wchar_t exe[MAX_PATH] = {};
  GetModuleFileNameW(nullptr, exe, MAX_PATH);
  std::wstring command_line = Quote(exe);
  // The options as they were (they use --name=value), not the target, the
  // profile slots or where to go back.
  for (const auto& a : Arguments()) {
    // (Nor the hand-over options of a dashboard switch, which are for that
    // start only, nor full screen, which follows the window as it is now.)
    if (!IsOption(a) || StartsWith(a, L"--logged_profile_slot_") ||
        StartsWith(a, L"--b360_return_to") ||
        StartsWith(a, L"--b360_prior_title") ||
        StartsWith(a, L"--b360_fade_from_pid") ||
        StartsWith(a, L"--b360_switched_dash") ||
        StartsWith(a, L"--b360_window_placement") || a == L"--fullscreen" ||
        StartsWith(a, L"--fullscreen=")) {
      continue;
    }
    bool given = false;
    for (const auto& name : names) {
      given = given || StartsWith(a, name.c_str());
    }
    if (given) {
      continue;
    }
    if (for_game_beside && (StartsWith(a, L"--b360_dash_resident") ||
                            StartsWith(a, L"--b360_hide_from_taskbar"))) {
      continue;
    }
    // The log: a file of its own per start (the last one's kept), "... (2)",
    // "... (3)" after the name it was given.
    if (StartsWith(a, L"--log_file=")) {
      std::wstring path = a.substr(11);
      if (path.size() >= 2 && path.front() == L'"' && path.back() == L'"') {
        path = path.substr(1, path.size() - 2);
      }
      std::wstring stem = path, ext;
      const size_t dot = path.find_last_of(L'.');
      const size_t slash = path.find_last_of(L"\\/");
      if (dot != std::wstring::npos &&
          (slash == std::wstring::npos || dot > slash)) {
        stem = path.substr(0, dot);
        ext = path.substr(dot);
      }
      // "name (2)" -> "name (3)"
      int number = 1;
      if (stem.size() > 4 && stem.back() == L')') {
        const size_t open = stem.find_last_of(L'(');
        if (open != std::wstring::npos && open > 0 && stem[open - 1] == L' ') {
          const std::wstring digits =
              stem.substr(open + 1, stem.size() - open - 2);
          if (!digits.empty() &&
              digits.find_first_not_of(L"0123456789") == std::wstring::npos) {
            number = std::stoi(digits);
            stem = stem.substr(0, open - 1);
          }
        }
      }
      command_line += L" " + Quote(L"--log_file=" + stem + L" (" +
                                   std::to_wstring(number + 1) + L")" + ext);
      continue;
    }
    command_line += L" " + Quote(a);
  }
  // Full screen as the window is now (the user may have changed it since
  // this one started), unless given.
  bool fullscreen_given = false;
  for (const auto& name : names) {
    fullscreen_given = fullscreen_given || StartsWith(name, L"--fullscreen");
  }
  if (!fullscreen_given) {
    auto* window = kernel_state()->emulator()->display_window();
    if (window) {
      command_line += window->IsFullscreen() ? L" --fullscreen=true"
                                             : L" --fullscreen=false";
    }
  }
  for (const auto& option : replaced) {
    command_line += L" " + Quote(option);
  }
  // The profiles signed in now, on the controllers they're on.
  auto* xam = kernel_state()->xam_state();
  for (uint32_t i = 0; i < XUserMaxUserCount; i++) {
    const auto* profile = xam->GetUserProfile(i);
    command_line += L" --logged_profile_slot_" + std::to_wstring(i) +
                    L"_xuid=" +
                    Wide(profile ? fmt::format("{:016X}", profile->xuid())
                                 : std::string("0"));
  }
  // The title running now: the next one's "prior title" (the 360's dashboard
  // puts the game just played first).
  command_line += L" --b360_prior_title=" +
                  Wide(fmt::format("{:08X}", kernel_state()->title_id()));
  if (!return_to.empty()) {
    command_line += L" " + Quote(L"--b360_return_to=" + Wide(return_to));
  }
  if (!target.empty()) {
    command_line += L" " + Quote(Wide(target));
  }
  return command_line;
}

bool RelaunchXenia(const std::string& target, const std::string& return_to,
                   const std::vector<std::string>& options) {
  std::wstring command_line =
      NextCommandLine(target, return_to, false, options);
  XELOGI("Basically360: starting Xenia again: {}",
         xe::to_utf8(std::u16string(command_line.begin(), command_line.end())));
  config::SaveConfig();
  xe::FlushLog();

  wchar_t directory[MAX_PATH] = {};
  GetCurrentDirectoryW(MAX_PATH, directory);
  STARTUPINFOW startup_info = {};
  startup_info.cb = sizeof(startup_info);
  PROCESS_INFORMATION process_info = {};
  if (!CreateProcessW(nullptr, command_line.data(), nullptr, nullptr, FALSE, 0,
                      nullptr, directory, &startup_info, &process_info)) {
    XELOGE("Basically360: couldn't start Xenia again ({})", GetLastError());
    return false;
  }
  CloseHandle(process_info.hThread);
  CloseHandle(process_info.hProcess);
  TerminateProcess(GetCurrentProcess(), 0);
  return true;
}

// The display window's HWND (Xenia's main window), or null.
static HWND DisplayWindow() {
  auto* window = kernel_state()->emulator()->display_window();
  auto* win32 = dynamic_cast<xe::ui::Win32Window*>(window);
  return win32 ? win32->hwnd() : nullptr;
}

static std::wstring HandOffEventName(uint32_t pid) {
  return L"Local\\Basically360DashHandOff" + std::to_wstring(pid);
}

bool HandOffXenia(const std::string& target,
                  const std::vector<std::string>& options_given) {
  auto* emulator = kernel_state()->emulator();
  std::vector<std::string> options = options_given;
  options.push_back("--b360_fade_from_pid=" +
                    std::to_string(GetCurrentProcessId()));
  // The same spot: full screen, or the window where it is now.
  HWND hwnd = DisplayWindow();
  auto* window = emulator->display_window();
  const bool fullscreen = window && window->IsFullscreen();
  options.push_back(std::string("--fullscreen=") +
                    (fullscreen ? "true" : "false"));
  if (hwnd && !fullscreen) {
    RECT rect;
    if (IsZoomed(hwnd)) {
      options.push_back("--b360_window_placement=max");
    } else if (GetWindowRect(hwnd, &rect)) {
      options.push_back(fmt::format("--b360_window_placement={},{},{},{}",
                                    rect.left, rect.top, rect.right - rect.left,
                                    rect.bottom - rect.top));
    }
  }
  std::wstring command_line = NextCommandLine(target, "", false, options);
  XELOGI("Basically360: handing over to the next Xenia: {}",
         xe::to_utf8(std::u16string(command_line.begin(), command_line.end())));

  HANDLE ready = CreateEventW(nullptr, TRUE, FALSE,
                              HandOffEventName(GetCurrentProcessId()).c_str());
  config::SaveConfig();
  XELOGI(
      "Basically360: waiting (up to a minute) for the next Xenia's window, "
      "then closing");
  xe::FlushLog();

  // The guest threads to hold still meanwhile, listed now: nothing that
  // allocates or logs may run once they're suspended (one may be holding a
  // lock that would then never be released). (Not Emulator::Pause: its GPU
  // and audio fences wait on threads that may be waiting on this one.)
  std::vector<object_ref<XThread>> threads;
  {
    auto lock = global_critical_region::AcquireDirect();
    threads = kernel_state()->object_table()->GetObjectsByType<XThread>(
        XObject::Type::Thread);
  }
  XThread* current_thread =
      XThread::IsInThread() ? XThread::GetCurrentThread() : nullptr;

  wchar_t directory[MAX_PATH] = {};
  GetCurrentDirectoryW(MAX_PATH, directory);
  STARTUPINFOW startup_info = {};
  startup_info.cb = sizeof(startup_info);
  PROCESS_INFORMATION process_info = {};
  if (!CreateProcessW(nullptr, command_line.data(), nullptr, nullptr, FALSE, 0,
                      nullptr, directory, &startup_info, &process_info)) {
    XELOGE("Basically360: couldn't start the next Xenia ({})", GetLastError());
    if (ready) {
      CloseHandle(ready);
    }
    return false;
  }
  CloseHandle(process_info.hThread);
  // Its window may take the front from this one.
  AllowSetForegroundWindow(process_info.dwProcessId);

  // Still and quiet while the next one starts (the picture is black): the
  // dashboard's threads stop, so it stops drawing and sending sound.
  std::vector<XThread*> suspended;
  suspended.reserve(threads.size());
  for (auto& thread : threads) {
    if (thread.get() == current_thread || !thread->can_debugger_suspend() ||
        !thread->is_running()) {
      continue;
    }
    if (thread->thread()->Suspend(nullptr)) {
      suspended.push_back(thread.get());
    }
  }

  DWORD wait = WAIT_TIMEOUT;
  if (ready) {
    HANDLE handles[2] = {ready, process_info.hProcess};
    wait = WaitForMultipleObjects(2, handles, FALSE, 60000);
  } else {
    // (No event: just give it a few seconds, unless it closes.)
    wait = WaitForSingleObject(process_info.hProcess, 5000) == WAIT_OBJECT_0
               ? WAIT_OBJECT_0 + 1
               : WAIT_TIMEOUT;
  }
  if (wait != WAIT_OBJECT_0 + 1) {
    // Taken over (or a minute gone with the next one still running): this
    // one goes - nothing more here (no log: the threads are still held).
    if (wait == WAIT_OBJECT_0) {
      // A moment for its black frame to reach the screen.
      Sleep(150);
    }
    TerminateProcess(GetCurrentProcess(), 0);
    return true;
  }
  // The next one closed before taking over: this one goes on.
  for (XThread* thread : suspended) {
    thread->thread()->Resume();
  }
  DWORD exit_code = 0;
  GetExitCodeProcess(process_info.hProcess, &exit_code);
  CloseHandle(process_info.hProcess);
  if (ready) {
    CloseHandle(ready);
  }
  XELOGE(
      "Basically360: the next Xenia closed ({:08X}) before taking over - "
      "staying on this dashboard",
      exit_code);
  return false;
}

void SignalHandOff(uint32_t from_pid) {
  HANDLE ready =
      OpenEventW(EVENT_MODIFY_STATE, FALSE, HandOffEventName(from_pid).c_str());
  if (ready) {
    SetEvent(ready);
    CloseHandle(ready);
  }
  HWND hwnd = DisplayWindow();
  if (hwnd) {
    SetForegroundWindow(hwnd);
  }
}

bool RunGameBeside(const std::string& target) {
  std::wstring command_line = NextCommandLine(target, "resident", true);
  XELOGI("Basically360: the game in a second Xenia, the dashboard waiting: {}",
         xe::to_utf8(std::u16string(command_line.begin(), command_line.end())));
  config::SaveConfig();
  xe::FlushLog();
  wchar_t directory[MAX_PATH] = {};
  GetCurrentDirectoryW(MAX_PATH, directory);
  STARTUPINFOW startup_info = {};
  startup_info.cb = sizeof(startup_info);
  PROCESS_INFORMATION process_info = {};
  if (!CreateProcessW(nullptr, command_line.data(), nullptr, nullptr, FALSE, 0,
                      nullptr, directory, &startup_info, &process_info)) {
    XELOGE("Basically360: couldn't start the game's Xenia ({})",
           GetLastError());
    return false;
  }
  CloseHandle(process_info.hThread);
  // The game's Xenia may hand the front back to this one when it closes.
  AllowSetForegroundWindow(process_info.dwProcessId);

  // Hidden and paused meanwhile: no window, no frames drawn, no sound, no
  // guest threads running (this one, the one that asked, waits).
  auto* emulator = kernel_state()->emulator();
  HWND hwnd = DisplayWindow();
  if (hwnd) {
    ShowWindow(hwnd, SW_HIDE);
  }
  emulator->Pause();
  WaitForSingleObject(process_info.hProcess, INFINITE);
  DWORD exit_code = 0;
  GetExitCodeProcess(process_info.hProcess, &exit_code);
  CloseHandle(process_info.hProcess);
  XELOGI("Basically360: the game's Xenia closed ({}) - the dashboard again",
         exit_code);

  // TODO: the game may have changed the signed-in profiles (Gamerscore,
  // achievements); the dashboard still has them as they were at sign-in.
  emulator->Resume();
  if (hwnd) {
    ShowWindow(hwnd, SW_SHOW);
    SetForegroundWindow(hwnd);
  }
  return true;
}

#else

std::string CommandLineTarget() { return ""; }

bool HandOffXenia(const std::string& target,
                  const std::vector<std::string>& options) {
  (void)target;
  (void)options;
  return false;
}

void SignalHandOff(uint32_t from_pid) { (void)from_pid; }

bool RunGameBeside(const std::string& target) {
  (void)target;
  return false;
}

bool RelaunchXenia(const std::string& target, const std::string& return_to,
                   const std::vector<std::string>& options) {
  (void)target;
  (void)return_to;
  (void)options;
  return false;
}

#endif  // XE_PLATFORM_WIN32

}  // namespace b360
}  // namespace xam
}  // namespace kernel
}  // namespace xe

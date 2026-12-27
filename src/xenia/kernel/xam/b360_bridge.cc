/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Basically360 bridge: the console's own screens (message boxes, the        *
 * achievements list) shown by the Basically360 dashboard when it's running. *
 ******************************************************************************
 */

#include "xenia/kernel/xam/b360_bridge.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <mutex>
#include <string_view>

#include "third_party/fmt/include/fmt/format.h"
#include "xenia/base/logging.h"
#include "xenia/base/platform.h"
#include "xenia/base/string_util.h"

#if XE_PLATFORM_WIN32
#include "xenia/base/platform_win.h"
#endif

namespace xe {
namespace kernel {
namespace xam {
namespace b360 {

namespace {
std::mutex game_names_mutex_;
std::map<uint32_t, std::string> game_names_;  // title ID -> name
}  // namespace

std::string FriendGameName(uint32_t title_id) {
  std::lock_guard<std::mutex> lock(game_names_mutex_);
  const auto it = game_names_.find(title_id);
  return it == game_names_.end() ? std::string() : it->second;
}

#if XE_PLATFORM_WIN32

static const wchar_t kPipeName[] = L"\\\\.\\pipe\\Basically360-guide";

// Between two requests the dashboard's pipe can be gone for an instant (one
// instance closed, the next not made yet): looked for again this many times,
// this long apart, before the dashboard counts as closed.
static constexpr int kPipeGoneTries = 3;
static constexpr DWORD kPipeGoneWaitMs = 20;

bool Available() {
  static std::atomic<ULONGLONG> last_seen{0};
  for (int tries = 0;; ++tries) {
    // TRUE: an instance is free now. FALSE with ERROR_SEM_TIMEOUT: it's there
    // but busy (another screen is up) - still the dashboard's to answer.
    if (WaitNamedPipeW(kPipeName, 1) || GetLastError() == ERROR_SEM_TIMEOUT) {
      last_seen = GetTickCount64();
      return true;
    }
    // Only when it was there moments ago: without the dashboard, this is asked
    // for nothing on every screen.
    const ULONGLONG seen = last_seen;
    if (!seen || GetTickCount64() - seen > 10000 || tries >= kPipeGoneTries) {
      return false;
    }
    Sleep(kPipeGoneWaitMs);
  }
}

static std::string Clean(const std::string& s) {
  std::string out = s;
  for (auto& c : out) {
    if (c == '\t' || c == '\r') {
      c = ' ';
    } else if (c == '\n') {
      c = '\x1f';  // a line break the dashboard puts back
    }
  }
  return out;
}

bool Ask(const std::vector<std::string>& fields, std::string* reply) {
  std::string request;
  for (size_t i = 0; i < fields.size(); ++i) {
    if (i) {
      request += '\t';
    }
    request += Clean(fields[i]);
  }
  HANDLE pipe = INVALID_HANDLE_VALUE;
  int gone = 0;
  for (int tries = 0; tries < 50; ++tries) {
    pipe = CreateFileW(kPipeName, GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                       OPEN_EXISTING, 0, nullptr);
    if (pipe != INVALID_HANDLE_VALUE) {
      break;
    }
    const DWORD error = GetLastError();
    if (error == ERROR_FILE_NOT_FOUND && gone++ < kPipeGoneTries) {
      Sleep(kPipeGoneWaitMs);
      continue;
    }
    if (error != ERROR_PIPE_BUSY) {
      break;
    }
    WaitNamedPipeW(kPipeName, 200);
  }
  if (pipe == INVALID_HANDLE_VALUE) {
    return false;
  }
  DWORD mode = PIPE_READMODE_MESSAGE;
  SetNamedPipeHandleState(pipe, &mode, nullptr, nullptr);
  DWORD written = 0;
  bool ok = WriteFile(pipe, request.data(), DWORD(request.size()), &written,
                      nullptr) &&
            written == request.size();
  std::string answer;
  if (ok) {
    char buffer[4096];
    DWORD read = 0;
    for (;;) {
      if (ReadFile(pipe, buffer, sizeof(buffer), &read, nullptr)) {
        answer.append(buffer, read);
        break;
      }
      if (GetLastError() != ERROR_MORE_DATA) {
        ok = false;
        break;
      }
      answer.append(buffer, read);
    }
  }
  CloseHandle(pipe);
  if (!ok) {
    XELOGW("Basically360: no answer to {}",
           fields.empty() ? std::string() : fields[0]);
    return false;
  }
  if (reply) {
    *reply = answer;
  }
  return true;
}

// An answer's lines, each split into its fields.
static std::vector<std::vector<std::string>> Lines(const std::string& answer) {
  std::vector<std::vector<std::string>> out;
  size_t start = 0;
  while (start < answer.size()) {
    size_t end = answer.find('\n', start);
    if (end == std::string::npos) {
      end = answer.size();
    }
    std::string line = answer.substr(start, end - start);
    start = end + 1;
    std::vector<std::string> f;
    size_t a = 0;
    for (;;) {
      size_t t = line.find('\t', a);
      f.push_back(line.substr(a, t == std::string::npos ? t : t - a));
      if (t == std::string::npos) {
        break;
      }
      a = t + 1;
    }
    out.push_back(std::move(f));
  }
  return out;
}

static void KeepGameName(const Friend& f) {
  constexpr std::string_view kPlaying = "Playing ";
  if (f.title_id && f.presence.size() > kPlaying.size() &&
      f.presence.compare(0, kPlaying.size(), kPlaying) == 0) {
    std::lock_guard<std::mutex> lock(game_names_mutex_);
    game_names_[f.title_id] = f.presence.substr(kPlaying.size());
  }
}

std::vector<Friend> Friends() {
  std::vector<Friend> out;
  std::string answer;
  if (!Available() || !Ask({"FRIENDLIST"}, &answer)) {
    return out;
  }
  for (const auto& f : Lines(answer)) {
    if (f.size() < 5 || f[0].empty()) {
      continue;
    }
    Friend fr;
    fr.xuid = std::strtoull(f[0].c_str(), nullptr, 16);
    fr.gamertag = f[1].substr(0, 15);
    fr.state = uint32_t(std::strtoul(f[2].c_str(), nullptr, 16));
    fr.title_id = uint32_t(std::strtoul(f[3].c_str(), nullptr, 16));
    fr.presence = f[4];
    if (fr.xuid) {
      KeepGameName(fr);
      out.push_back(std::move(fr));
    }
  }
  return out;
}

std::vector<uint8_t> FriendPicture(uint64_t xuid, uint32_t size) {
  std::vector<uint8_t> picture;
  std::string answer;
  // The PNG in hex; anything else ("NONE", or an older dashboard's "-1") isn't
  // a picture.
  constexpr std::string_view kPngStart = "89504e47";
  if (!Available() ||
      !Ask({"FRIENDPICTURE", fmt::format("{:016X}", xuid),
            fmt::format("{}", size)},
           &answer) ||
      answer.compare(0, kPngStart.size(), kPngStart) != 0) {
    return picture;
  }
  string_util::hex_string_to_array(picture, answer);
  return picture;
}

std::vector<Message> Messages() {
  std::vector<Message> out;
  std::string answer;
  if (!Available() || !Ask({"MESSAGELIST"}, &answer)) {
    return out;
  }
  for (const auto& f : Lines(answer)) {
    // (An older Basically360 doesn't know the request and answers "-1".)
    if (f.size() < 7 || f[0].empty()) {
      continue;
    }
    Message m;
    m.id = uint32_t(std::strtoul(f[0].c_str(), nullptr, 16));
    m.xuid = std::strtoull(f[1].c_str(), nullptr, 16);
    m.gamertag = f[2].substr(0, 15);
    m.type = uint32_t(std::strtoul(f[3].c_str(), nullptr, 10));
    m.read = f[4] == "1";
    m.time = std::strtoull(f[5].c_str(), nullptr, 10);
    m.text = f[6];
    if (f.size() > 7) {
      m.subject = f[7];
    }
    for (auto& c : m.text) {
      if (c == '\x1f') {
        c = '\n';
      }
    }
    if (m.id && m.xuid) {
      out.push_back(std::move(m));
    }
  }
  return out;
}

bool GuideOpen() {
  // The event is opened once the dashboard has made it; until then, looked for
  // again at most every two seconds (this is asked on every controller read).
  static std::atomic<HANDLE> event{nullptr};
  static std::atomic<int64_t> next_look{0};
  HANDLE h = event.load();
  if (!h) {
    const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now().time_since_epoch())
                            .count();
    if (now < next_look.load()) {
      return false;
    }
    next_look = now + 2000;
    h = OpenEventW(SYNCHRONIZE, FALSE, L"Local\\Basically360-guide-open");
    if (!h) {
      return false;
    }
    HANDLE expected = nullptr;
    if (!event.compare_exchange_strong(expected, h)) {
      CloseHandle(h);
      h = expected;
    }
  }
  return WaitForSingleObject(h, 0) == WAIT_OBJECT_0;
}

#else

bool Available() { return false; }

std::vector<Friend> Friends() { return {}; }

std::vector<uint8_t> FriendPicture(uint64_t xuid, uint32_t size) {
  (void)xuid;
  (void)size;
  return {};
}

std::vector<Message> Messages() { return {}; }

bool GuideOpen() { return false; }

bool Ask(const std::vector<std::string>& fields, std::string* reply) {
  (void)fields;
  (void)reply;
  return false;
}

#endif  // XE_PLATFORM_WIN32

}  // namespace b360
}  // namespace xam
}  // namespace kernel
}  // namespace xe

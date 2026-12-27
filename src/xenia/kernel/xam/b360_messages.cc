/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Basically360: the console's own Messages and Friends pages, given the     *
 * dashboard's messages and friends.                                         *
 ******************************************************************************
 */

#include "xenia/kernel/xam/b360_messages.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "third_party/fmt/include/fmt/format.h"
#include "xenia/base/cvar.h"
#include "xenia/base/logging.h"
#include "xenia/base/string.h"
#include "xenia/base/utf8.h"
#include "xenia/cpu/xex_module.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/user_module.h"
#include "xenia/kernel/util/shim_utils.h"
#include "xenia/kernel/xam/b360_bridge.h"
#include "xenia/kernel/xam/b360_xamlle.h"
#include "xenia/kernel/xam/user_profile.h"
#include "xenia/kernel/xam/xam_state.h"
#include "xenia/kernel/xthread.h"
#include "xenia/memory.h"

DECLARE_bool(b360_local_live);

namespace xe {
namespace kernel {
namespace xam {
namespace b360msg {

namespace {

// The calls below are the console's XMessage* functions as its Guide
// (hud.xex), Friends app (Guide.Friends.xex 17559) and dashboards make them.
// Nothing here goes to Xbox LIVE: the messages are the Basically360
// dashboard's, asked for over its pipe.

// One message in the list (0x60 bytes).
constexpr uint32_t kSummarySize = 0x60;
constexpr uint32_t kSummaryXuid = 0x00;         // u64, who sent it
constexpr uint32_t kSummaryTime = 0x10;         // FILETIME, when
constexpr uint32_t kSummaryId = 0x18;           // u32
constexpr uint32_t kSummaryFlags = 0x1C;        // u32, kFlag*
constexpr uint32_t kSummaryTitle = 0x20;        // u32, the title it's from
constexpr uint32_t kSummaryExpires = 0x24;      // u16, minutes after kTime
constexpr uint32_t kSummaryDetailsSize = 0x26;  // u16
constexpr uint32_t kSummaryType = 0x28;         // u8, kType*
constexpr uint32_t kSummaryGamertag = 0x29;     // char[15]
constexpr uint32_t kSummarySubject = 0x38;      // wchar[20]

constexpr uint32_t kFlagText = 0x8;
constexpr uint32_t kFlagRead = 0x10;

constexpr uint32_t kTypePersonal = 8;

// The console's messages last 30 days.
constexpr uint32_t kExpiresMinutes = 30 * 24 * 60;

// Properties of a message.
constexpr uint16_t kPropertyText = 0x06C4;      // wchar[], up to 0x200 bytes
constexpr uint16_t kPropertyLanguage = 0x04C5;  // u32
constexpr uint32_t kTextBytes = 0x200;

// The dashboard's title ID, for messages from no game.
constexpr uint32_t kDashTitle = 0xFFFE07D1;

// What a message's details buffer holds here (its reader is GetProperty
// below, so the layout is Xenia's own): kDetailsMagic, the message's number,
// the text's size in bytes with its ending 0, the text (UTF-16BE).
constexpr uint32_t kDetailsMagic = 0x42333630;  // "B360"
constexpr uint32_t kDetailsText = 12;

// An I/O request's packed call (b360_title_storage.cc has more of it).
constexpr uint32_t kRequestFunction = 0x00;
constexpr uint32_t kRequestArgs = 0x18;
constexpr uint32_t kRequestArgsSize = 0x1C;
constexpr uint32_t kRequestResults = 0x2C;
constexpr uint32_t kRequestResultsSize = 0x30;

constexpr uint32_t kFunctionFriendAddByTag = 0x201;
constexpr uint32_t kFunctionFriendRemove = 0x202;
constexpr uint32_t kFunctionFriendAdd = 0x203;
constexpr uint32_t kFunctionFriendAnswer = 0x204;
constexpr uint32_t kFunctionMessageSend = 0x512;
constexpr uint32_t kFunctionGameInvite = 0x583;
constexpr uint32_t kFunctionPartyInvite = 0x587;

// Where their arguments are, by xam's own list of the calls (17559's is at
// 0x81A888C8): in the order they're sent, not the order the function takes
// them.
// 0x201: u64 me, u64, u32 length, char name[length] with its end, u32: only
// as long as the name needs.
constexpr uint32_t kAddNameLength = 0x10;
constexpr uint32_t kAddName = 0x14;
constexpr uint32_t kAddNameChars = 16;
// 0x202, 0x203, 0x204: 0x20 bytes of ticket, u64 me, u64 friend, and for
// 0x204 u32 whether the answer is yes. These have their low byte first.
constexpr uint32_t kFriendXuid = 0x28;
constexpr uint32_t kFriendAnswer = 0x30;
// 0x512: u64 me, u32 message, u32 count, u64 to[100].
constexpr uint32_t kSendMessage = 0x08;
constexpr uint32_t kSendTo = 0x10;

// A message being written.
struct Draft {
  std::u16string text;
};

std::mutex mutex_;
std::vector<b360::Message> inbox_;  // as last listed
std::map<uint32_t, Draft> drafts_;
uint32_t next_draft_ = 0xB3600001;

Memory* memory() { return kernel_state()->memory(); }

bool Valid(uint32_t address) {
  return address >= 0x00010000 && address < 0xFFFF0000 &&
         memory()->LookupHeap(address);
}

template <typename T>
T Read(uint32_t address) {
  return Valid(address)
             ? xe::load_and_swap<T>(memory()->TranslateVirtual(address))
             : T(0);
}

template <typename T>
void Write(uint32_t address, T value) {
  if (Valid(address)) {
    xe::store_and_swap<T>(memory()->TranslateVirtual(address), value);
  }
}

// The marshalled arguments: 16-byte entries of {be u32 size, u32, be u64
// address}, their count at +0x200.
struct Args {
  uint32_t block;
  uint32_t count() const { return Read<uint32_t>(block + 0x200); }
  uint32_t address(uint32_t i) const {
    return i < count() ? uint32_t(Read<uint64_t>(block + i * 16 + 8)) : 0;
  }
  template <typename T>
  T value(uint32_t i) const {
    return Read<T>(address(i));
  }
};

void WriteText(uint32_t address, const std::u16string& text) {
  auto p = memory()->TranslateVirtual<uint8_t*>(address);
  for (size_t i = 0; i < text.size(); ++i) {
    xe::store_and_swap<uint16_t>(p + i * 2, uint16_t(text[i]));
  }
  xe::store_and_swap<uint16_t>(p + text.size() * 2, 0);
}

std::u16string ReadText(const uint8_t* p, size_t max_chars) {
  std::u16string text;
  for (size_t i = 0; i < max_chars; ++i) {
    const char16_t c = xe::load_and_swap<uint16_t>(p + i * 2);
    if (!c) {
      break;
    }
    text.push_back(c);
  }
  return text;
}

// Cut to a number of characters, with "..." when something's left out.
std::u16string Shorten(std::u16string text, size_t max_chars) {
  if (text.size() > max_chars) {
    text.resize(max_chars - 3);
    if (!text.empty() && (text.back() & 0xFC00) == 0xD800) {
      text.pop_back();  // half of a surrogate pair
    }
    text += u"...";
  }
  return text;
}

// Whether an XUID is the first signed-in profile's, whose Basically360's
// friends and messages are.
bool IsPlayerOne(uint64_t xuid) {
  auto user = kernel_state()->xam_state()->GetUserProfile(uint32_t(0));
  return user && (user->xuid() == xuid || user->GetOnlineXUID() == xuid);
}

// A call that says how it went in an XOVERLAPPED when it's given one.
X_HRESULT Finish(uint32_t overlapped_ptr, X_HRESULT result) {
  if (!overlapped_ptr) {
    return result;
  }
  kernel_state()->CompleteOverlappedImmediateEx(
      overlapped_ptr,
      XSUCCEEDED(result) ? X_ERROR_SUCCESS : X_ERROR_FUNCTION_FAILED, result,
      0);
  return X_E_SUCCESS;
}

// Asks the dashboard to do something: "OK", or "FAIL" and why.
bool Do(const std::vector<std::string>& fields, std::string* why = nullptr) {
  std::string reply;
  if (!b360::Available() || !b360::Ask(fields, &reply)) {
    XELOGW("Basically360 {}: the dashboard isn't there", fields[0]);
    return false;
  }
  const bool ok = reply.compare(0, 2, "OK") == 0;
  XELOGI("Basically360 {}: {}", fields[0], ok ? "done" : reply);
  if (why && !ok) {
    *why = reply;
  }
  return ok;
}

// (0x58024) XMessageEnumerate(xuid, *count, *summaries): count is the room
// there is, then how many there are.
X_HRESULT Enumerate(const Args& args) {
  const uint32_t count_ptr = args.address(1);
  const uint32_t out = args.address(2);
  if (args.count() < 3 || !Valid(count_ptr)) {
    return X_E_INVALIDARG;
  }
  const uint32_t room = std::min(Read<uint32_t>(count_ptr), 1000u);
  uint32_t count = 0;
  if (IsPlayerOne(args.value<uint64_t>(0))) {
    auto messages = b360::Messages();
    for (const auto& m : messages) {
      if (count >= room || !Valid(out)) {
        break;
      }
      const uint32_t item = out + count * kSummarySize;
      auto p = memory()->TranslateVirtual<uint8_t*>(item);
      std::memset(p, 0, kSummarySize);
      const std::u16string text = xe::to_utf16(m.text);
      Write<uint64_t>(item + kSummaryXuid, m.xuid);
      Write<uint64_t>(item + kSummaryTime,
                      (m.time + 11644473600ull) * 10000000ull);
      Write<uint32_t>(item + kSummaryId, m.id);
      Write<uint32_t>(item + kSummaryFlags, (text.empty() ? 0 : kFlagText) |
                                                (m.read ? kFlagRead : 0));
      Write<uint32_t>(item + kSummaryTitle, kDashTitle);
      Write<uint16_t>(item + kSummaryExpires, uint16_t(kExpiresMinutes));
      Write<uint16_t>(
          item + kSummaryDetailsSize,
          uint16_t(kDetailsText +
                   std::min<size_t>(text.size() * 2 + 2, kTextBytes)));
      Write<uint8_t>(item + kSummaryType, uint8_t(m.type));
      std::memcpy(p + kSummaryGamertag, m.gamertag.data(),
                  std::min<size_t>(m.gamertag.size(), 15));
      // The subject: its own, or the message's start, on one line.
      std::u16string subject =
          m.subject.empty() ? text : xe::to_utf16(m.subject);
      std::replace(subject.begin(), subject.end(), u'\n', u' ');
      WriteText(item + kSummarySubject, Shorten(subject, 19));
      ++count;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    inbox_ = std::move(messages);
  }
  Write<uint32_t>(count_ptr, count);
  XELOGD("XMessageEnumerate(room for {}) -> {}", room, count);
  return X_E_SUCCESS;
}

// A message opened: its flags to set and to clear.
void MarkRead(uint64_t xuid, uint32_t id, uint32_t set) {
  if ((set & kFlagRead) && IsPlayerOne(xuid)) {
    Do({"MESSAGEREAD", fmt::format("{:08X}", id)});
  }
}

// (0x5802A) A message's details, for GetProperty: (xuid, message, flags to
// set, flags to clear, size, *buffer, overlapped).
X_HRESULT GetDetails(const Args& args) {
  const uint32_t id = args.value<uint32_t>(1);
  const uint32_t size = args.value<uint32_t>(4);
  const uint32_t buffer = args.address(5);
  const uint32_t overlapped = args.address(6);
  if (args.count() < 6 || !Valid(buffer) || size < kDetailsText + kTextBytes) {
    return X_E_INVALIDARG;
  }
  X_HRESULT result = X_E_NOTFOUND;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& m : inbox_) {
      if (m.id != id) {
        continue;
      }
      const std::u16string text =
          Shorten(xe::to_utf16(m.text), kTextBytes / 2 - 1);
      std::memset(memory()->TranslateVirtual(buffer), 0, size);
      Write<uint32_t>(buffer, kDetailsMagic);
      Write<uint32_t>(buffer + 4, id);
      Write<uint32_t>(buffer + 8, uint32_t(text.size() * 2 + 2));
      WriteText(buffer + kDetailsText, text);
      result = X_E_SUCCESS;
      break;
    }
  }
  XELOGD("XMessage details of {:08X} -> {:08X}", id, uint32_t(result));
  if (XSUCCEEDED(result)) {
    MarkRead(args.value<uint64_t>(0), id, args.value<uint32_t>(2));
  }
  return Finish(overlapped, result);
}

// (0x5802C) One property out of a message's details: (*details, tag, size,
// *value, *value size, *flags).
X_HRESULT GetProperty(const Args& args) {
  const uint32_t details = args.address(0);
  const uint16_t tag = args.value<uint16_t>(1);
  const uint32_t room = args.value<uint32_t>(2);
  const uint32_t out = args.address(3);
  if (Read<uint32_t>(details) != kDetailsMagic) {
    return X_E_INVALIDARG;
  }
  uint32_t size = 0;
  if (tag == kPropertyText) {
    size = Read<uint32_t>(details + 8);
    if (size > room || !Valid(out)) {
      return X_E_INSUFFICIENT_BUFFER;
    }
    std::memcpy(memory()->TranslateVirtual(out),
                memory()->TranslateVirtual(details + kDetailsText), size);
  } else if (tag == kPropertyLanguage) {
    size = 4;
    if (size > room || !Valid(out)) {
      return X_E_INSUFFICIENT_BUFFER;
    }
    Write<uint32_t>(out, 1);  // English
  } else {
    return X_E_NOTFOUND;
  }
  Write<uint32_t>(args.address(4), size);
  Write<uint32_t>(args.address(5), 0);
  return X_E_SUCCESS;
}

// (0x5802D) A message's flags: (xuid, message, set, clear, overlapped).
X_HRESULT SetFlags(const Args& args) {
  MarkRead(args.value<uint64_t>(0), args.value<uint32_t>(1),
           args.value<uint32_t>(2));
  return Finish(args.address(4), X_E_SUCCESS);
}

// (0x5802E) A message deleted, and whoever sent it blocked if asked: (xuid,
// message, block, overlapped).
X_HRESULT Delete(const Args& args) {
  const bool ok =
      IsPlayerOne(args.value<uint64_t>(0)) &&
      Do({"MESSAGEDELETE", fmt::format("{:08X}", args.value<uint32_t>(1)),
          args.value<uint32_t>(2) ? "1" : "0"});
  return Finish(args.address(3), ok ? X_E_SUCCESS : X_E_FAIL);
}

// (0x58026-0x58028) A message being written: made (type, properties, context,
// flags, minutes, *handle), given its text (handle, tag, size, *value, flags),
// closed (handle).
X_HRESULT Create(const Args& args) {
  if (args.count() < 6 || !Valid(args.address(5))) {
    return X_E_INVALIDARG;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  const uint32_t handle = next_draft_++;
  drafts_[handle] = {};
  Write<uint32_t>(args.address(5), handle);
  XELOGD("XMessageCreate(type {}) -> {:08X}", args.value<uint32_t>(0), handle);
  return X_E_SUCCESS;
}

X_HRESULT SetProperty(const Args& args) {
  std::lock_guard<std::mutex> lock(mutex_);
  auto it = drafts_.find(args.value<uint32_t>(0));
  if (it == drafts_.end()) {
    return X_E_INVALIDARG;
  }
  const uint16_t tag = args.value<uint16_t>(1);
  const uint32_t size = args.value<uint32_t>(2);
  const uint32_t value = args.address(3);
  if (tag == kPropertyText && Valid(value)) {
    it->second.text =
        ReadText(memory()->TranslateVirtual<const uint8_t*>(value), size / 2);
  }
  XELOGD("XMessageSetProperty({:08X}, {:04X}, {} bytes)", it->first, tag, size);
  return X_E_SUCCESS;
}

X_HRESULT Close(const Args& args) {
  std::lock_guard<std::mutex> lock(mutex_);
  drafts_.erase(args.value<uint32_t>(0));
  return X_E_SUCCESS;
}

// An I/O request's packed call: the arguments one after the other,
// big-endian.
struct Request {
  uint32_t function = 0;
  std::vector<uint8_t> args;
  uint32_t results = 0;
  uint32_t results_size = 0;

  template <typename T>
  T value(size_t offset) const {
    return offset + sizeof(T) <= args.size()
               ? xe::load_and_swap<T>(args.data() + offset)
               : T(0);
  }
  // The same, low byte first.
  template <typename T>
  T value_le(size_t offset) const {
    return offset + sizeof(T) <= args.size() ? xe::load<T>(args.data() + offset)
                                             : T(0);
  }
  // Every online XUID (0009...) from an offset on.
  std::vector<uint64_t> xuids(size_t offset) const {
    std::vector<uint64_t> out;
    while (offset + 8 <= args.size()) {
      const auto xuid = value<uint64_t>(offset);
      if (xuid >> 48 == 0x0009) {
        out.push_back(xuid);
        offset += 8;
      } else {
        offset += 4;
      }
    }
    return out;
  }
  // A gamertag of at most so many characters, its length before it. It ends at
  // its 0, or where the arguments do.
  std::string name(size_t length_offset, size_t offset, size_t room) const {
    if (offset >= args.size()) {
      return {};
    }
    const size_t length = std::min<size_t>(
        {value<uint32_t>(length_offset), room, args.size() - offset});
    const auto* p = reinterpret_cast<const char*>(args.data() + offset);
    return std::string(p, std::find(p, p + length, '\0'));
  }
};

bool ReadRequest(uint32_t buffer_ptr, uint32_t buffer_length, Request* out) {
  if (buffer_length != 0x28 || !Valid(buffer_ptr)) {
    return false;
  }
  const uint32_t block = Read<uint32_t>(buffer_ptr);
  const uint32_t args = Read<uint32_t>(block + kRequestArgs);
  const uint32_t size = Read<uint32_t>(block + kRequestArgsSize);
  if (!Valid(block) || !Valid(args) || size < 8 || size > 0x8000) {
    return false;
  }
  out->function = Read<uint32_t>(block + kRequestFunction);
  auto p = memory()->TranslateVirtual<const uint8_t*>(args);
  out->args.assign(p, p + size);
  out->results = Read<uint32_t>(block + kRequestResults);
  out->results_size = Read<uint32_t>(block + kRequestResultsSize);
  return true;
}

// Does what a request asks for (on Xenia's own thread: Discord takes a
// moment). False: it didn't work, and why (for a friend added by name).
bool Run(const Request& request, const std::u16string& text,
         std::string* why = nullptr) {
  switch (request.function) {
    case kFunctionMessageSend: {
      std::string to;
      for (const uint64_t xuid : request.xuids(kSendTo)) {
        to += fmt::format("{}{:016X}", to.empty() ? "" : ",", xuid);
      }
      return !to.empty() && !text.empty() &&
             Do({"MESSAGESEND", to, xe::to_utf8(text)});
    }
    case kFunctionFriendAddByTag: {
      const std::string name =
          request.name(kAddNameLength, kAddName, kAddNameChars);
      return !name.empty() && Do({"FRIENDADDNAME", name}, why);
    }
    default: {
      const auto friend_xuid =
          fmt::format("{:016X}", request.value_le<uint64_t>(kFriendXuid));
      if (request.function == kFunctionFriendRemove) {
        return Do({"FRIENDREMOVE", friend_xuid});
      }
      if (request.function == kFunctionFriendAdd) {
        return Do({"FRIENDADD", friend_xuid});
      }
      if (request.function == kFunctionFriendAnswer) {
        return Do({"FRIENDANSWER", friend_xuid,
                   request.value_le<uint32_t>(kFriendAnswer) ? "1" : "0"});
      }
      return false;  // game and party invites: nothing to join
    }
  }
}

// Whether Discord refused because nobody has that name.
bool SaysNoSuchUser(const std::string& why) {
  const std::string lower = xe::utf8::lower_ascii(why);
  return lower.find("unknown user") != std::string::npos ||
         lower.find("no user") != std::string::npos ||
         lower.find("username") != std::string::npos;
}

// Who is in the dashboard's friends list, and how (a request, a friend).
std::map<uint64_t, uint32_t> FriendStates() {
  std::map<uint64_t, uint32_t> states;
  for (const auto& f : b360::Friends()) {
    states[f.xuid] = f.state;
  }
  return states;
}

// The same, for a request that changes the friends list. The Guide's page
// keeps its circle turning until xam says that the list has changed (as Xbox
// LIVE tells the console), at most 20 seconds, and then asks for the list
// again: so xam says it once the dashboard's list has the change, which
// Discord tells it of a moment after it has agreed.
bool RunFriends(const Request& request) {
  constexpr int kListTries = 15;
  constexpr auto kListWait = std::chrono::milliseconds(200);
  const auto before = FriendStates();
  std::string why;
  if (!Run(request, {}, &why)) {
    if (request.function == kFunctionFriendAddByTag && SaysNoSuchUser(why)) {
      // Its page has words for this, and lets the name be changed.
      b360::XamLleBroadcast(kXNotificationFriendsFriendRequestResult,
                            uint32_t(X_E_NO_SUCH_USER));
      return true;
    }
    return false;
  }
  for (int i = 0; i < kListTries && FriendStates() == before; ++i) {
    std::this_thread::sleep_for(kListWait);
  }
  switch (request.function) {
    case kFunctionFriendAddByTag:
      b360::XamLleBroadcast(kXNotificationFriendsFriendRequestResult,
                            uint32_t(X_E_SUCCESS));
      break;
    case kFunctionFriendRemove:
      b360::XamLleBroadcast(kXNotificationFriendsFriendRemoved, 0);
      break;
    case kFunctionFriendAdd:
    case kFunctionFriendAnswer:
      b360::XamLleBroadcast(kXNotificationFriendsFriendAnswerReceived, 0);
      break;
    default:
      break;
  }
  b360::XamLleBroadcast(kXNotificationFriendsPresenceChanged, 0);
  return true;
}

bool ChangesFriends(uint32_t function) {
  return function == kFunctionFriendAddByTag ||
         function == kFunctionFriendRemove || function == kFunctionFriendAdd ||
         function == kFunctionFriendAnswer;
}

}  // namespace

bool AnswersSystemApps(uint32_t message) {
  if (!cvars::b360_local_live) {
    return false;
  }
  switch (message) {
    case 0x00058003:  // the logon state
    case 0x00058004:  // the logon's number
    case 0x00058017:  // what goes with a request to Xbox LIVE
    case 0x00058019:  // presence
    case 0x0005801C:  // one XUID's state
    case 0x0005801E:  // presence, kept up to date
    case 0x00058020:  // friends
    case 0x00058024:  // messages
    case 0x00058026:
    case 0x00058027:
    case 0x00058028:
    case 0x0005802A:
    case 0x0005802C:
    case 0x0005802D:
    case 0x0005802E:
    case 0x00058044:  // ... and no longer
      return true;
  }
  return false;
}

bool AnswersGamerCard(uint32_t message) {
  return cvars::b360_local_live &&
         (message == 0x00058019 || message == 0x00058020);
}

std::optional<X_HRESULT> Call(uint32_t message, uint32_t buffer_ptr,
                              uint32_t block) {
  if (!cvars::b360_local_live) {
    return std::nullopt;
  }
  switch (message) {
    case 0x00058017:
      // (*value): sent along with a request; the requests answered here don't
      // look at it, but none is made when this fails.
      Write<uint32_t>(buffer_ptr, 0);
      return X_E_SUCCESS;
    case 0x0005801E:
    case 0x00058044:
      return X_E_SUCCESS;
    case 0x00058024:
    case 0x00058026:
    case 0x00058027:
    case 0x00058028:
    case 0x0005802A:
    case 0x0005802C:
    case 0x0005802D:
    case 0x0005802E:
      break;
    default:
      return std::nullopt;
  }
  const Args args{block};
  if (!Valid(block) || !args.count() || args.count() > 32) {
    return X_E_INVALIDARG;
  }
  switch (message) {
    case 0x00058024:
      return Enumerate(args);
    case 0x00058026:
      return Create(args);
    case 0x00058027:
      return Close(args);
    case 0x00058028:
      return SetProperty(args);
    case 0x0005802A:
      return GetDetails(args);
    case 0x0005802C:
      return GetProperty(args);
    case 0x0005802D:
      return SetFlags(args);
    default:
      return Delete(args);
  }
}

std::optional<uint32_t> StartRequest(uint32_t message, uint32_t buffer_ptr,
                                     uint32_t buffer_length,
                                     uint32_t overlapped_ptr) {
  // 0x50000 and the call's place in xam's list of them, which differs from
  // one xam to the next: the call's own number is in the request.
  if (!cvars::b360_local_live || (message & 0xFFFFF000) != 0x00050000) {
    return std::nullopt;
  }
  Request request;
  if (!ReadRequest(buffer_ptr, buffer_length, &request)) {
    return std::nullopt;
  }
  std::u16string text;
  switch (request.function) {
    case kFunctionMessageSend: {
      std::lock_guard<std::mutex> lock(mutex_);
      auto it = drafts_.find(request.value<uint32_t>(kSendMessage));
      if (it != drafts_.end()) {
        text = it->second.text;
      }
      break;
    }
    case kFunctionFriendAddByTag:
    case kFunctionFriendRemove:
    case kFunctionFriendAdd:
    case kFunctionFriendAnswer:
    case kFunctionGameInvite:
    case kFunctionPartyInvite:
      break;
    default:
      return std::nullopt;
  }
  XELOGI("Basically360: Xbox LIVE request {:03X} (message {:08X})",
         request.function, message);
  if (Valid(request.results) && request.results_size &&
      request.results_size <= 0x8000) {
    std::memset(memory()->TranslateVirtual(request.results), 0,
                request.results_size);
  }
  const auto run = [request, text] {
    return ChangesFriends(request.function) ? RunFriends(request)
                                            : Run(request, text);
  };
  if (!overlapped_ptr) {
    return run() ? X_ERROR_SUCCESS : X_ERROR_FUNCTION_FAILED;
  }
  kernel_state()->CompleteOverlappedDeferredEx(
      [run](uint32_t& extended_error, uint32_t& length) -> X_RESULT {
        const bool ok = run();
        extended_error = uint32_t(ok ? X_E_SUCCESS : X_E_FAIL);
        length = 0;
        return ok ? X_ERROR_SUCCESS : X_ERROR_FUNCTION_FAILED;
      },
      overlapped_ptr);
  XThread::SetLastError(0);
  return X_ERROR_IO_PENDING;
}

void PatchGuideFriends(UserModule* module) {
  if (!cvars::b360_local_live || !module || !module->xex_module() ||
      !xe::utf8::equal_case(module->name(), "Guide.Friends")) {
    return;
  }
  // Guide.Friends.xex 17559 (online\20449700).
  static constexpr struct {
    uint32_t address, old_word, new_word;
  } kWords[] = {
      // XamShowKeyboardUI's flags: 4 (gamertag keyboard) -> 0 (every key).
      {0x90121FF8, 0x38800004, 0x38800000},
      {0x9012A55C, 0x38800004, 0x38800000},
      // Is it a gamertag: 1 to 15 characters (checked just before) will do.
      {0x90135D48, 0xA17F0000, 0x3BA00001},  // lhz r11, 0(r31) -> li r29, 1
      {0x90135D4C, 0x2B0B0041, 0x48000088},  // cmplwi 'A' -> b 0x90135DD4
  };
  const auto* xex = module->xex_module();
  const uint32_t base = xex->base_address();
  const uint32_t end = base + xex->image_size();
  for (const auto& w : kWords) {
    if (w.address < base || w.address + 4 > end ||
        Read<uint32_t>(w.address) != w.old_word) {
      XELOGW(
          "Basically360: this Guide.Friends.xex isn't 17559's; left as it is");
      return;
    }
  }
  for (const auto& w : kWords) {
    auto heap = memory()->LookupHeap(w.address);
    const uint32_t page = heap->page_size();
    heap->Protect(w.address & ~(page - 1), page,
                  kMemoryProtectRead | kMemoryProtectWrite);
    Write<uint32_t>(w.address, w.new_word);
  }
  XELOGI("Basically360: the Guide's Friends page takes Discord names");
}

}  // namespace b360msg
}  // namespace xam
}  // namespace kernel
}  // namespace xe

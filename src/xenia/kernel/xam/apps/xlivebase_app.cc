/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2021 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/xam/apps/xlivebase_app.h"

#include <algorithm>
#include <cstring>

#include "xenia/base/cvar.h"
#include "xenia/base/logging.h"
#include "xenia/base/string.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/xam/b360_avatar_editor.h"
#include "xenia/kernel/xam/b360_bridge.h"
#include "xenia/kernel/xam/b360_live_web.h"
#include "xenia/kernel/xam/b360_messages.h"
#include "xenia/kernel/xam/b360_title_storage.h"
#include "xenia/kernel/xam/lan_live.h"
#include "xenia/kernel/xam/user_profile.h"
#include "xenia/kernel/xam/xam_state.h"
#include "xenia/kernel/xenumerator.h"

DECLARE_bool(xnet_online);

DEFINE_bool(b360_local_live, false,
            "Basically360: tell titles (the 360's own dashboard) that the "
            "Xbox Live logon is done, so its Live pages (Friends) open with "
            "the friends Basically360 gives it. Nothing connects anywhere: "
            "the title's networking stays as xnet_online has it (off). Use "
            "with xam_signin_live.",
            "Kernel");

namespace xe {
namespace kernel {
namespace xam {
namespace apps {

XLiveBaseApp::XLiveBaseApp(KernelState* kernel_state)
    : App(kernel_state, 0xFC) {}

// http://mb.mirage.org/bugzilla/xliveless/main.c

X_HRESULT XLiveBaseApp::DispatchMessageSync(uint32_t message,
                                            uint32_t buffer_ptr,
                                            uint32_t buffer_length) {
  // NOTE: buffer_length may be zero or valid.
  auto buffer = memory_->TranslateVirtual(buffer_ptr);
  switch (message) {
    case 0x0005008C: {
      // Called on startup of blades dashboard v1888 to v2858
      XELOGD("XLiveBaseUnk5008C, unimplemented");
      return X_E_FAIL;
    }
    case 0x00050094: {
      // Called on startup of blades dashboard v4532 to v4552
      XELOGD("XLiveBaseUnk50094, unimplemented");
      return X_E_FAIL;
    }
    // Basically360: Xbox LIVE web service calls (the 17559 search app,
    // Home's Bing tile), answered from the pretend web host's folder
    // (b360_live_web.cc has the layouts).
    case 0x00058072:
      if (b360web::Enabled()) {
        return b360web::WebServiceSize(buffer_ptr, buffer_length);
      }
      break;
    case 0x0005806A:
      if (b360web::Enabled()) {
        return b360web::WebServiceCall(buffer_ptr, buffer_length);
      }
      break;
    case 0x0005806B:
      if (b360web::Enabled()) {
        return b360web::WebServiceStart(buffer_ptr, buffer_length);
      }
      break;
    case 0x0005806D:
      if (b360web::Enabled()) {
        return b360web::WebServiceResponse(buffer_ptr, buffer_length);
      }
      break;
    case 0x0005806E:
      if (b360web::Enabled()) {
        return b360web::WebServiceRead(buffer_ptr, buffer_length);
      }
      break;
    case 0x0005806F:
      if (b360web::Enabled()) {
        return b360web::WebServiceClose(buffer_ptr, buffer_length);
      }
      break;
    case 0x00058003: {
      /* Notes:
         - Called on startup of dashboard (netplay build)
         - used by other internet funtions to check if online (e.g.
         XamGetLiveHiveValueA)
         - Return is Saved elsewhere and used here
      */
      XELOGD("XLiveBaseLogonGetHR, implemented in netplay");
      if (cvars::xnet_online || cvars::b360_local_live) {
        // Basically360: the title's own servers are reachable (xnet_online),
        // or the logon is only said to be done (b360_local_live).
        return 0x001510F0;  // X_ONLINE_S_LOGON_CONNECTION_ESTABLISHED
      }
      return 0x001510F1;  // X_ONLINE_S_LOGON_DISCONNECTED
    }
    case 0x00058004: {
      /* Notes:
         - Called on startup, seems to just return a bool in the buffer.
         - It is Saved elsewhere and used here
      */
      assert_true(!buffer_length || buffer_length == 4);
      XELOGD("XLiveBaseGetLogonId({:08X})", buffer_ptr);
      xe::store_and_swap<uint32_t>(buffer, 1);  // ?
      return X_E_SUCCESS;
    }
    case 0x00058006: {
      // Buffer only set when online
      assert_true(!buffer_length || buffer_length == 4);
      XELOGD("XLiveBaseGetNatType({:08X})", buffer_ptr);
      return 0x80151802;  // X_ONLINE_E_LOGON_NOT_LOGGED_ON
    }
    case 0x00058007: {
      // Occurs if title calls XOnlineGetServiceInfo, expects dwServiceId
      // and pServiceInfo. pServiceInfo should contain pointer to
      // XONLINE_SERVICE_INFO structure.
      XELOGD("XLiveBaseOnlineGetServiceInfo({:08X}, {:08X})", buffer_ptr,
             buffer_length);
      return 0x80151802;  // X_ONLINE_E_LOGON_NOT_LOGGED_ON
    }
    case 0x00058009: {
      // Taken to be XContentGetMarketplaceCounts(user_index,
      // content_categories, results_size, *results, *overlapped): buffer
      // holds the first four arguments (16 bytes), results an
      // XOFFERING_CONTENTAVAILABLE_RESULT {new offers, total offers}.
      // Minecraft: Xbox 360 Edition sends it when Mini Games is opened (its
      // log ended here, the loading screen spinning). No Marketplace here:
      // nothing new, nothing offered.
      if (!buffer || buffer_length < 16) {
        return X_E_INVALIDARG;
      }
      const uint32_t user_index = xe::load_and_swap<uint32_t>(buffer + 0);
      const uint32_t categories = xe::load_and_swap<uint32_t>(buffer + 4);
      const uint32_t results_size = xe::load_and_swap<uint32_t>(buffer + 8);
      const uint32_t results_ptr = xe::load_and_swap<uint32_t>(buffer + 12);
      if (results_ptr >= 0x30000000 && results_ptr < 0xA0000000 &&
          results_size) {
        std::memset(memory_->TranslateVirtual(results_ptr), 0,
                    std::min<uint32_t>(results_size, 8));
      }
      XELOGD(
          "XContentGetMarketplaceCounts(user {}, categories {:08X}, {} bytes "
          "at {:08X}) -> no offers",
          user_index, categories, results_size, results_ptr);
      return X_E_SUCCESS;
    }
    case 0x00058020: {
      // XFriendsCreateEnumerator(user_index, starting_index,
      // friends_to_return, *buffer_size, *enum_handle). The XDK's wrapper
      // marshals its arguments into buffer_length: 16-byte entries of
      // {be u32 size, u32 pad, be u64 address of the argument} with the entry
      // count at +0x200; the first three addresses point at copies of the
      // values, the last two are the caller's out pointers (seen in Plants vs.
      // Zombies Garden Warfare, 0x882E4CA8, whose EA network library retries
      // forever while this fails). Answer with an empty friends list: a valid
      // enumerator that XamEnumerate reports as ERROR_NO_MORE_FILES.
      if (!buffer_length) {
        return X_E_INVALIDARG;
      }
      auto args = memory_->TranslateVirtual<uint8_t*>(buffer_length);
      uint32_t arg_count = xe::load_and_swap<uint32_t>(args + 0x200);
      if (arg_count < 5) {
        XELOGW("XFriendsCreateEnumerator: {} marshalled arguments", arg_count);
        return X_E_INVALIDARG;
      }
      auto arg_address = [&](uint32_t i) {
        return uint32_t(xe::load_and_swap<uint64_t>(args + i * 16 + 8));
      };
      auto arg_value = [&](uint32_t i) {
        uint32_t address = arg_address(i);
        return address ? xe::load_and_swap<uint32_t>(
                             memory_->TranslateVirtual(address))
                       : 0u;
      };
      const uint32_t user_index = arg_value(0);
      const uint32_t starting_index = arg_value(1);
      uint32_t friends_to_return = std::max(arg_value(2), 1u);
      const uint32_t buffer_size_ptr = arg_address(3);
      const uint32_t handle_ptr = arg_address(4);
      // XONLINE_FRIEND: XUID, gamertag[16], state, session id, title id, user
      // time, invite id, invite time, rich presence length, wchar[64].
      constexpr uint32_t kFriendSize = 0xC4;
      auto e = make_object<XStaticUntypedEnumerator>(
          kernel_state_, friends_to_return, kFriendSize);
      auto result = e->Initialize(user_index, 0xFC, 0x58021, 0x58022, 0);
      if (XFAILED(result)) {
        return X_E_FAIL;
      }
      // Basically360 (lan_live): the profiles signed in on the other copies
      // of Xenia on this home network, online and playing - joinable when the
      // copy hosts a session (Minecraft's Join tab lists a friend that is
      // ONLINE and JOINABLE, playing its own title, with a session id).
      size_t lan_friends = 0;
      if (lan_live::Enabled()) {
        for (const auto& f : lan_live::Friends(0)) {
          if (lan_friends >= friends_to_return) {
            break;
          }
          uint8_t* item = e->AppendItem();
          std::memset(item, 0, kFriendSize);
          xe::store_and_swap<uint64_t>(item + 0x00, f.xuid);
          std::strncpy(reinterpret_cast<char*>(item + 0x08), f.gamertag.c_str(),
                       15);
          uint32_t state = 0x1 | 0x2;  // ONLINE, PLAYING
          if (f.joinable) {
            state |= 0x10;  // JOINABLE
            std::memcpy(item + 0x1C, f.session_id.data(), 8);
          }
          xe::store_and_swap<uint32_t>(item + 0x18, state);
          xe::store_and_swap<uint32_t>(item + 0x24, f.title_id);
          const char* presence = f.joinable ? "Playing a game" : "Online";
          size_t n = std::strlen(presence);
          xe::store_and_swap<uint32_t>(item + 0x40, uint32_t(n));
          for (size_t i = 0; i < n; ++i) {
            xe::store_and_swap<uint16_t>(item + 0x44 + i * 2,
                                         uint16_t(presence[i]));
          }
          ++lan_friends;
        }
      }
      // Basically360 (v3.00): the dashboard's friends - its Discord friends,
      // requests both ways, what the ones on Basically360 are playing - for the
      // 360's own dashboard and any game that lists friends. Only this
      // computer's list; nothing goes to Xbox Live.
      size_t b360_friends = 0;
      if (user_index == 0) {
        // All of them: friends_to_return is how many each XamEnumerate gives,
        // and the console's gamer card asks for 16 until there are no more.
        auto list = b360::Friends();
        for (size_t i = starting_index; i < list.size(); ++i) {
          const auto& f = list[i];
          uint8_t* item = e->AppendItem();
          std::memset(item, 0, kFriendSize);
          xe::store_and_swap<uint64_t>(item + 0x00, f.xuid);
          std::strncpy(reinterpret_cast<char*>(item + 0x08), f.gamertag.c_str(),
                       15);
          xe::store_and_swap<uint32_t>(item + 0x18, f.state);
          xe::store_and_swap<uint32_t>(item + 0x24, f.title_id);
          std::u16string presence = xe::to_utf16(f.presence);
          if (presence.size() > 63) {
            presence.resize(63);
          }
          xe::store_and_swap<uint32_t>(item + 0x40, uint32_t(presence.size()));
          for (size_t c = 0; c < presence.size(); ++c) {
            xe::store_and_swap<uint16_t>(item + 0x44 + c * 2,
                                         uint16_t(presence[c]));
          }
          ++b360_friends;
        }
        if (!list.empty()) {
          XELOGI(
              "XFriendsCreateEnumerator: {} of Basically360's {} friend(s), "
              "first {} {:016X} state {:08X}",
              b360_friends, list.size(), list[0].gamertag, list[0].xuid,
              list[0].state);
        }
      }
      if (buffer_size_ptr) {
        xe::store_and_swap<uint32_t>(memory_->TranslateVirtual(buffer_size_ptr),
                                     kFriendSize * friends_to_return);
      }
      if (handle_ptr) {
        xe::store_and_swap<uint32_t>(memory_->TranslateVirtual(handle_ptr),
                                     e->handle());
      }
      XELOGD(
          "XFriendsCreateEnumerator(user {}, start {}, count {}) -> {} "
          "friend(s), handle {:08X}",
          user_index, starting_index, friends_to_return,
          lan_friends + b360_friends, e->handle());
      return X_E_SUCCESS;
    }
    case 0x00058019: {
      // XPresenceCreateEnumerator(user_index, peer_count, peers,
      // starting_index, peers_to_return, *buffer_size, *enum_handle),
      // marshalled like XFriendsCreateEnumerator (0x58020). The 360
      // dashboard's Social channel asks it for its friends' presence
      // (EnumeratePresence, luasocial.cpp:701): an XONLINE_PRESENCE (0xA4
      // bytes: XUID, state, session id, title id, user time, rich presence
      // length, wchar[64]) per peer. Basically360 (v3.00) answers for its own
      // friends list; anyone else is offline. Only this computer's list;
      // nothing goes to Xbox Live.
      if (!buffer_length) {
        return X_E_INVALIDARG;
      }
      auto args = memory_->TranslateVirtual<uint8_t*>(buffer_length);
      uint32_t arg_count = xe::load_and_swap<uint32_t>(args + 0x200);
      if (arg_count < 7) {
        XELOGW("XPresenceCreateEnumerator: {} marshalled arguments", arg_count);
        return X_E_INVALIDARG;
      }
      auto arg_address = [&](uint32_t i) {
        return uint32_t(xe::load_and_swap<uint64_t>(args + i * 16 + 8));
      };
      auto arg_value = [&](uint32_t i) {
        uint32_t address = arg_address(i);
        return address ? xe::load_and_swap<uint32_t>(
                             memory_->TranslateVirtual(address))
                       : 0u;
      };
      const uint32_t user_index = arg_value(0);
      const uint32_t peer_count = std::min(arg_value(1), 1000u);
      const uint32_t peers_ptr = arg_address(2);
      const uint32_t starting_index = arg_value(3);
      const uint32_t peers_to_return = std::max(arg_value(4), 1u);
      const uint32_t buffer_size_ptr = arg_address(5);
      const uint32_t handle_ptr = arg_address(6);
      constexpr uint32_t kPresenceSize = 0xA4;
      auto e = make_object<XStaticUntypedEnumerator>(
          kernel_state_, peers_to_return, kPresenceSize);
      auto result = e->Initialize(user_index, 0xFC, 0x5801A, 0x5801B, 0);
      if (XFAILED(result)) {
        return X_E_FAIL;
      }
      std::vector<b360::Friend> known;
      if (user_index == 0) {
        known = b360::Friends();
      }
      uint32_t returned = 0;
      for (uint32_t i = starting_index;
           peers_ptr && i < peer_count && returned < peers_to_return; ++i) {
        const uint64_t xuid = xe::load_and_swap<uint64_t>(
            memory_->TranslateVirtual(peers_ptr + i * 8));
        uint8_t* item = e->AppendItem();
        std::memset(item, 0, kPresenceSize);
        xe::store_and_swap<uint64_t>(item + 0x00, xuid);
        for (const auto& f : known) {
          if (f.xuid != xuid) {
            continue;
          }
          // Only the online / playing / away / busy bits: the request bits
          // are the friends list's own.
          xe::store_and_swap<uint32_t>(item + 0x08, f.state & 0x000F00FF);
          xe::store_and_swap<uint32_t>(item + 0x14, f.title_id);
          std::u16string presence = xe::to_utf16(f.presence);
          if (presence.size() > 63) {
            presence.resize(63);
          }
          xe::store_and_swap<uint32_t>(item + 0x20, uint32_t(presence.size()));
          for (size_t c = 0; c < presence.size(); ++c) {
            xe::store_and_swap<uint16_t>(item + 0x24 + c * 2,
                                         uint16_t(presence[c]));
          }
          break;
        }
        ++returned;
      }
      if (buffer_size_ptr) {
        xe::store_and_swap<uint32_t>(memory_->TranslateVirtual(buffer_size_ptr),
                                     kPresenceSize * peers_to_return);
      }
      if (handle_ptr) {
        xe::store_and_swap<uint32_t>(memory_->TranslateVirtual(handle_ptr),
                                     e->handle());
      }
      XELOGD(
          "XPresenceCreateEnumerator(user {}, {} peer(s), start {}, count {}) "
          "-> {}, handle {:08X}",
          user_index, peer_count, starting_index, peers_to_return, returned,
          e->handle());
      return X_E_SUCCESS;
    }
    case 0x0005801C: {
      // One XUID's online state: (xuid, *state, *session id), marshalled
      // like XFriendsCreateEnumerator (0x58020) (NXE's wrapper 0x921EA258
      // stores every entry with size 4). NXE 9199 (0x921EB360), Kinect
      // 13604, Blades 6770 and Metro all have it; NXE/Kinect's My Xbox gamer
      // card shows "Signed In" only when the profile's own XUID answers
      // ONLINE, else "Disconnected". Basically360 (b360_local_live): a
      // profile signed in here to the pretend Xbox LIVE is online; the
      // dashboard's friends (b360 bridge) as their list says; anyone else is
      // offline. Nothing goes to Xbox Live.
      if (!buffer_length) {
        return X_E_INVALIDARG;
      }
      auto args = memory_->TranslateVirtual<uint8_t*>(buffer_length);
      const uint32_t arg_count = xe::load_and_swap<uint32_t>(args + 0x200);
      if (arg_count < 2) {
        XELOGW("XLiveBase 5801C (XUID state): {} marshalled arguments",
               arg_count);
        return X_E_INVALIDARG;
      }
      auto arg_size = [&](uint32_t i) {
        return xe::load_and_swap<uint32_t>(args + i * 16);
      };
      auto arg_address = [&](uint32_t i) {
        return uint32_t(xe::load_and_swap<uint64_t>(args + i * 16 + 8));
      };
      const uint32_t xuid_ptr = arg_address(0);
      // (Each entry's size says 4 - the wrapper marks every argument so - but
      // the first points at the whole 8-byte XUID.)
      const uint64_t xuid =
          xuid_ptr
              ? xe::load_and_swap<uint64_t>(memory_->TranslateVirtual(xuid_ptr))
              : 0;
      uint32_t state = 0;
      if (xuid && (cvars::b360_local_live || cvars::xnet_online)) {
        for (uint32_t i = 0; i < 4; ++i) {
          auto user = kernel_state_->xam_state()->GetUserProfile(i);
          if (user && user->signin_state() == 2 &&
              (user->xuid() == xuid || user->GetOnlineXUID() == xuid)) {
            state = 0x1;  // XONLINE_FRIENDSTATE_FLAG_ONLINE
          }
        }
        if (!state) {
          for (const auto& f : b360::Friends()) {
            if (f.xuid == xuid) {
              state = f.state & 0x000F00FF;
            }
          }
        }
      }
      if (const uint32_t state_ptr = arg_address(1)) {
        xe::store_and_swap<uint32_t>(memory_->TranslateVirtual(state_ptr),
                                     state);
      }
      if (arg_count >= 3) {
        if (const uint32_t session_ptr = arg_address(2)) {
          std::memset(memory_->TranslateVirtual(session_ptr), 0,
                      std::min<uint32_t>(arg_size(2), 8));
        }
      }
      XELOGD("XLiveBase 5801C: state of {:016X} -> {:08X}", xuid, state);
      return X_E_SUCCESS;
    }
    case 0x00058023: {
      XELOGD(
          "CXLiveMessaging::XMessageGameInviteGetAcceptedInfo({:08X}, {:08X}) "
          "unimplemented",
          buffer_ptr, buffer_length);
      return X_E_FAIL;
    }
    case 0x00058037: {
      XELOGD("XPresenceInitialize({:08X}, {:08X})", buffer_ptr, buffer_length);
      return X_E_SUCCESS;
    }
    case 0x00058046: {
      // Required to be successful for 4D530910 to detect signed-in profile
      // Doesn't seem to set anything in the given buffer, probably only takes
      // input
      XELOGD("XLiveBaseUnk58046({:08X}, {:08X}) unimplemented", buffer_ptr,
             buffer_length);
      return X_E_SUCCESS;
    }
  }
  // Basically360: the console's Messages, from the dashboard's own inbox.
  if (auto result = b360msg::Call(message, buffer_ptr, buffer_length)) {
    return *result;
  }
  if (b360::AnswerAvatarCheck(message, buffer_ptr, buffer_length)) {
    return X_E_SUCCESS;
  }
  // Basically360: the Blades dashboards' own Xbox LIVE client asks for title
  // storage files (livepack.xex, mediasite.xzp) through packed calls.
  if (auto result =
          b360storage::HandleRequest(message, buffer_ptr, buffer_length)) {
    return *result;
  }
  XELOGE(
      "Unimplemented XLIVEBASE message app={:08X}, msg={:08X}, arg1={:08X}, "
      "arg2={:08X}",
      app_id(), message, buffer_ptr, buffer_length);
  LogMarshalledArguments(message, buffer_ptr, buffer_length);
  return X_E_FAIL;
}

// Basically360: what an unknown message was given, for working out what it
// is. The XDK's wrappers marshal their arguments into a block of 16-byte
// entries {be u32 size, u32, be u64 address} with the count at +0x200: an
// in-process call passes the block as its second argument, an I/O request
// (0x28 bytes) holds it in its first word.
void XLiveBaseApp::LogMarshalledArguments(uint32_t message, uint32_t buffer_ptr,
                                          uint32_t buffer_length) {
  auto valid = [](uint32_t address) {
    return address >= 0x00010000 && address < 0xFFFF0000;
  };
  uint32_t block = 0;
  if (valid(buffer_length)) {
    block = buffer_length;
  } else if (buffer_length == 0x28 && valid(buffer_ptr)) {
    block = xe::load_and_swap<uint32_t>(memory_->TranslateVirtual(buffer_ptr));
  }
  XELOGI("  XLIVEBASE {:08X} block {:08X}", message, block);
  if (!valid(block)) {
    return;
  }
  auto args = memory_->TranslateVirtual<uint8_t*>(block);
  const uint32_t count = xe::load_and_swap<uint32_t>(args + 0x200);
  if (count > 32) {
    // Not a block of entries (an I/O request's own serialized form): its
    // first 0x200 bytes as they are.
    std::string hex;
    std::string text;
    for (uint32_t b = 0; b < 0x200; ++b) {
      hex += fmt::format("{:02X}", args[b]);
      text += (args[b] >= 0x20 && args[b] < 0x7F) ? char(args[b]) : '.';
      if ((b & 0x3F) == 0x3F) {
        XELOGI("  XLIVEBASE {:08X} +{:03X}: {} |{}|", message, b & ~0x3Fu, hex,
               text);
        hex.clear();
        text.clear();
      }
    }
    return;
  }
  for (uint32_t i = 0; i < count; ++i) {
    const uint32_t size = xe::load_and_swap<uint32_t>(args + i * 16);
    const uint32_t address =
        uint32_t(xe::load_and_swap<uint64_t>(args + i * 16 + 8));
    std::string hex;
    std::string text;
    if (valid(address)) {
      auto p = memory_->TranslateVirtual<uint8_t*>(address);
      for (uint32_t b = 0; b < std::min<uint32_t>(size, 64); ++b) {
        hex += fmt::format("{:02X}", p[b]);
        text += (p[b] >= 0x20 && p[b] < 0x7F) ? char(p[b]) : '.';
      }
    }
    XELOGI("  XLIVEBASE {:08X} arg {}: {} bytes at {:08X}: {} |{}|", message, i,
           size, address, hex, text);
  }
}

}  // namespace apps
}  // namespace xam
}  // namespace kernel
}  // namespace xe

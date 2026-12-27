/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include <algorithm>
#include <map>
#include <optional>
#include <thread>

#include "xenia/base/clock.h"
#include "xenia/base/cvar.h"
#include "xenia/base/logging.h"
#include "xenia/base/string_util.h"
#include "xenia/base/utf8.h"
#include "xenia/config.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/title_id_utils.h"
#include "xenia/kernel/user_module.h"
#include "xenia/kernel/util/shim_utils.h"
#include "xenia/kernel/xam/b360_avatar_editor.h"
#include "xenia/kernel/xam/b360_avatar_store.h"
#include "xenia/kernel/xam/b360_bridge.h"
#include "xenia/kernel/xam/b360_dash_switch.h"
#include "xenia/kernel/xam/b360_disc_tray.h"
#include "xenia/kernel/xam/b360_game_store.h"
#include "xenia/kernel/xam/b360_live_web.h"
#include "xenia/kernel/xam/b360_online.h"
#include "xenia/kernel/xam/b360_relaunch.h"
#include "xenia/kernel/xam/b360_title_update.h"
#include "xenia/kernel/xam/b360_xamres.h"
#include "xenia/kernel/xam/xam.h"
#include "xenia/kernel/xam/xam_module.h"
#include "xenia/kernel/xam/xam_private.h"
#include "xenia/kernel/xboxkrnl/xboxkrnl_error.h"
#include "xenia/kernel/xboxkrnl/xboxkrnl_memory.h"
#include "xenia/kernel/xboxkrnl/xboxkrnl_modules.h"
#include "xenia/kernel/xboxkrnl/xboxkrnl_threading.h"
#include "xenia/kernel/xconfig.h"
#include "xenia/kernel/xenumerator.h"
#include "xenia/kernel/xthread.h"
#include "xenia/ui/imgui_dialog.h"
#include "xenia/ui/imgui_drawer.h"
#include "xenia/ui/window.h"
#include "xenia/ui/windowed_app_context.h"
#include "xenia/xbox.h"

#include "third_party/fmt/include/fmt/format.h"
#include "third_party/fmt/include/fmt/xchar.h"

DEFINE_int32(avpack, 8,
             "Video modes\n"
             " 0 = PAL-60 Component (SD)\n"
             " 1 = Unused\n"
             " 2 = PAL-60 SCART\n"
             " 3 = 480p Component (HD)\n"
             " 4 = HDMI+A\n"
             " 5 = PAL-60 Composite/S-Video\n"
             " 6 = VGA\n"
             " 7 = TV PAL-60\n"
             " 8 = HDMI (default)",
             "Video");
DEFINE_bool(
    b360_legacy_shrdres, true,
    "Basically360: old dashboards' legacy shared resources (button "
    "sounds) come from the shrdres.xzp beside their dash.xex when there "
    "is one, not from the running console xam's newer copy.",
    "Kernel");

DEFINE_bool(staging_mode, 0,
            "Enables preview mode in dashboards to render debug information.",
            "Kernel");

DECLARE_bool(xnet_online);
DECLARE_bool(b360_local_live);
DECLARE_string(b360_return_to);
DECLARE_bool(b360_dash_resident);
DECLARE_bool(headless);

namespace xe {
namespace kernel {
namespace xam {

// https://github.com/tpn/winsdk-10/blob/master/Include/10.0.14393.0/km/wdm.h#L15539
typedef enum _MODE { KernelMode, UserMode, MaximumMode } MODE;

dword_result_t XamFeatureEnabled_entry(qword_t feature_bit) {
  const std::bitset<36> feature(0x40ffffffff);
  if (feature.test(feature_bit)) {
    return 1;
  }
  return 0;
}
DECLARE_XAM_EXPORT1(XamFeatureEnabled, kNone, kImplemented);

dword_result_t XamGetStagingMode_entry() { return cvars::staging_mode; }
DECLARE_XAM_EXPORT1(XamGetStagingMode, kNone, kStub);

// Empty stub schema binary.
uint8_t schema_bin[] = {
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x2C, 0x00, 0x00, 0x00, 0x2C, 0x00, 0x00,
    0x00, 0x2C, 0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x2C, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x2C, 0x00, 0x00, 0x00, 0x00, 0x00, 0x18,
};

// Basically360: xam 17559's own online schema - the table of Xbox Live
// requests (message ids, their fields) the 360 dashboard looks its requests
// up in before making them (its friends list: 0x206). XamGetOnlineSchema
// (0x816E2030) returns 0x81A903E0, a {schema, size} pair in xam's data; the
// schema is copied from the user's xam.xex when it's there and is that build's
// (the stub's empty one otherwise: the dashboard's friends list, for one,
// fails before asking for anything without it).
static bool RealOnlineSchema(std::vector<uint8_t>* schema) {
  std::vector<uint8_t> pair;
  if (!b360::XamImageBytes(0x81A903E0, 8, &pair)) {
    return false;
  }
  const uint32_t address = xe::load_and_swap<uint32_t>(pair.data());
  const uint32_t size = xe::load_and_swap<uint32_t>(pair.data() + 4);
  if (size < 0x10 || size > 0x40000 ||
      !b360::XamImageBytes(address, size, schema)) {
    return false;
  }
  // Its header repeats its size (0x0C, 0x10).
  return xe::load_and_swap<uint32_t>(schema->data() + 0x0C) == size;
}

dword_result_t XamGetOnlineSchema_entry() {
  static uint32_t schema_guest = 0;

  if (!schema_guest) {
    std::vector<uint8_t> real;
    // (The dashboard's for now: games keep the empty one they've run with.)
    const bool have_real =
        kernel_state()->title_id() == kDashboardID && RealOnlineSchema(&real);
    const uint8_t* data = have_real ? real.data() : schema_bin;
    const uint32_t size =
        have_real ? uint32_t(real.size()) : uint32_t(sizeof(schema_bin));
    schema_guest = kernel_state()->memory()->SystemHeapAlloc(8 + size);
    auto schema = kernel_state()->memory()->TranslateVirtual(schema_guest);
    std::memcpy(schema + 8, data, size);
    xe::store_and_swap<uint32_t>(schema + 0, schema_guest + 8);
    xe::store_and_swap<uint32_t>(schema + 4, size);
    XELOGI("XamGetOnlineSchema: {} ({} bytes)",
           have_real ? "xam.xex's own" : "an empty one", size);
  }

  // return pointer to the schema ptr/schema size struct
  return schema_guest;
}
DECLARE_XAM_EXPORT1(XamGetOnlineSchema, kNone, kImplemented);

// Basically360 (b360_local_live): the Xbox LIVE settings ("LiveHive") the
// dashboard asks for, answered here - nothing goes to Microsoft. Seen asked by
// 17502's dashboard (9 Dec). Not answered (as before): the Epix ones (where
// its online pages' manifest is) and anything else.
std::optional<std::string> B360LiveHive(const std::string& name) {
  if (!cvars::b360_local_live) {
    return std::nullopt;
  }
  // The Avatar Editor's Avatar Store has its own pages, whatever the
  // dashboard's are.
  if (auto v = b360store::HiveValue(name)) {
    return v;
  }
  // The pretend web host's livehive.txt first (the dashboard only).
  if (auto v = b360web::HiveOverride(name)) {
    return v;
  }
  static const std::map<std::string, std::string> values = {
      {"TFAEnabled", "false"},                    // no two-factor sign-in
      {"NielsenSoundEnabled", "false"},           // no Nielsen audio tracking
      {"DisplayCurrencyBalanceOnDash", "false"},  // no account balance
      {"IncludeBeaconsOpps", "0"},                // its Lua checks == "1"
      {"SearchUnavailableLocales", ""},           // search everywhere
      // "<root>/t.<title id>/..." box art: the pretend web host.
      {"GameImageAssetUriRoot", "http://b360.live/global"},
      // The search app's media searches (Entertainment Discovery Services,
      // EDS): the pretend web host's eds folder.
      {"SearchDataURL", "http://b360.live/eds/media"},
      {"SearchDataAnonymousURL", "http://b360.live/eds/media"},
      {"EDSUriRoot", "http://b360.live/eds"},
      {"EDSAnonymousUriRoot", "http://b360.live/eds"},
      {"VoiceSearchBetaLocales", ""},
      // Its Bing word suggestions as you type: names from the same items.
      {"SearchAutosuggestURL", "http://b360.live/eds/media/en-US/qsonhs.aspx"},
      // The list service (Metro's My Pins, list QUEUE/XBLQueue): kept on the
      // PC in b360\Lists beside xenia_canary.exe.
      {"ListServiceUriRoot", "http://b360.live/lists"},
  };
  auto it = values.find(name);
  if (it != values.end()) {
    return it->second;
  }
  // NXE / Kinect / Metro V1: where their online home page (homepage.xml,
  // dashhome.xml) is. With no answer they show "Some Xbox LIVE content is
  // temporarily unavailable" (8b010002) at every start. The pretend web host
  // answers with the dashboard's own built-in page unless the folder has one
  // (NXE/Kinect: <web root>\nxe-epix\<locale>, Metro V1: metro-v1-epix).
  if (name == "EpixUriRoot" || name == "EpixManifestUriPath") {
    if (const char* path = b360web::DashEpixManifestPath()) {
      return std::string(name == "EpixUriRoot" ? "http://b360.live" : path);
    }
  }
  return std::nullopt;
}

dword_result_t XamQueryLiveHiveA_entry(
    lpstring_t feature_name, lpstring_t value_ptr, dword_t value_buffer_size,
    pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  // See Netplay, create shared function for both XamQueryLiveHiveA and
  // XamGetLiveHiveValueA
  X_RESULT extended_error = 0x80151802;  // X_ONLINE_E_LOGON_NOT_LOGGED_ON
  if (!feature_name || !value_ptr || !value_buffer_size) {
    extended_error = X_E_INVALIDARG;
  } else if (auto v = B360LiveHive(feature_name.value());
             v && !cvars::xnet_online) {
    string_util::copy_truncating(static_cast<char*>(value_ptr), *v,
                                 value_buffer_size);
    extended_error = X_E_SUCCESS;
    XELOGI("XamQueryLiveHiveA({}) -> \"{}\" (Basically360)",
           feature_name.value(), *v);
  } else if (cvars::xnet_online) {
    // Basically360: a Live service's base URL ("LiveServiceUrl.<service>").
    // Minecraft: Xbox 360 Edition signed in to Live stops with "Failed to
    // aquire services base url from endpoint titlestorage" without one. No
    // Live services exist here, so it's an address that refuses connections
    // (the title's requests then fail as when Live is down).
    std::string name = feature_name.value();
    const std::string prefix = "LiveServiceUrl.";
    if (auto v = B360LiveHive(name)) {
      string_util::copy_truncating(static_cast<char*>(value_ptr), *v,
                                   value_buffer_size);
      extended_error = X_E_SUCCESS;
    }
    if (name.compare(0, prefix.size(), prefix) == 0) {
      std::string url = "http://127.0.0.1:1/" + name.substr(prefix.size());
      string_util::copy_truncating(static_cast<char*>(value_ptr), url,
                                   value_buffer_size);
      extended_error = X_E_SUCCESS;
    }
    XELOGI("XamQueryLiveHiveA({}) -> {}", name,
           extended_error == X_E_SUCCESS ? "answered" : "not found");
  }

  if (overlapped_ptr) {
    kernel_state()->CompleteOverlappedImmediateEx(
        overlapped_ptr, X_STATUS_SUCCESS, extended_error, 0);
    return X_E_PENDING;
  } else {
    return extended_error;
  }
}
DECLARE_XAM_EXPORT1(XamQueryLiveHiveA, kMisc, kStub);

dword_result_t XamGetLiveHiveValueA_entry(
    lpstring_t feature_name, lpstring_t value_ptr, dword_t value_buffer_size,
    int_t unk, pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  // See Netplay
  X_RESULT result = 0x80151802;  // X_ONLINE_E_LOGON_NOT_LOGGED_ON
  if (!feature_name || !value_ptr || !value_buffer_size) {
    result = X_E_INVALIDARG;
  }

  auto thread = kernel::XThread::GetCurrentThread();
  auto ctx = thread->thread_state()->context();
  auto type = xboxkrnl::xeKeGetCurrentProcessType(ctx);
  // Basically360: the old dashboards (NXE 9199) ask from their own (title)
  // process, not a system one, so with b360_local_live any dashboard asking
  // is answered.
  // (The console's Avatar Editor as well.)
  const uint32_t title_id = kernel_state()->emulator()->title_id();
  if (unk == -1 && (title_id == kDashboardID || title_id == kAvatarEditorID) &&
      (type == 2 || cvars::b360_local_live)) {
    return XamQueryLiveHiveA_entry(feature_name, value_ptr, value_buffer_size,
                                   overlapped_ptr);
  }

  if (overlapped_ptr) {
    kernel_state()->CompleteOverlappedImmediate(overlapped_ptr, result);
    return X_ERROR_IO_PENDING;
  } else {
    return result;
  }
}
DECLARE_XAM_EXPORT1(XamGetLiveHiveValueA, kMisc, kStub);

dword_result_t XamQueryLiveHiveW_entry(
    lpu16string_t feature_name, lpu16string_t value_ptr,
    dword_t value_buffer_size, pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  // See Netplay, create shared function for both XamQueryLiveHiveW and
  // XamGetLiveHiveValueW
  X_RESULT extended_error = 0x80151802;  // X_ONLINE_E_LOGON_NOT_LOGGED_ON
  if (!feature_name || !value_ptr || !value_buffer_size) {
    extended_error = X_E_INVALIDARG;
  } else {
    const std::string name = xe::to_utf8(feature_name.value());
    if (auto v = B360LiveHive(name)) {
      const std::u16string w = xe::to_utf16(*v);
      const uint32_t count =
          std::min<uint32_t>(uint32_t(w.size()), value_buffer_size - 1);
      auto out = reinterpret_cast<xe::be<uint16_t>*>(
          static_cast<char16_t*>(value_ptr));
      for (uint32_t i = 0; i < count; ++i) {
        out[i] = uint16_t(w[i]);
      }
      out[count] = 0;
      extended_error = X_E_SUCCESS;
    }
    XELOGI("XamQueryLiveHiveW({}) -> {}", name,
           extended_error == X_E_SUCCESS ? "answered" : "not found");
  }

  if (overlapped_ptr) {
    kernel_state()->CompleteOverlappedImmediateEx(
        overlapped_ptr, X_STATUS_SUCCESS, extended_error, 0);
    return X_E_PENDING;
  } else {
    return extended_error;
  }
}
DECLARE_XAM_EXPORT1(XamQueryLiveHiveW, kMisc, kStub);

dword_result_t XamGetLiveHiveValueW_entry(
    lpu16string_t feature_name, lpu16string_t value_ptr,
    dword_t value_buffer_size, int_t unk,
    pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  // See Netplay
  X_RESULT result = 0x80151802;  // X_ONLINE_E_LOGON_NOT_LOGGED_ON
  if (!feature_name || !value_ptr || !value_buffer_size) {
    result = X_E_INVALIDARG;
  }

  auto thread = kernel::XThread::GetCurrentThread();
  auto ctx = thread->thread_state()->context();
  auto type = xboxkrnl::xeKeGetCurrentProcessType(ctx);
  // Basically360: the old dashboards (NXE 9199) ask from their own (title)
  // process, not a system one, so with b360_local_live any dashboard asking
  // is answered.
  // (The console's Avatar Editor as well.)
  const uint32_t title_id = kernel_state()->emulator()->title_id();
  if (unk == -1 && (title_id == kDashboardID || title_id == kAvatarEditorID) &&
      (type == 2 || cvars::b360_local_live)) {
    return XamQueryLiveHiveW_entry(feature_name, value_ptr, value_buffer_size,
                                   overlapped_ptr);
  }

  if (overlapped_ptr) {
    kernel_state()->CompleteOverlappedImmediate(overlapped_ptr, result);
    return X_ERROR_IO_PENDING;
  } else {
    return result;
  }
}
DECLARE_XAM_EXPORT1(XamGetLiveHiveValueW, kMisc, kStub);

dword_result_t keXamBuildResourceLocator(uint64_t module,
                                         const std::u16string& container,
                                         const std::u16string& resource,
                                         lpvoid_t buffer_ptr,
                                         uint32_t buffer_count) {
  std::u16string path;
  if (!module) {
    path = fmt::format(u"file://media:/{}.xzp#{}", container, resource);
    XELOGD(
        "XamBuildResourceLocator({0}) returning locator to local file {0}.xzp",
        xe::to_utf8(container));
  } else {
    path = fmt::format(u"section://{:X},{}#{}", (uint32_t)module, container,
                       resource);
  }
  const uint32_t char_count = buffer_count / sizeof(char16_t);
  xe::string_util::copy_and_swap_truncating(buffer_ptr.as<char16_t*>(), path,
                                            char_count);
  return 0;
}

dword_result_t XamBuildResourceLocator_entry(qword_t module,
                                             lpu16string_t container,
                                             lpu16string_t resource,
                                             lpvoid_t buffer_ptr,
                                             dword_t buffer_count) {
  return keXamBuildResourceLocator(module, container.value(), resource.value(),
                                   buffer_ptr, buffer_count);
}
DECLARE_XAM_EXPORT1(XamBuildResourceLocator, kNone, kImplemented);

dword_result_t XamBuildGamercardResourceLocator_entry(lpu16string_t filename,
                                                      lpvoid_t buffer_ptr,
                                                      dword_t buffer_count) {
  // On an actual xbox these funcs would return a locator to xam.xex resources,
  // but for Xenia we can return a locator to the resources as local files. (big
  // thanks to MS for letting XamBuildResourceLocator return local file
  // locators!)

  // If you're running an app that'll need them, make sure to extract xam.xex
  // resources with xextool ("xextool -d . xam.xex") and add a .xzp extension.
  const auto xam_module = kernel_state()->GetModule("xam", true);

  return keXamBuildResourceLocator(xam_module ? xam_module->hmodule_ptr() : 0,
                                   u"gamercrd", filename.value(), buffer_ptr,
                                   buffer_count);
}
DECLARE_XAM_EXPORT1(XamBuildGamercardResourceLocator, kNone, kImplemented);

dword_result_t XamBuildSharedSystemResourceLocator_entry(lpu16string_t filename,
                                                         lpvoid_t buffer_ptr,
                                                         dword_t buffer_count) {
  const auto xam_module = kernel_state()->GetModule("xam", true);

  // see notes inside XamBuildGamercardResourceLocator above
  return keXamBuildResourceLocator(xam_module ? xam_module->hmodule_ptr() : 0,
                                   u"shrdres", filename.value(), buffer_ptr,
                                   buffer_count);
}
DECLARE_XAM_EXPORT1(XamBuildSharedSystemResourceLocator, kNone, kImplemented);

dword_result_t XamBuildLegacySystemResourceLocator_entry(lpu16string_t filename,
                                                         lpvoid_t buffer_ptr,
                                                         dword_t buffer_count) {
  // Basically360: the old dashboards (Blades, NXE) ask for "legacy" shared
  // resources - the button sounds btn_Focus/btn_Select/btn_Back.xma and a few
  // pictures - and get them from the running xam's "shrdres" section. Under a
  // newer console xam (17559) that section's sounds are newer cuts: its
  // btn_Focus.xma is one XMA packet (2 KB, 44.1 kHz mono), and in Blades 6770
  // moving through a list played no sound at all with it. Each
  // dashboard update ships its own shrdres.xzp beside dash.xex (the same
  // package its own xam carried), so serve that one when it is there.
  if (cvars::b360_legacy_shrdres && filename) {
    auto file_system = kernel_state()->file_system();
    if (file_system && file_system->ResolvePath("game:\\shrdres.xzp")) {
      const std::u16string path =
          u"file://game:/shrdres.xzp#" + filename.value();
      const uint32_t char_count = buffer_count / sizeof(char16_t);
      xe::string_util::copy_and_swap_truncating(buffer_ptr.as<char16_t*>(),
                                                path, char_count);
      static bool logged = false;
      if (!logged) {
        logged = true;
        XELOGI(
            "Basically360: legacy shared resources come from the dashboard's "
            "own shrdres.xzp ({})",
            xe::to_utf8(path));
      }
      return 0;
    }
  }
  return XamBuildSharedSystemResourceLocator_entry(filename, buffer_ptr,
                                                   buffer_count);
}
DECLARE_XAM_EXPORT1(XamBuildLegacySystemResourceLocator, kNone, kImplemented);

dword_result_t XamBuildXamResourceLocator_entry(lpu16string_t filename,
                                                lpvoid_t buffer_ptr,
                                                dword_t buffer_count) {
  // xam's own resources: from the system's xam.xex when one is loaded beside a
  // dashboard (its "xam" section), else a local xam.xzp.
  const auto xam_module = kernel_state()->GetModule("xam", true);
  return keXamBuildResourceLocator(xam_module ? xam_module->hmodule_ptr() : 0,
                                   u"xam", filename.value(), buffer_ptr,
                                   buffer_count);
}
DECLARE_XAM_EXPORT1(XamBuildXamResourceLocator, kNone, kImplemented);

dword_result_t XamGetCachedTitleName_entry(dword_t title_id,
                                           dword_t title_name_address,
                                           lpdword_t title_name_length_ptr) {
  char16_t* title_name_ptr =
      kernel_state()->memory()->TranslateVirtual<char16_t*>(title_name_address);

  if (!title_id) {
    *title_name_ptr = 0;
    *title_name_length_ptr = 1;

    return X_ERROR_INVALID_PARAMETER;
  }

  if (title_id != kernel_state()->title_id()) {
    if (const auto profile = kernel_state()->xam_state()->GetUserProfile(0u);
        profile) {
      const auto title =
          kernel_state()->xam_state()->user_tracker()->GetUserTitleInfo(
              profile->xuid(), title_id);
      if (title) {
        xe::string_util::copy_and_swap_truncating(
            title_name_ptr, title->title_name, title->title_name.size() + 1);
        *title_name_length_ptr = title->title_name.size() + 1;
        return X_ERROR_SUCCESS;
      }
    }
  }

  std::u16string title_name = xe::to_utf16(
      kernel_state()->emulator()->game_info_database()->GetTitleName());

  xe::string_util::copy_and_swap_truncating(title_name_ptr, title_name,
                                            title_name.size() + 1);

  *title_name_length_ptr = title_name.size() + 1;

  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamGetCachedTitleName, kNone, kImplemented);

// Basically360: the console's own xam and its system apps (the Guide's friends
// and messages, the gamer card's games). length_ptr holds the room there is,
// then what the name takes, with its end. Where xam has no name yet it answers
// ERROR_IO_PENDING and asks Xbox LIVE; here a name is known or it isn't, and
// then it's one space, as xam has it for a console that isn't on Xbox LIVE.
dword_result_t XamGetCachedTitleNameEx_entry(dword_t title_id,
                                             dword_t title_name_address,
                                             lpdword_t title_name_length_ptr,
                                             dword_t flags) {
  if (!title_name_address || !title_name_length_ptr) {
    return X_ERROR_INVALID_PARAMETER;
  }
  auto out = kernel_memory()->TranslateVirtual<char16_t*>(title_name_address);
  if (!title_id) {
    *out = 0;
    *title_name_length_ptr = 1;
    return X_ERROR_INVALID_PARAMETER;
  }
  const size_t room = *title_name_length_ptr;
  if (!room) {
    return X_ERROR_INSUFFICIENT_BUFFER;
  }
  std::u16string name;
  if (title_id == kDashboardID) {
    name = u"Xbox 360 Dashboard";
  } else if (title_id == kernel_state()->title_id()) {
    name = xe::to_utf16(
        kernel_state()->emulator()->game_info_database()->GetTitleName());
  } else if (const auto profile =
                 kernel_state()->xam_state()->GetUserProfile(0u)) {
    if (const auto title =
            kernel_state()->xam_state()->user_tracker()->GetUserTitleInfo(
                profile->xuid(), title_id)) {
      name = title->title_name;
    }
  }
  if (name.empty()) {
    name = xe::to_utf16(b360::FriendGameName(title_id));
  }
  if (name.size() >= room) {
    // Xbox LIVE's names are made to fit (22 letters); these end at a word.
    const size_t space = name.rfind(u' ', room - 1);
    name.resize(space != std::u16string::npos && space ? space : room - 1);
    while (name.size() > 1 && std::u16string_view(u" :-,").find(name.back()) !=
                                  std::u16string_view::npos) {
      name.pop_back();
    }
  }
  if (name.empty()) {
    name = u" ";
  }
  xe::string_util::copy_and_swap_truncating(out, name, room);
  *title_name_length_ptr = uint32_t(std::min(name.size() + 1, room));
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamGetCachedTitleNameEx, kNone, kImplemented);

dword_result_t XamReadString_entry(dword_t title_id, qword_t id,
                                   dword_t user_index, dword_t string_out_ptr,
                                   lpdword_t string_size_ptr,
                                   pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  if (!string_out_ptr || id == 0xFFFF) {
    return X_E_INVALIDARG;
  }

  if (!string_size_ptr) {
    return X_E_INSUFFICIENT_BUFFER;
  }

  auto run = [=](uint32_t& extended_error, uint32_t& length) -> X_RESULT {
    X_STATUS result = X_ERROR_SUCCESS;

    // 584111F7 reads leaderboard strings
    const std::u16string localized_string = xe::to_utf16(
        kernel_state()->emulator()->game_info_database()->GetLocalizedString(
            static_cast<uint32_t>(id)));

    const size_t str_buffer_size = *string_size_ptr;

    char16_t* str_buffer =
        kernel_memory()->TranslateVirtual<char16_t*>(string_out_ptr);

    xe::string_util::copy_and_swap_truncating(str_buffer, localized_string,
                                              str_buffer_size);

    extended_error = X_HRESULT_FROM_WIN32(result);
    length = 0;

    return result;
  };

  if (!overlapped_ptr) {
    uint32_t extended_error, length = 0;
    return run(extended_error, length);
  }

  kernel_state()->CompleteOverlappedDeferredEx(run, overlapped_ptr);
  return X_ERROR_IO_PENDING;
}
DECLARE_XAM_EXPORT1(XamReadString, kNone, kImplemented);

dword_result_t XamXStudioRequest_entry(dword_t unk1, lpdword_t unk2) {
  // uses xstudio.xex function with an ordinal of 1
  return X_E_FAIL;
}
DECLARE_XAM_EXPORT1(XamXStudioRequest, kNone, kStub);

dword_result_t XamGetSystemVersion_entry() {
  // eh, just picking one. If we go too low we may break new games, but
  // this value seems to be used for conditionally loading symbols and if
  // we pretend to be old we have less to worry with implementing.
  // 0x200A3200
  // 0x20096B00
  return 0;
}
DECLARE_XAM_EXPORT1(XamGetSystemVersion, kNone, kStub);

void XCustomRegisterDynamicActions_entry() {
  // ???
}
DECLARE_XAM_EXPORT1(XCustomRegisterDynamicActions, kNone, kStub);

dword_result_t XGetAVPack_entry() {
  // Value from
  // https://github.com/Free60Project/libxenon/blob/920146f/libxenon/drivers/xenos/xenos_videomodes.h
  // DWORD
  // Not sure what the values are for this, but 6 is VGA.
  // Other likely values are 3/4/8 for HDMI or something.
  // Games seem to use this as a PAL check - if the result is not 3/4/6/8
  // they explode with errors if not in PAL mode.
  return (cvars::avpack);
}
DECLARE_XAM_EXPORT1(XGetAVPack, kNone, kStub);

dword_result_t XamGetCurrentTitleId_entry() {
  return kernel_state()->emulator()->title_id();
}
DECLARE_XAM_EXPORT1(XamGetCurrentTitleId, kNone, kImplemented);

dword_result_t XamIsCurrentTitleDash_entry(const ppc_context_t& ctx) {
  return ctx->kernel_state->title_id() == kDashboardID;
}
DECLARE_XAM_EXPORT1(XamIsCurrentTitleDash, kNone, kImplemented);

dword_result_t XamSetDashContext_entry(dword_t value,
                                       const ppc_context_t& ctx) {
  // checks XexCheckExecutablePrivilege(8) but we don't care
  if (value != ctx->kernel_state->dash_context_) {
    ctx->kernel_state->dash_context_ = value;
    kernel_state()->BroadcastNotification(
        kXNotificationSystemDashContextChanged, 0);
  }
  return 0;
}
DECLARE_XAM_EXPORT1(XamSetDashContext, kNone, kImplemented);

dword_result_t XamGetDashContext_entry(const ppc_context_t& ctx) {
  return ctx->kernel_state->dash_context_;
}
DECLARE_XAM_EXPORT1(XamGetDashContext, kNone, kImplemented);

dword_result_t XamGetExecutionId_entry(lpdword_t info_ptr) {
  auto module = kernel_state()->GetExecutableModule();
  assert_not_null(module);

  uint32_t guest_hdr_ptr;
  X_STATUS result =
      module->GetOptHeader(XEX_HEADER_EXECUTION_INFO, &guest_hdr_ptr);

  if (XFAILED(result)) {
    return result;
  }

  *info_ptr = guest_hdr_ptr;
  return X_STATUS_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamGetExecutionId, kNone, kImplemented);

void XamLoaderRegisterLaunchRequestCallback_entry(dword_t callback) {
  auto xam = kernel_state()->GetKernelModule<XamModule>("xam.xex");
  if (xam) {
    xam->SetLaunchCallback(callback);
  }
}
DECLARE_XAM_EXPORT1(XamLoaderRegisterLaunchRequestCallback, kNone,
                    kImplemented);

dword_result_t XamLoaderSetLaunchData_entry(lpvoid_t data, dword_t size) {
  auto xam = kernel_state()->GetKernelModule<XamModule>("xam.xex");
  auto& loader_data = xam->loader_data();
  const uint32_t copy_size = std::min(size.value(), MAX_LAUNCH_DATA_SIZE);
  loader_data.launch_data.resize(copy_size);
  std::memcpy(loader_data.launch_data.data(), data, copy_size);
  return 0;
}
DECLARE_XAM_EXPORT1(XamLoaderSetLaunchData, kNone, kSketchy);

dword_result_t XamLoaderGetLaunchDataSize_entry(lpdword_t size_ptr) {
  if (!size_ptr) {
    return X_ERROR_INVALID_PARAMETER;
  }

  auto xam = kernel_state()->GetKernelModule<XamModule>("xam.xex");
  auto& loader_data = xam->loader_data();
  if (loader_data.launch_data.empty()) {
    *size_ptr = 0;
    return X_ERROR_NOT_FOUND;
  }

  *size_ptr = uint32_t(xam->loader_data().launch_data.size());
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamLoaderGetLaunchDataSize, kNone, kSketchy);

dword_result_t XamLoaderGetLaunchData_entry(lpvoid_t buffer_ptr,
                                            dword_t buffer_size) {
  auto xam = kernel_state()->GetKernelModule<XamModule>("xam.xex");
  auto& loader_data = xam->loader_data();
  if (loader_data.launch_data.empty()) {
    return X_ERROR_NOT_FOUND;
  }

  uint32_t copy_size =
      std::min(uint32_t(loader_data.launch_data.size()), uint32_t(buffer_size));
  std::memcpy(buffer_ptr, loader_data.launch_data.data(), copy_size);
  std::string dump;
  for (uint32_t i = 0; i < std::min<uint32_t>(copy_size, 96); ++i) {
    dump += fmt::format("{:02X}", loader_data.launch_data[i]);
  }
  XELOGI("XamLoaderGetLaunchData: {} bytes: {}", copy_size, dump);
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamLoaderGetLaunchData, kNone, kSketchy);

// Basically360: the game asked to go back to the dashboard. Xenia closes at
// once (settings saved, log flushed) instead of showing "Game requested exit to
// dashboard." first; whatever started Xenia (the Basically360 dashboard) is
// what the player goes back to. Does not return.
[[noreturn]] static void ExitToDashboard() {
  // The Avatar Editor, opened from a dashboard: back to it, faded over.
  b360::LeaveAvatarEditor(false);
  // Started beside the 360's own dashboard, which is waiting (resident): just
  // close - it comes back by itself.
  if (cvars::b360_return_to == "resident") {
    XELOGI("Game requested exit to dashboard: back to the waiting dashboard");
    config::SaveConfig();
    xe::FlushLog();
    std::quick_exit(0);
  }
  // Started from the 360's own dashboard (dash.xex): back to it.
  if (!cvars::b360_return_to.empty()) {
    XELOGI("Game requested exit to dashboard: back to {}",
           cvars::b360_return_to);
    b360::RelaunchXenia(cvars::b360_return_to, "");
  }
  XELOGI("Game requested exit to dashboard: closing Xenia");
  config::SaveConfig();
  xe::FlushLog();
  std::quick_exit(0);
}

static void LaunchTitlePath(const std::string& raw_path, uint32_t flags) {
  auto xam = kernel_state()->GetKernelModule<XamModule>("xam.xex");

  auto& loader_data = xam->loader_data();
  loader_data.launch_flags = flags;

  std::string title;
  std::string message;

  // Translate the launch path to a full path.
  if (!raw_path.empty()) {
    loader_data.launch_path = raw_path;
    // Basically360: the dashboard's "Play Game" - the game in the disc tray
    // (--b360_disc) starts from its package, image or folder.
    std::string disc_host, disc_inside;
    if (b360::DiscLaunchTarget(loader_data.launch_path, &disc_host,
                               &disc_inside)) {
      loader_data.host_path = disc_host;
      loader_data.launch_path = disc_inside;
      XELOGI("Basically360: starting the disc in the tray: {} ({})", disc_host,
             disc_inside);
    }
    xam->SaveLoaderData();
    // Basically360: the resident 360 dashboard starting a title - beside it.
    if (cvars::b360_dash_resident &&
        kernel_state()->title_id() == kDashboardID &&
        b360::StartGameFromDash(0, loader_data.host_path.empty()
                                       ? loader_data.launch_path
                                       : loader_data.host_path)) {
      return;
    }
    // Basically360: started from the 360's own dashboard - Xenia starts again
    // on its own (the loader data's title), still set to go back there.
    if (!cvars::b360_return_to.empty()) {
      b360::RelaunchXenia("", cvars::b360_return_to);
    }
    title = "Title was restarted";
    message =
        "Title closed with new launch data. \nPlease restart Xenia. "
        "Game will be loaded automatically.";
  } else {
    // Basically360: exit to the dashboard straight away, no message.
    ExitToDashboard();
  }

  auto display_window = kernel_state()->emulator()->display_window();
  auto imgui_drawer = kernel_state()->emulator()->imgui_drawer();

  if (display_window && imgui_drawer) {
    display_window->app_context().CallInUIThreadSynchronous(
        [imgui_drawer, title, message]() {
          auto dialog = xe::ui::ImGuiDialog::ShowMessageBox(
              imgui_drawer, title.c_str(), message.c_str());

          std::jthread([dialog]() {
            while (!dialog->IsClosing()) {
              std::this_thread::yield();
            }

            config::SaveConfig();
            xe::FlushLog();

            std::quick_exit(0);
          }).detach();
        });
  }

  // This function does not return.
  kernel_state()->TerminateTitle();
}

void XamLoaderLaunchTitle_entry(lpstring_t raw_name_ptr, dword_t flags) {
  LaunchTitlePath(raw_name_ptr ? xe::path_to_utf8(raw_name_ptr.value()) : "",
                  flags);
}
DECLARE_XAM_EXPORT1(XamLoaderLaunchTitle, kNone, kSketchy);

// Basically360: (back) to the dashboard with the launch data set just before.
// Does not return.
static void LaunchDashboard(uint32_t flags) {
  auto xam = kernel_state()->GetKernelModule<XamModule>("xam.xex");
  auto& loader_data = xam->loader_data();
  const bool is_dashboard = kernel_state()->title_id() == kDashboardID;
  std::string dump;
  for (size_t i = 0; i < std::min<size_t>(loader_data.launch_data.size(), 96);
       ++i) {
    dump += fmt::format("{:02X}", loader_data.launch_data[i]);
  }
  XELOGI(
      "Basically360: to the dashboard (flags {:08X}, {} bytes of "
      "launch data: {})",
      flags, loader_data.launch_data.size(), dump);
  if (is_dashboard ||
      (!cvars::b360_return_to.empty() && cvars::b360_return_to != "resident")) {
    // The next Xenia (the dashboard again) picks the launch data up.
    loader_data.host_path.clear();
    loader_data.launch_path.clear();
    loader_data.launch_flags = flags;
    xam->SaveLoaderData();
  }
  if (is_dashboard) {
    b360::RelaunchXenia(b360::CommandLineTarget(), cvars::b360_return_to);
  }
  b360::LeaveAvatarEditor(true);
  ExitToDashboard();
}

// Basically360: XamLoaderLaunchTitleEx (xam 0x816A0D70: path, mount root,
// command line, flags). With a path it's XamLoaderLaunchTitle. Without one it
// goes (back) to the dashboard with the launch data set just before - how the
// 360's own dashboard opens its Friends and other hub pages: it sets launch
// data, then starts itself again (dash.xex 0x92189A44).
void XamLoaderLaunchTitleEx_entry(lpstring_t path, lpstring_t mount_root,
                                  lpstring_t command_line, dword_t flags) {
  if (path && !path.value().empty()) {
    XamLoaderLaunchTitle_entry(path, flags);
    return;
  }
  // Basically360: the dashboard's "Play <game>" tile launches with no path
  // and flag 2 (NXE 9199 0x921F690C: flags 0x4012; its hub pages relaunch the
  // dashboard with 0x10 after setting launch data): the game in the disc tray.
  if ((flags & 2) && kernel_state()->title_id() == kDashboardID &&
      b360::DiscInTray()) {
    XELOGI("XamLoaderLaunchTitleEx: the disc in the tray (flags {:08X})",
           uint32_t(flags));
    LaunchTitlePath("\\Device\\Cdrom0\\default.xex", flags);
    return;
  }
  LaunchDashboard(flags);
}
DECLARE_XAM_EXPORT1(XamLoaderLaunchTitleEx, kNone, kSketchy);

// Basically360: the Guide's buttons that open one of the dashboard's pages
// (System Settings, Music Library, My Games, Xbox Home...: 17559's hud.xex
// 0x913E63A8) ask this first (xam 0x8169D250): 1 = "This will end your current
// session" has to be confirmed - over a game, or while the dashboard is in the
// middle of something (its context 6).
dword_result_t XamLoaderShouldConfirmReboot_entry(const ppc_context_t& ctx) {
  constexpr uint32_t kDashContextConfirm = 6;
  return ctx->kernel_state->title_id() != kDashboardID ||
         ctx->kernel_state->dash_context_ == kDashContextConfirm;
}
DECLARE_XAM_EXPORT1(XamLoaderShouldConfirmReboot, kNone, kImplemented);

// Basically360: then this (xam 0x816A1330), with the dashboard's launch data:
// {0, command, user, ...}, 0x3FC bytes. The console's xam keeps it, and when
// the dashboard is what's running tells it with notification 0x80040016 (user
// << 16 | command): NXE, Kinect and Metro read the launch data and open the
// page themselves. Otherwise (a game; the dashboard's context 5) the dashboard
// is started with that launch data. Blades has no such notification, so it's
// started again too, at its home: nothing else is ever asked of it. The
// console's own xam (b360_xam_lle) can't tell that the dashboard is running -
// it isn't the one that started it - so these two are always Xenia's.
void XamLoaderRebootToDash_entry(lpvoid_t data, const ppc_context_t& ctx) {
  constexpr uint32_t kLaunchDataSize = 0x3FC;
  constexpr uint32_t kDashContextRestart = 5;
  constexpr uint32_t kNotificationDashCommand = 0x80040016;
  // (left out of the flags for this command)
  constexpr uint32_t kCommandNoFlag = 0x48;

  auto xam = kernel_state()->GetKernelModule<XamModule>("xam.xex");
  auto& launch_data = xam->loader_data().launch_data;
  launch_data.assign(data.as<uint8_t*>(),
                     data.as<uint8_t*>() + kLaunchDataSize);
  // Basically360: the Kinect dashboards' Game Marketplace.
  if (kernel_state()->title_id() == kDashboardID) {
    b360catalog::OpenFromGuide(&launch_data);
  }
  const uint32_t command =
      xe::load_and_swap<uint32_t>(launch_data.data() + 0x4);
  const uint32_t user = xe::load_and_swap<uint32_t>(launch_data.data() + 0x8);

  if (kernel_state()->title_id() == kDashboardID) {
    const bool has_commands = b360::DashBuild() >= b360::kFirstDashWithCommands;
    if (has_commands &&
        ctx->kernel_state->dash_context_ != kDashContextRestart) {
      XELOGI("XamLoaderRebootToDash: command {} (user {}) to the dashboard",
             command, user);
      kernel_state()->BroadcastNotification(kNotificationDashCommand,
                                            (user << 16) | command);
      return;
    }
    XELOGI(
        "XamLoaderRebootToDash: command {} (user {}), dashboard started again",
        command, user);
    if (b360::RestartDash(has_commands)) {
      return;
    }
  }
  LaunchDashboard(command == kCommandNoFlag ? 0 : 0x100000);
}
DECLARE_XAM_EXPORT1(XamLoaderRebootToDash, kNone, kSketchy);

void XamLoaderTerminateTitle_entry() {
  // Basically360: exit to the dashboard straight away, no message.
  ExitToDashboard();
}
DECLARE_XAM_EXPORT1(XamLoaderTerminateTitle, kNone, kSketchy);

uint32_t XamAllocImpl(uint32_t flags, uint32_t size,
                      xe::be<uint32_t>* out_ptr) {
  if (flags & 0x00100000) {  // HEAP_ZERO_memory used unless this flag
    // do nothing!
    // maybe we ought to fill it with nonzero garbage, but otherwise this is a
    // flag we can safely ignore
  }

  // Allocate from the heap. Not sure why XAM does this specially, perhaps
  // it keeps stuff in a separate heap?
  // chrispy: there is a set of different heaps it uses, an array of them. the
  // top 4 bits of the 32 bit flags seems to select the heap
  uint32_t ptr = kernel_state()->memory()->SystemHeapAlloc(size);
  *out_ptr = ptr;

  return X_ERROR_SUCCESS;
}

dword_result_t XamAlloc_entry(dword_t flags, dword_t size, lpdword_t out_ptr) {
  return XamAllocImpl(flags, size, out_ptr);
}
DECLARE_XAM_EXPORT1(XamAlloc, kMemory, kImplemented);

static const unsigned short XamPhysicalProtTable[4] = {
    X_PAGE_READONLY, X_PAGE_READWRITE | X_PAGE_NOCACHE, X_PAGE_READWRITE,
    X_PAGE_WRITECOMBINE | X_PAGE_READWRITE};

dword_result_t XamAllocEx_entry(dword_t phys_flags, dword_t flags, dword_t size,
                                lpdword_t out_ptr, const ppc_context_t& ctx) {
  if ((flags & 0x40000000) == 0) {
    return XamAllocImpl(flags, size, out_ptr);
  }

  uint32_t flags_remapped = phys_flags;
  if ((phys_flags & 0xF000000) == 0) {
    // setting default alignment
    flags_remapped = 0xC000000 | phys_flags & 0xF0FFFFFF;
  }

  uint32_t result = xboxkrnl::xeMmAllocatePhysicalMemoryEx(
      2, size, XamPhysicalProtTable[(flags_remapped >> 28) & 0b11], 0,
      0xFFFFFFFF, 1 << ((flags_remapped >> 24) & 0xF));

  if (result && (flags_remapped & 0x40000000) != 0) {
    memset(ctx->TranslateVirtual<uint8_t*>(result), 0, size);
  }

  *out_ptr = result;
  return result ? 0 : 0x8007000E;
}
DECLARE_XAM_EXPORT1(XamAllocEx, kMemory, kImplemented);

dword_result_t XamFree_entry(lpdword_t ptr) {
  kernel_state()->memory()->SystemHeapFree(ptr.guest_address());

  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamFree, kMemory, kImplemented);

// http://www.noxa.org/blog/2011/02/28/building-an-xbox-360-emulator-part-3-feasibilityos/
// http://www.noxa.org/blog/2011/08/13/building-an-xbox-360-emulator-part-5-xex-files/
dword_result_t RtlSleep_entry(dword_t dwMilliseconds, dword_t bAlertable) {
  uint64_t delay{};

  // Convert the delay time to 100-nanosecond intervals
  delay = dwMilliseconds == -1 ? LLONG_MAX
                               : static_cast<int64_t>(-10000) * dwMilliseconds;

  X_STATUS result = xboxkrnl::KeDelayExecutionThread(MODE::UserMode, bAlertable,
                                                     &delay, nullptr);

  // If the delay was interrupted by an APC, keep delaying the thread
  while (bAlertable && result == X_STATUS_ALERTED) {
    result = xboxkrnl::KeDelayExecutionThread(MODE::UserMode, bAlertable,
                                              &delay, nullptr);
  }

  return result == X_STATUS_SUCCESS ? X_STATUS_SUCCESS : X_STATUS_USER_APC;
}
DECLARE_XAM_EXPORT1(RtlSleep, kNone, kImplemented);

dword_result_t SleepEx_entry(dword_t dwMilliseconds, dword_t bAlertable) {
  return RtlSleep_entry(dwMilliseconds, bAlertable);
}
DECLARE_XAM_EXPORT1(SleepEx, kNone, kImplemented);

// https://learn.microsoft.com/en-us/windows/win32/api/synchapi/nf-synchapi-sleep
void Sleep_entry(dword_t dwMilliseconds) {
  RtlSleep_entry(dwMilliseconds, false);
}
DECLARE_XAM_EXPORT1(Sleep, kNone, kImplemented);

// https://learn.microsoft.com/en-us/windows/win32/api/sysinfoapi/nf-sysinfoapi-gettickcount
dword_result_t GetTickCount_entry() { return Clock::QueryGuestUptimeMillis(); }
DECLARE_XAM_EXPORT1(GetTickCount, kNone, kImplemented);

dword_result_t RtlSetLastNTError_entry(dword_t error_code) {
  const uint32_t result =
      xe::kernel::xboxkrnl::xeRtlNtStatusToDosError(error_code);
  XThread::SetLastError(result);

  return result;
}
DECLARE_XAM_EXPORT1(RtlSetLastNTError, kNone, kImplemented);

dword_result_t RtlGetLastError_entry() { return XThread::GetLastError(); }
DECLARE_XAM_EXPORT1(RtlGetLastError, kNone, kImplemented);

dword_result_t XGetOverlappedExtendedError_entry(
    pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  if (!overlapped_ptr) {
    return XThread::GetLastError();
  }
  if (overlapped_ptr->result == X_ERROR_IO_PENDING) {
    return X_ERROR_IO_INCOMPLETE;
  }
  return static_cast<uint32_t>(overlapped_ptr->extended_error);
}
DECLARE_XAM_EXPORT1(XGetOverlappedExtendedError, kNone, kImplemented);

dword_result_t GetLastError_entry() { return RtlGetLastError_entry(); }
DECLARE_XAM_EXPORT1(GetLastError, kNone, kImplemented);

dword_result_t GetModuleHandleA_entry(lpstring_t module_name) {
  xe::be<uint32_t> module_ptr = 0;
  const X_STATUS error_code = xe::kernel::xboxkrnl::XexGetModuleHandle(
      module_name.value(), &module_ptr);

  if (XFAILED(error_code)) {
    RtlSetLastNTError_entry(error_code);

    return NULL;
  }

  return (uint32_t)module_ptr;
}
DECLARE_XAM_EXPORT1(GetModuleHandleA, kNone, kImplemented);

dword_result_t XapipCreateThread_entry(
    lpdword_t thread_attributes, dword_t stack_size, lpvoid_t start_address,
    lpvoid_t parameter, dword_t creation_flags, dword_t thread_processor,
    lpdword_t thread_id) {
  uint32_t flags = (creation_flags >> 2) & 1;

  if (thread_processor != -1) {
    flags |= 1 << thread_processor << 24;
  }

  xe::be<uint32_t> result = 0;

  const X_STATUS error_code = xe::kernel::xboxkrnl::ExCreateThread(
      &result, stack_size, thread_id, start_address, parameter, 0, flags);

  if (XFAILED(error_code)) {
    RtlSetLastNTError_entry(error_code);

    return NULL;
  }

  return (uint32_t)result;
}
DECLARE_XAM_EXPORT1(XapipCreateThread, kNone, kImplemented);

dword_result_t CreateThread_entry(lpdword_t lpThreadAttributes,
                                  dword_t dwStackSize, lpvoid_t lpStartAddress,
                                  lpvoid_t lpParameter, dword_t dwCreationFlags,
                                  lpdword_t lpThreadId) {
  return XapipCreateThread_entry(lpThreadAttributes, dwStackSize,
                                 lpStartAddress, lpParameter, dwCreationFlags,
                                 -1, lpThreadId);
}
DECLARE_XAM_EXPORT1(CreateThread, kNone, kImplemented);

dword_result_t CloseHandle_entry(dword_t hObject) {
  const X_STATUS error_code = xe::kernel::xboxkrnl::NtClose(hObject);

  if (XFAILED(error_code)) {
    RtlSetLastNTError_entry(error_code);

    return false;
  }

  return true;
}
DECLARE_XAM_EXPORT1(CloseHandle, kNone, kImplemented);

dword_result_t ResumeThread_entry(dword_t hThread) {
  uint32_t suspend_count;
  const X_STATUS error_code =
      xe::kernel::xboxkrnl::NtResumeThread(hThread, &suspend_count);

  if (XFAILED(error_code)) {
    RtlSetLastNTError_entry(error_code);

    return -1;
  }

  return suspend_count;
}
DECLARE_XAM_EXPORT1(ResumeThread, kNone, kImplemented);

void ExitThread_entry(dword_t exit_code) {
  xe::kernel::xboxkrnl::ExTerminateThread(exit_code);
}
DECLARE_XAM_EXPORT1(ExitThread, kNone, kImplemented);

dword_result_t GetCurrentThreadId_entry() {
  return XThread::GetCurrentThread()->GetCurrentThreadId();
}
DECLARE_XAM_EXPORT1(GetCurrentThreadId, kNone, kImplemented);

qword_result_t XapiFormatTimeOut_entry(lpqword_t result,
                                       dword_t dwMilliseconds) {
  if (dwMilliseconds == -1) {
    return 0;
  }

  *result = static_cast<int64_t>(-10000) * dwMilliseconds;
  // The guest gets its own address back (64-bit results are now returned
  // whole, so a host pointer would reach it as one); Xenia's own callers,
  // with a host pointer, the host address.
  return result.guest_address() ? uint64_t(result.guest_address())
                                : uint64_t(result.host_address());
}
DECLARE_XAM_EXPORT1(XapiFormatTimeOut, kNone, kImplemented);

dword_result_t WaitForSingleObjectEx_entry(dword_t hHandle,
                                           dword_t dwMilliseconds,
                                           dword_t bAlertable) {
  // TODO(Gliniak): Figure it out to be less janky.
  uint64_t timeout;
  uint64_t* timeout_ptr = reinterpret_cast<uint64_t*>(
      static_cast<uint64_t>(XapiFormatTimeOut_entry(&timeout, dwMilliseconds)));

  X_STATUS result =
      xboxkrnl::NtWaitForSingleObjectEx(hHandle, 1, bAlertable, timeout_ptr);

  while (bAlertable && result == X_STATUS_ALERTED) {
    result =
        xboxkrnl::NtWaitForSingleObjectEx(hHandle, 1, bAlertable, timeout_ptr);
  }

  RtlSetLastNTError_entry(result);
  result = -1;

  return result;
}
DECLARE_XAM_EXPORT1(WaitForSingleObjectEx, kNone, kImplemented);

dword_result_t WaitForSingleObject_entry(dword_t hHandle,
                                         dword_t dwMilliseconds) {
  return WaitForSingleObjectEx_entry(hHandle, dwMilliseconds, 0);
}
DECLARE_XAM_EXPORT1(WaitForSingleObject, kNone, kImplemented);

dword_result_t lstrlenW_entry(lpu16string_t string) {
  // wcslen?
  if (string) {
    return (uint32_t)string.value().length();
  }

  return NULL;
}
DECLARE_XAM_EXPORT1(lstrlenW, kNone, kImplemented);

dword_result_t XGetAudioFlags_entry() {
  if (cvars::avpack == 2) {
    return 2;
  }

  const auto audio_flags = kernel_state()->xconfig()->ReadSetting<uint32_t>(
      XCONFIG_USER_CATEGORY,
      XCONFIG_USER_CATEGORY_ENTRIES::XCONFIG_USER_AUDIO_FLAGS);

  return audio_flags ? audio_flags : 0x10000 | 0x1;
}
DECLARE_XAM_EXPORT1(XGetAudioFlags, kNone, kImplemented);

/*
        todo: this table should instead be pointed to by a member of kernel
   state and initialized along with the process
*/
static int32_t XamRtlRandomTable[128] = {
    1284227242, 1275210071, 573735546,  790525478,  2139871995, 1547161642,
    179605362,  789336058,  688789844,  1801674531, 1563985344, 1957994488,
    1364589140, 1645522239, 287218729,  606747145,  1972579041, 1085031214,
    1425521274, 1482476501, 1844823847, 57989841,   1897051121, 1935655697,
    1078145449, 1960408961, 1682526488, 842925246,  1500820517, 1214440339,
    1647877149, 682003330,  261478967,  2052111302, 162531612,  583907252,
    1336601894, 1715567821, 413027322,  484763869,  1383384898, 1004336348,
    764733703,  854245398,  651377827,  1614895754, 838170752,  1757981266,
    602609370,  1644491937, 926492609,  220523388,  115176313,  725345543,
    261903793,  746137067,  920026266,  1123561945, 1580818891, 1708537768,
    616249376,  1292428093, 562591055,  343818398,  1788223648, 1659004503,
    2077806209, 299502267,  1604221776, 602162358,  630328440,  1606980848,
    1580436667, 1078081533, 492894223,  839522115,  1979792683, 117609710,
    1767777339, 1454471165, 1965331169, 1844237615, 308236825,  329068152,
    412668190,  796845957,  1303643608, 436374069,  1677128483, 527237240,
    813497703,  1060284298, 1770027372, 1177238915, 884357618,  1409082233,
    1958367476, 448539723,  1592454029, 861567501,  963894560,  73586283,
    362288127,  507921405,  113007714,  823518204,  152049171,  1202660629,
    1326574676, 2025429265, 1035525444, 515967899,  1532298954, 2000478354,
    1450960922, 1417001333, 2049760794, 1229272821, 879983540,  1993962763,
    706699826,  776561741,  2111687655, 1343024091, 1637723038, 1220945662,
    484061587,  1390067357};

/*
        Follows xam exactly, the updates to the random table are probably racy.
*/
dword_result_t RtlRandom_entry(lpdword_t seed_out) {
  int32_t table_seed_new = (0x7FFFFFED * *seed_out + 0x7FFFFFC3) % 0x7FFFFFFF;
  *seed_out = table_seed_new;
  uint32_t param_seed_new =
      (0x7FFFFFED * table_seed_new + 0x7FFFFFC3) % 0x7FFFFFFFu;
  *seed_out = param_seed_new;

  int32_t* update_table_position = &XamRtlRandomTable[param_seed_new & 0x7F];

  int32_t result = *update_table_position;
  *update_table_position = table_seed_new;
  return result;
}

DECLARE_XAM_EXPORT1(RtlRandom, kNone, kImplemented);

dword_result_t Refresh_entry() { return X_ERROR_SUCCESS; }
DECLARE_XAM_EXPORT1(Refresh, kNone, kStub);

dword_result_t XamIsSystemExperienceTitleId_entry(dword_t title_id) {
  return IsSystemExperienceTitle(title_id);
}
DECLARE_XAM_EXPORT1(XamIsSystemExperienceTitleId, kNone, kImplemented);

dword_result_t XamIsSystemTitleId_entry(dword_t title_id) {
  return IsSystemTitle(title_id);
}
DECLARE_XAM_EXPORT1(XamIsSystemTitleId, kNone, kImplemented);

dword_result_t XamIsXbox1TitleId_entry(dword_t title_id) {
  return IsOriginalXboxTitle(title_id);
}
DECLARE_XAM_EXPORT1(XamIsXbox1TitleId, kNone, kImplemented);

dword_result_t XamIsChildAccountSignedIn_entry() {
  for (uint32_t i = 0; i < XUserMaxUserCount; i++) {
    const auto& profile = kernel_state()->xam_state()->GetUserProfile(i);
    if (profile && profile->IsParentalControlled()) {
      return true;
    }
  }

  return false;
}
DECLARE_XAM_EXPORT1(XamIsChildAccountSignedIn, kNone, kImplemented);

void XamSetActiveDashAppInfo_entry(pointer_t<X_DASH_APP_INFO> dash_app) {
  if (!dash_app) {
    kernel_state()->xam_state()->dash_app_info_ = {};
    return;
  }
  std::memcpy(&kernel_state()->xam_state()->dash_app_info_, dash_app,
              sizeof(X_DASH_APP_INFO));
}
DECLARE_XAM_EXPORT1(XamSetActiveDashAppInfo, kNone, kImplemented);

void XamGetActiveDashAppInfo_entry(pointer_t<X_DASH_APP_INFO> dash_app) {
  if (!dash_app) {
    return;
  }
  std::memcpy(dash_app, &kernel_state()->xam_state()->dash_app_info_,
              sizeof(X_DASH_APP_INFO));
}
DECLARE_XAM_EXPORT1(XamGetActiveDashAppInfo, kNone, kImplemented);

dword_result_t XamGetDashBackstackData_entry(
    pointer_t<X_DASH_BACKSTACK_DATA> backstack_data, lpdword_t count) {
  auto xam_state_ = kernel_state()->xam_state();
  uint32_t total = xam_state_->dash_backstack_nodes_count_;
  if (total) {
    if (*count <= total) {
      total = *count;
    }
    std::memcpy(backstack_data, &xam_state_->dash_backstack_data_,
                sizeof(X_DASH_BACKSTACK_DATA) * total);
    xam_state_->dash_backstack_nodes_count_ = 0;
  }
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamGetDashBackstackData, kNone, kImplemented);

void XampWebInstrumentationSetProfileCounts_entry(dword_t live_profiles,
                                                  dword_t local_profiles,
                                                  dword_t adult_profiles,
                                                  dword_t child_profiles) {}
DECLARE_XAM_EXPORT1(XampWebInstrumentationSetProfileCounts, kUserProfiles,
                    kStub);

dword_result_t XamDoesOmniNeedConfiguration_entry() { return 0; }
DECLARE_XAM_EXPORT1(XamDoesOmniNeedConfiguration, kNone, kStub);

dword_result_t XamFirstRunExperienceShouldRun_entry() { return 0; }
DECLARE_XAM_EXPORT1(XamFirstRunExperienceShouldRun, kNone, kStub);

dword_result_t QueryPerformanceFrequency_entry(lpqword_t query) {
  // Copied from KeQueryPerformanceFrequency
  uint64_t result = Clock::guest_tick_frequency();
  *query = static_cast<uint32_t>(result);
  return 1;
}
DECLARE_XAM_EXPORT1(QueryPerformanceFrequency, kNone, kImplemented);

void GetSystemTimeAsFileTime_entry(lpqword_t time_ptr,
                                   const ppc_context_t& ctx) {
  if (time_ptr) {
    // Copied from KeQuerySystemTime
    // update the timestamp bundle to the time we queried.
    // this is a race, but i don't of any sw that requires it, it just seems
    // like we ought to keep it consistent with ketimestampbundle in case
    // something uses this function, but also reads it directly
    uint32_t ts_bundle = ctx->kernel_state->GetKeTimestampBundle();
    uint64_t time = Clock::QueryGuestSystemTime();
    // todo: cmpxchg?
    ctx->TranslateVirtual<X_TIME_STAMP_BUNDLE*>(ts_bundle)->system_time =
        xe::byte_swap(time);
    *time_ptr = time;
  }
}
DECLARE_XAM_EXPORT1(GetSystemTimeAsFileTime, kNone, kImplemented);

dword_result_t XamIsIptvEnabled_entry() {
  const bool iptv_enabled =
      kernel_state()->xconfig()->ReadSetting<uint32_t>(
          X_CONFIG_CATEGORY::XCONFIG_USER_CATEGORY, XCONFIG_USER_RETAIL_FLAGS) &
      X_RETAIL_FLAGS::IPTVEnabled;

  return !iptv_enabled ? X_E_FAIL : X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamIsIptvEnabled, kNone, kImplemented);

dword_result_t XamIptvGetServiceName_entry(lpdword_t service_name_ptr) {
  auto address = kernel_state()->xam_state()->GetIptvNameAddress();
  auto buffer = kernel_state()->memory()->TranslateVirtual(address);
  char16_t* data_ptr = reinterpret_cast<char16_t*>(buffer);
  kernel_state()->xconfig()->ReadSetting(
      X_CONFIG_CATEGORY::XCONFIG_IPTV_CATEGORY,
      XCONFIG_IPTV_SERVICE_PROVIDER_NAME, data_ptr);
  if (*data_ptr == u'\0') {
    xe::string_util::copy_and_swap_truncating(data_ptr, u"Xenia TV", 9);
  }
  *service_name_ptr = address;

  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamIptvGetServiceName, kNone, kImplemented);

dword_result_t XamGetDvrStorage_entry(lpdword_t dvr_storage,
                                      lpdword_t used_dvr_storage,
                                      lpdword_t hdd_unused_space) {
  *dvr_storage = 0;
  *used_dvr_storage = 0;
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamGetDvrStorage, kNone, kStub);

dword_result_t XamSetDvrStorage_entry(
    dword_t dvr_storage_size, pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamSetDvrStorage, kNone, kStub);

dword_result_t XamLookupCommonStringByIndex_entry(dword_t string_index) {
  return 0;
}
DECLARE_XAM_EXPORT1(XamLookupCommonStringByIndex, kNone, kStub);

dword_result_t XamLogLocalizationEtx_entry(dword_t error_code, dword_t unk) {
  if (error_code == 0x80300034) {
    // uses second unk for some function
    return X_ERROR_SUCCESS;
  } else if (error_code == 0x80300035) {
    // uses second unk for some function
    return X_ERROR_SUCCESS;
  }
  return X_E_NOT_IMPLEMENTED;
}
DECLARE_XAM_EXPORT1(XamLogLocalizationEtx, kNone, kStub);

dword_result_t XamUpdateGetBaseSystemVersion_entry() {
  return kBaseKernelBuildVersion;
}
DECLARE_XAM_EXPORT1(XamUpdateGetBaseSystemVersion, kNone, kStub);

dword_result_t XamUpdateGetCurrentSystemVersion_entry() {
  return kBaseKernelBuildVersion;
}
DECLARE_XAM_EXPORT1(XamUpdateGetCurrentSystemVersion, kNone, kStub);

// Basically360: the 17559 dashboard's "demands" (things xam needs a signed-in
// profile to deal with first - new terms of use, a required change - kept by
// xam and asked for with XamGetCurrentDemand). There are never any here.
// Unimplemented, XamGetCurrentDemand left r3 as it was (the first pointer), so
// the dashboard thought there was one and stopped on an empty page after
// sign-in.
dword_result_t XamGetCurrentDemand_entry(lpdword_t demand_ptr,
                                         lpdword_t user_ptr) {
  if (demand_ptr) {
    *demand_ptr = 0;
  }
  if (user_ptr) {
    *user_ptr = 0;
  }
  return 0;  // FALSE: none
}
DECLARE_XAM_EXPORT1(XamGetCurrentDemand, kNone, kImplemented);

dword_result_t XamDemand_entry(dword_t demand, dword_t user, dword_t flags) {
  XELOGI("XamDemand({:08X}, {:08X}, {:08X}): none here", demand.value(),
         user.value(), flags.value());
  return X_E_FAIL;
}
DECLARE_XAM_EXPORT1(XamDemand, kNone, kStub);

dword_result_t XamCompleteDemand_entry(dword_t unk1, dword_t unk2) {
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamCompleteDemand, kNone, kStub);

dword_result_t XamBeginDemand_entry(dword_t unk1, dword_t unk2, dword_t unk3) {
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamBeginDemand, kNone, kStub);

// Basically360: the 17559 dashboard opens its pages and apps by URI
// ("gameslibrary:PackageType=1;" for My Games). On the console XamLaunchURI
// (user, uri, flags, overlapped) hands it to xam's own system app, which turns
// the short form into the dashboard's ("dash:..."), a step at a time, from a
// table of schemes - offline, the built-in pages (with Live, some go to
// Dash.MP.*.lex instead, which isn't here) - then puts what follows "dash:"
// in the launch data ({0, 0xC, user, uri}) and tells the running dashboard
// with notification 0x80040021 (user << 16 | 0xC): the dashboard reads the
// launch data and opens it with its own URI handler (pam:, pamoverlay:,
// library:, ...). 17559's xam: 0x819A0440; dash: its notification loop,
// 0x9218681C, and 0x921905B8. Not running, the dashboard would be started
// with that launch data instead. The table here is the part of xam's that
// ends at the dashboard's pages.
namespace {
struct DashUriScheme {
  const char* scheme;
  const char* to;  // the URI it becomes, %s = what followed "scheme:"
};
constexpr DashUriScheme kDashUriSchemes[] = {
    {"pam", "dash:pam:%s"},
    {"hub", "dash:pam:BuiltIn.Hub.xzp:%s"},
    {"epix", "hub:root:Epix:%s"},
    {"gamedetails", "hub:root:BuiltIn.ContentApp.xzp:gamedetails:MediaId=%s"},
    {"appdetails", "hub:root:BuiltIn.ContentApp.xzp:appdetails:%s"},
    {"contentdetails", "hub:root:BuiltIn.ContentApp.xzp:contentdetails:%s"},
    {"contentlibrary", "hub:root:BuiltIn.ContentApp.xzp:contentlibrary:%s"},
    {"gameslibrary", "contentlibrary:PackageType=1;%s"},
    {"applibrary", "contentlibrary:PackageType=2;%s"},
    {"picturelibrary", "dash:library:picture:%s"},
    {"videolibrary", "dash:library:video:%s"},
    {"musiclibrary", "dash:library:music:%s"},
    {"networkhelp", "dash:networktroubleshooter"},
};

// With Live (b360_local_live) and the console's Marketplace module there
// (online\\20449700\\dash.mp.contentexplorer.lex), xam's table also has the
// Store's pages and the pins list, which it sends to that module (17559's
// xam, next to the ones above). The details pages go there too, as xam's
// table has them with Live: the built-in ContentApp details page is the
// offline one and closes at once for a Store game; the module's page asks
// the catalog for the product and its add-ons (parentproducts=...). The
// library pages (My Games, My Apps) keep the built-in ones above.
constexpr DashUriScheme kDashUriSchemesOnline[] = {
    {"gamedetails",
     "hub:root:Dash.MP.ContentExplorer.lex:gamedetails:MediaId=%s"},
    {"appdetails", "hub:root:Dash.MP.ContentExplorer.lex:appdetails:%s"},
    {"contentdetails",
     "hub:root:Dash.MP.ContentExplorer.lex:contentdetails:%s"},
    {"gamesmp", "hub:root:Dash.MP.ContentExplorer.lex:gamesmp:%s"},
    {"appsmp", "hub:root:Dash.MP.ContentExplorer.lex:appsmp:%s"},
    {"videosmp", "hub:root:Dash.MP.ContentExplorer.lex:videosmp:%s"},
    {"userpins", "hub:root:Dash.MP.ContentExplorer.lex:userpins:%s"},
    {"contentlist", "hub:root:Dash.MP.ContentExplorer.lex:contentlist:%s"},
    {"activityfeed", "hub:root:Dash.MP.ContentExplorer.lex:ActivityFeed:%s"},
    {"activitydetails",
     "hub:root:Dash.MP.ContentExplorer.lex:ActivityDetails:%s"},
    {"activityalerts",
     "hub:root:Dash.MP.ContentExplorer.lex:ActivityAlerts:%s"},
    // Search: xam's table has "pam:Dash.Search.xex:scene=..." (a dashboard
    // app by that name), but the console's search is the online module
    // Dash.Search.lex (its XEX bounding path: \SAP\online\20449700\
    // Dash.Search.lex), a Lua module like the Store's with no pam app entry
    // points (CreateDashAppInstance); opened through the hub as the Store
    // module is, it shows the Bing search page. Same arguments as xam's.
    {"search", "hub:root:Dash.Search.lex:scene=results|%s"},
    {"moviedetails",
     "hub:root:Dash.Search.lex:scene=details|itemtype=Movie|id=%s"},
    {"tvepisodedetails",
     "hub:root:Dash.Search.lex:scene=details|itemtype=TVEpisode|id=%s"},
    {"tvseasondetails",
     "hub:root:Dash.Search.lex:scene=details|itemtype=TVSeason|id=%s"},
    {"tvseriesdetails",
     "hub:root:Dash.Search.lex:scene=details|itemtype=TVSeries|id=%s"},
    {"tvshowdetails",
     "hub:root:Dash.Search.lex:scene=details|itemtype=TVShow|id=%s"},
    {"webvideocollection",
     "hub:root:Dash.Search.lex:scene=details|itemtype=WebVideoCollection|"
     "id=%s"},
    {"mediaoverlay",
     "dash:pamoverlay:BuiltIn.Hub.xzp:overlay:Dash.MP.ContentExplorer.lex:"
     "overlay:%s"},
};

bool DashUriOnline() {
  return cvars::b360_local_live &&
         !b360::OnlineModulePath("dash.mp.contentexplorer.lex").empty();
}

// With the console's search app itself there (online\\20449700\\
// Dash.Search.xex - the system-extension partition of a 17559 hard drive has
// it), search and the media details pages go to it as on the console: xam's
// own table (17559's xam). Its results and details come from the Xbox LIVE
// web services (XLIVEBASE 0x5806B..; b360_live_web.cc answers them).
constexpr DashUriScheme kDashUriSchemesSearchApp[] = {
    {"search", "pam:Dash.Search.xex:scene=results|%s"},
    {"moviedetails", "pam:Dash.Search.xex:scene=details|itemtype=Movie|id=%s"},
    {"tvepisodedetails",
     "pam:Dash.Search.xex:scene=details|itemtype=TVEpisode|id=%s"},
    {"tvseasondetails",
     "pam:Dash.Search.xex:scene=details|itemtype=TVSeason|id=%s"},
    {"tvseriesdetails",
     "pam:Dash.Search.xex:scene=details|itemtype=TVSeries|id=%s"},
    {"tvshowdetails",
     "pam:Dash.Search.xex:scene=details|itemtype=TVShow|id=%s"},
    {"webvideocollection",
     "pam:Dash.Search.xex:scene=details|itemtype=WebVideoCollection|id=%s"},
};

bool SearchAppHere() {
  return DashUriOnline() && !b360::OnlineModulePath("dash.search.xex").empty();
}

std::string DashUri(std::string uri) {
  const bool online = DashUriOnline();
  for (int step = 0; step < 6; step++) {
    // ("musiclibrary" alone is one too: Metro's own, for the Guide's System
    // Music Player)
    const size_t colon = uri.find(':');
    std::string scheme = uri.substr(0, colon);
    const std::string rest =
        colon == std::string::npos ? "" : uri.substr(colon + 1);
    for (auto& c : scheme) {
      if (c >= 'A' && c <= 'Z') {
        c = static_cast<char>(c - 'A' + 'a');
      }
    }
    const DashUriScheme* hit = nullptr;
    if (online && SearchAppHere()) {
      for (const auto& s : kDashUriSchemesSearchApp) {
        if (scheme == s.scheme) {
          hit = &s;
          break;
        }
      }
    }
    if (!hit && online) {
      for (const auto& s : kDashUriSchemesOnline) {
        if (scheme == s.scheme) {
          hit = &s;
          break;
        }
      }
    }
    for (const auto& s : kDashUriSchemes) {
      if (hit) {
        break;
      }
      if (scheme == s.scheme) {
        hit = &s;
        break;
      }
    }
    if (!hit) {
      break;
    }
    std::string to = hit->to;
    const size_t at = to.find("%s");
    if (at != std::string::npos) {
      to.replace(at, 2, rest);
    }
    uri = to;
  }
  return uri;
}

// Hands a dashboard page to the running dashboard: the launch data it reads
// ({0, 0xC, user, uri (0x3F0)}, the URI without "dash:") and notification
// 0x80040021 (user << 16 | 0xC).
void SendToDash(uint32_t user, const std::string& to) {
  const std::string page = to.substr(5);
  std::vector<uint8_t> data(0x3FC, 0);
  xe::store_and_swap<uint32_t>(data.data() + 4, 0xC);
  xe::store_and_swap<uint32_t>(data.data() + 8, user);
  std::memcpy(data.data() + 0xC, page.data(),
              std::min<size_t>(page.size(), 0x3EF));
  auto xam = kernel_state()->GetKernelModule<XamModule>("xam.xex");
  xam->loader_data().launch_data = std::move(data);
  kernel_state()->BroadcastNotification(0x80040021,
                                        ((user & 0xFFFF) << 16) | 0xC);
}

// Search with Basically360 running and without the console's search app
// (Dash.Search.xex, which the console downloaded from Live when first used -
// Dash.Search.lex is only Home's Bing tile, whose A opens that app): its
// keyboard asks what to look for, then the Store module lists the games and
// apps whose title has it (gamesmp with Keyword=..., which the Store sends on
// as keyword=...; b360_live_web.cc answers it from the listings).
bool SearchWithKeyboard(uint32_t user) {
  if (cvars::headless || !b360::Available() || !DashUriOnline() ||
      !b360::OnlineModulePath("dash.search.xex").empty()) {
    return false;
  }
  std::thread([user]() {
    std::string reply;
    if (!b360::Ask(
            {"KEYBOARD", "Search", "Search for games and apps", "", "60", "0"},
            &reply) ||
        reply.size() < 2 || reply[0] != '1') {
      XELOGI("Basically360: search - nothing typed");
      return;
    }
    std::string text;
    for (char c : reply.substr(1)) {
      // (the URI's own separators can't be in a value)
      if (c != ';' && c != '=' && c != '[' && c != ']' && c != '|' &&
          static_cast<unsigned char>(c) >= 0x20) {
        text += c;
      }
    }
    while (!text.empty() && text.back() == ' ') {
      text.pop_back();
    }
    while (!text.empty() && text.front() == ' ') {
      text.erase(text.begin());
    }
    if (text.empty()) {
      return;
    }
    const std::string uri = DashUri(
        "gamesmp:_SlotType=Robo;_SceneType=MarketplaceSlot;"
        "_MethodName=FindGames;_RootTitle=" +
        text + ";Keyword=" + text +
        ";MediaTypes=[1,21,23,61];OrderBy=1;OrderDirection=1;DetailView=3;"
        "ImageFormats=4;ImageSizes=23;OfferFilterLevel=2");
    XELOGI("Basically360: search \"{}\" -> \"{}\"", text, uri);
    if (uri.rfind("dash:", 0) == 0 &&
        kernel_state()->title_id() == kDashboardID) {
      SendToDash(user, uri);
    }
  }).detach();
  return true;
}
}  // namespace

dword_result_t XamLaunchURI_entry(dword_t user_index, lpstring_t uri_ptr,
                                  dword_t flags,
                                  pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  const std::string uri = uri_ptr ? uri_ptr.value() : std::string();
  if (uri.empty() || uri.size() >= 0x3F0) {
    return X_E_INVALIDARG;
  }
  if (uri.size() >= 7 && xe::utf8::equal_case(uri.substr(0, 7), "search:") &&
      kernel_state()->title_id() == kDashboardID &&
      SearchWithKeyboard(user_index.value())) {
    XELOGI(
        "XamLaunchURI(user {}, \"{}\", flags {:08X}) -> Basically360's "
        "keyboard, then the Store's list",
        user_index.value(), uri, flags.value());
    if (overlapped_ptr) {
      kernel_state()->CompleteOverlappedImmediate(overlapped_ptr,
                                                  X_ERROR_SUCCESS);
      return X_E_PENDING;
    }
    return X_ERROR_SUCCESS;
  }
  // The Avatar Editor's own scheme (xam 17559's table of titles, 0x81637700),
  // with one of its pages after it: the Avatar Store when there's none.
  constexpr std::string_view kEditorScheme = "avatareditor:";
  if (uri.size() >= kEditorScheme.size() &&
      xe::utf8::equal_case(uri.substr(0, kEditorScheme.size()),
                           kEditorScheme) &&
      kernel_state()->title_id() == kDashboardID) {
    const std::string place = uri.substr(kEditorScheme.size());
    XELOGI("XamLaunchURI(user {}, \"{}\", flags {:08X}) -> the Avatar Editor",
           user_index.value(), uri, flags.value());
    if (!b360::LaunchAvatarEditorAt(
            user_index, 0,
            place.empty() ? u"storelist:storefront" : xe::to_utf16(place))) {
      return X_E_FAIL;
    }
    if (overlapped_ptr) {
      kernel_state()->CompleteOverlappedImmediate(overlapped_ptr,
                                                  X_ERROR_SUCCESS);
      return X_E_PENDING;
    }
    return X_ERROR_SUCCESS;
  }
  const std::string to = DashUri(uri);
  const bool to_dash = to.rfind("dash:", 0) == 0;
  XELOGI("XamLaunchURI(user {}, \"{}\", flags {:08X}) -> \"{}\"{}",
         user_index.value(), uri, flags.value(), to,
         to_dash ? "" : " - not the dashboard's, not handled");
  if (!to_dash || kernel_state()->title_id() != kDashboardID) {
    return X_E_FAIL;
  }

  SendToDash(user_index.value(), to);

  if (overlapped_ptr) {
    kernel_state()->CompleteOverlappedImmediate(overlapped_ptr,
                                                X_ERROR_SUCCESS);
    return X_E_PENDING;
  }
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamLaunchURI, kNone, kSketchy);

dword_result_t XamPushBackURI_entry(lpstring_t uri) {
  XELOGI("XamPushBackURI(\"{}\")", uri ? uri.value() : std::string());
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamPushBackURI, kNone, kStub);

// Ordinal 0x807. In today's xam (17559) it is XuiClassDerivesFrom(class,
// base): walk the class's base chain (+0x28) looking for base. NXE (9199) is
// the only caller seen, and calls it with no arguments when its home screen is
// made, keeping a non-zero answer as "a device needs an update": it then shows
// "Device Detected - Update required. Insert the disc that came with your
// device." at every start. Basically360: the dashboard is told no; anyone else
// gets the real walk.
dword_result_t XuiClassDerivesFrom_entry(dword_t class_ptr, dword_t base_ptr) {
  if (kernel_state()->title_id() == kDashboardID) {
    // Only the dashboard's own code (xam's other modules keep the real one).
    auto module = kernel_state()->GetExecutableModule();
    const uint32_t lr =
        uint32_t(XThread::GetCurrentThread()->thread_state()->context()->lr);
    if (module && module->xex_module() &&
        module->xex_module()->ContainsAddress(lr)) {
      return 0;
    }
  }
  uint32_t c = class_ptr;
  if (c == base_ptr) {
    return 1;
  }
  auto memory = kernel_state()->memory();
  for (int guard = 0; c && guard < 256; ++guard) {
    c = xe::load_and_swap<uint32_t>(memory->TranslateVirtual(c + 0x28));
    if (c && c == base_ptr) {
      return 1;
    }
  }
  return 0;
}
DECLARE_XAM_EXPORT1(XuiClassDerivesFrom, kUI, kSketchy);

}  // namespace xam
}  // namespace kernel
}  // namespace xe

DECLARE_XAM_EMPTY_REGISTER_EXPORTS(Info);

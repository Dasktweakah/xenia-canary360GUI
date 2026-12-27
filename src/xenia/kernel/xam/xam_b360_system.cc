/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Basically360: xam functions the 360's own dashboard (17559) calls that    *
 * Xenia didn't have, each written to answer as the real xam.xex (17559)     *
 * does on a console with no Xbox Live connection - read from that xam.xex   *
 * (addresses given are its own, load address 0x815F0000).                   *
 ******************************************************************************
 */

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <system_error>
#include <vector>

#include "xenia/base/cvar.h"
#include "xenia/base/logging.h"
#include "xenia/base/string.h"
#include "xenia/base/string_util.h"
#include "xenia/base/utf8.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/user_module.h"
#include "xenia/kernel/util/shim_utils.h"
#include "xenia/kernel/xam/b360_avatar_editor.h"
#include "xenia/kernel/xam/b360_console_box.h"
#include "xenia/kernel/xam/b360_dash_switch.h"
#include "xenia/kernel/xam/b360_game_store.h"
#include "xenia/kernel/xam/b360_online.h"
#include "xenia/kernel/xam/b360_social_lua.h"
#include "xenia/kernel/xam/b360_title_storage.h"
#include "xenia/kernel/xam/b360_xamlle.h"
#include "xenia/kernel/xam/b360_xamres.h"
#include "xenia/kernel/xam/xam_module.h"
#include "xenia/kernel/xam/xam_private.h"
#include "xenia/kernel/xam/xam_state.h"
#include "xenia/kernel/xthread.h"
#include "xenia/xbox.h"

DECLARE_string(b360_prior_title);

namespace xe {
namespace kernel {
namespace xam {

// ---------------------------------------------------------------- loader

// 0x8169CFC8: the title that ran before this one (the loader's record), 0 if
// none. Xenia starts itself again per title, so it's the one the relaunch
// came from.
dword_result_t XamLoaderGetPriorTitleId_entry() {
  if (cvars::b360_prior_title.empty()) {
    return 0;
  }
  return uint32_t(std::strtoul(cvars::b360_prior_title.c_str(), nullptr, 16));
}
DECLARE_XAM_EXPORT1(XamLoaderGetPriorTitleId, kNone, kImplemented);

// ---------------------------------------------------------------- users

// 0x816D8720: the users (a bit each) whose sign-in state has every bit of the
// mask, signed in at all (bit 0) being one of them. A user's state word: 1
// signed in, 2 signed in to Live.
dword_result_t XamUserGetUserIndexMask_entry(dword_t mask) {
  uint32_t out = 0;
  auto xam = kernel_state()->xam_state();
  for (uint32_t i = 0; i < XUserMaxUserCount; ++i) {
    if (!xam->IsUserSignedIn(i)) {
      continue;
    }
    const auto* profile = xam->GetUserProfile(i);
    uint32_t state = 1;
    if (profile && profile->signin_state() == 2) {
      state |= 2;
    }
    if ((state & mask) == mask) {
      out |= 1u << i;
    }
  }
  return out;
}
DECLARE_XAM_EXPORT1(XamUserGetUserIndexMask, kUserProfiles, kImplemented);

// 0x816D91B0: waits for the queued sign-ins and sign-outs to be done. Xenia's
// happen at once: nothing waiting.
dword_result_t XamUserFlushLogonQueue_entry(
    pointer_t<XAM_OVERLAPPED> overlapped) {
  if (overlapped) {
    kernel_state()->CompleteOverlappedImmediate(overlapped, X_ERROR_SUCCESS);
    return X_ERROR_IO_PENDING;
  }
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamUserFlushLogonQueue, kUserProfiles, kImplemented);

// 0x816E3018 / 0x816E2F98: eight bytes the dashboard leaves for itself (the
// user last active), taken once: Get hands them over and forgets them.
namespace {
std::mutex last_active_mutex;
bool last_active_set = false;
uint64_t last_active_data = 0;
}  // namespace

dword_result_t XamSetLastActiveUserData_entry(lpqword_t data) {
  std::lock_guard<std::mutex> lock(last_active_mutex);
  if (data) {
    last_active_set = true;
    last_active_data = *data;
  }
  return 1;
}
DECLARE_XAM_EXPORT1(XamSetLastActiveUserData, kUserProfiles, kImplemented);

dword_result_t XamGetLastActiveUserData_entry(lpqword_t data) {
  std::lock_guard<std::mutex> lock(last_active_mutex);
  if (!data || !last_active_set) {
    return 0;
  }
  *data = last_active_data;
  last_active_set = false;
  return 1;
}
DECLARE_XAM_EXPORT1(XamGetLastActiveUserData, kUserProfiles, kImplemented);

// 0x816B1F68: one of a user's preferences (message 0xB0082 to the profile
// app). None are kept here: zero, as for a new profile.
dword_result_t XamUserReadUserPreference_entry(
    dword_t user_index, dword_t preference, lpdword_t value,
    pointer_t<XAM_OVERLAPPED> overlapped) {
  if (user_index >= XUserMaxUserCount || !value) {
    return X_ERROR_INVALID_PARAMETER;
  }
  *value = 0;
  if (overlapped) {
    kernel_state()->CompleteOverlappedImmediate(overlapped, X_ERROR_SUCCESS);
    return X_ERROR_IO_PENDING;
  }
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamUserReadUserPreference, kUserProfiles, kStub);

// 0x816D9CE0: a user's age group (message 0x2300E to the profile app). The
// dashboard checks for 2 (0x92810230: anything else is a restricted, younger
// account), so an offline profile is an adult's.
dword_result_t XamUserGetAgeGroup_entry(dword_t user_index, lpdword_t group,
                                        pointer_t<XAM_OVERLAPPED> overlapped) {
  if (!group) {
    return X_ERROR_INVALID_PARAMETER;
  }
  if (user_index >= XUserMaxUserCount ||
      !kernel_state()->xam_state()->IsUserSignedIn(user_index)) {
    return X_ERROR_NO_SUCH_USER;
  }
  *group = 2;
  if (overlapped) {
    kernel_state()->CompleteOverlappedImmediate(overlapped, X_ERROR_SUCCESS);
    return X_ERROR_IO_PENDING;
  }
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamUserGetAgeGroup, kUserProfiles, kStub);

// ---------------------------------------------------------------- party

// 0x816AFBB8: the party's members (message 0x50000C to the party app) - there
// is no party here.
dword_result_t XamPartyGetUserListInternal_entry(lpvoid_t list) {
  return 0x807D0003;  // X_PARTY_E_NOT_IN_PARTY
}
DECLARE_XAM_EXPORT1(XamPartyGetUserListInternal, kNone, kStub);

// ---------------------------------------------------------------- cache

// 0x816793F0 and its neighbours: xam's cache of downloaded things (tiles,
// title names, gamer cards from Live) on the cache partition. Nothing is ever
// downloaded here: every fetch misses, a store is let go.
dword_result_t XamCacheFetchFile_entry(dword_t type, dword_t a, dword_t b,
                                       dword_t c, lpvoid_t buffer,
                                       lpdword_t size) {
  return X_ERROR_FILE_NOT_FOUND;
}
DECLARE_XAM_EXPORT1(XamCacheFetchFile, kNone, kStub);

dword_result_t XamCacheStoreFile_entry(dword_t type, dword_t a, dword_t b,
                                       dword_t c, lpvoid_t buffer,
                                       dword_t size) {
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamCacheStoreFile, kNone, kStub);

dword_result_t XamCacheOpenFile_entry(dword_t type, dword_t a, dword_t b,
                                      dword_t c, lpdword_t handle) {
  return X_ERROR_FILE_NOT_FOUND;
}
DECLARE_XAM_EXPORT1(XamCacheOpenFile, kNone, kStub);

dword_result_t XamCacheCloseFile_entry(dword_t handle) {
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamCacheCloseFile, kNone, kStub);

dword_result_t XamCacheDeleteFile_entry(dword_t type, dword_t a, dword_t b,
                                        dword_t c) {
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamCacheDeleteFile, kNone, kStub);

dword_result_t XamCacheReset_entry(dword_t type) { return X_ERROR_SUCCESS; }
DECLARE_XAM_EXPORT1(XamCacheReset, kNone, kStub);

// ---------------------------------------------------------------- pictures

// 0x816C8E10: the console's default pictures, from xam's own resources:
// 0 the default system picture, 1 the dashboard's icon, 2 the licence store
// icon (table at 0x81A82714). E_UNEXPECTED while they aren't there.
dword_result_t XamGetDefaultImage_entry(dword_t index, lpdword_t data_ptr,
                                        lpdword_t size_ptr) {
  static const char* const kImages[][2] = {
      {"xam", "defaultsystemimage.png"},
      {"xam", "dashicon.png"},
      {"shrdres", "ico_64x_licensestore.png"},
  };
  if (index >= 3) {
    return X_E_INVALIDARG;
  }
  uint32_t data = 0, size = 0;
  if (!b360::XamFile(kImages[index][0], kImages[index][1], &data, &size)) {
    return static_cast<X_HRESULT>(0x8000FFFFL);
  }
  if (data_ptr) {
    *data_ptr = data;
  }
  if (size_ptr) {
    *size_ptr = size;
  }
  return X_E_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamGetDefaultImage, kNone, kImplemented);

// 0x816C8E70: XamGetDefaultImage(0, ...).
dword_result_t XamGetDefaultSystemImage_entry(lpdword_t data_ptr,
                                              lpdword_t size_ptr) {
  return XamGetDefaultImage_entry(0, data_ptr, size_ptr);
}
DECLARE_XAM_EXPORT1(XamGetDefaultSystemImage, kNone, kImplemented);

// ---------------------------------------------------------------- timers

// 0x816AD208: the offline (family) timer's two bytes - zero with no timer
// set.
void XamOfflineTimerGetData_entry(lpvoid_t data) {
  if (data) {
    std::memset(data, 0, 2);
  }
}
DECLARE_XAM_EXPORT1(XamOfflineTimerGetData, kNone, kImplemented);

// 0x816B1A20: a user's profile written out to its storage device (message
// 0xB0004 to the user app), after the Avatar Editor saved the avatar in it.
// Xenia's profiles are written as each setting changes, so it's done already.
// (Without it the editor says "Can't save your avatar.")
dword_result_t XamUserProfileSync_entry(dword_t user_index,
                                        pointer_t<XAM_OVERLAPPED> overlapped) {
  const bool signed_in = kernel_state()->xam_state()->IsUserSignedIn(
      static_cast<uint32_t>(user_index));
  const X_RESULT result = signed_in ? X_ERROR_SUCCESS : X_ERROR_FUNCTION_FAILED;
  if (overlapped) {
    kernel_state()->CompleteOverlappedImmediate(overlapped, result);
    return X_ERROR_IO_PENDING;
  }
  return result;
}
DECLARE_XAM_EXPORT1(XamUserProfileSync, kUserProfiles, kImplemented);

// ---------------------------------------------------------------- packages

// 0x816E9AC0: the package manager's experience mode (message 0x25005), into
// *mode. Flag 2 is the Kinect experience package (dashnui.xex): with it the
// 17559 dashboard loads its Kinect library at start and makes its Kinect
// cursor and hand managers, which some screens (the search app's) use without
// checking - with no flag they crash on the missing manager. Every 17559
// console has the package, Kinect or not; here it's set when the user's own
// online folder has dashnui.xex. The rest of the value is left as the caller
// set it (the ordinary experience).
dword_result_t XamPackageManagerGetExperienceMode_entry(lpdword_t mode) {
  if (!mode) {
    return 0;
  }
  // (NXE and Kinect also ask it before opening the Avatar Editor.)
  const auto context = XThread::GetCurrentThread()->thread_state()->context();
  if (!b360::OnlineModulePath("dashnui.xex").empty() ||
      b360::AsksForAvatarEditor(uint32_t(context->lr))) {
    *mode = *mode | 2;
  }
  return 0;
}
DECLARE_XAM_EXPORT1(XamPackageManagerGetExperienceMode, kNone, kStub);

// 0x816E8D40: the system package holding an indexed XEX (message 0x25002):
// (name, path buffer, its size in characters, 16 bytes about the package).
// Two are here:
// - The Avatar Editor's, for NXE's Customize Avatar (0x922E8F98), which then
//   starts it from that package (XamContentLaunchImageFromFileInternal).
// - NXE's livepack.xex: NXE opens the package with XamContentOpenFile and loads
//   <root>:\livepack.xex from it. Here the "package" is the folder
//   b360storage::SystemFilePath picks for the running dashboard.
dword_result_t XamPackageManagerFindPackageContainingIndexedXEX_entry(
    lpstring_t name, lpvoid_t buffer, dword_t buffer_chars, lpvoid_t out) {
  if (!out) {
    return X_E_INVALIDARG;
  }
  std::string package;
  if (name && b360::IsAvatarEditorName(name.value())) {
    if (!b360::AvatarEditorPath().empty()) {
      package = "SysExt:\\20449700\\AvatarEditor.xex";
    }
  } else if (name &&
             b360storage::SystemFilePath(
                 std::string(xe::utf8::find_name_from_guest_path(name.value())),
                 &package)
                 .empty()) {
    package.clear();
  }
  if (package.empty() || !buffer || package.size() + 1 > buffer_chars) {
    return X_HRESULT_FROM_WIN32(X_ERROR_FILE_NOT_FOUND);
  }
  std::memcpy(buffer, package.c_str(), package.size() + 1);
  std::memset(out, 0, 16);
  XELOGI(
      "Basically360: XamPackageManagerFindPackageContainingIndexedXEX({}) "
      "-> {}",
      name.value(), package);
  return X_E_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamPackageManagerFindPackageContainingIndexedXEX, kNone,
                    kStub);

// Kinect dashboards read their LivePack's mediasite.xzp from the download
// cache: XamPackageManagerGetFileSize, then XdfGetItem; the item starts with
// a header of this size (the dashboard uses the data after it).
constexpr uint32_t kXdfItemHeaderSize = 0x11C;

// 0x816EA4A0: a system package file's size, 0 when it isn't there. Kinect's
// Customize Avatar (0x9231DC28) asks for AvatarEditor.xex's before opening it.
dword_result_t XamPackageManagerGetFileSize_entry(lpstring_t name) {
  if (!name) {
    return 0;
  }
  std::filesystem::path path;
  if (b360::IsAvatarEditorName(name.value())) {
    path = b360::AvatarEditorPath();
  } else if (!b360::OnlineModulePath(name.value()).empty()) {
    path = b360::OnlineDir() / xe::to_path(name.value());
  } else {
    // Kinect's LivePack mediasite.xzp, read next with XdfGetItem: an item of
    // the download cache, so its header (kXdfItemHeaderSize) counts too.
    std::filesystem::path host;
    if (!b360storage::SystemFilePath(
             std::string(xe::utf8::find_name_from_guest_path(name.value())),
             nullptr, &host)
             .empty()) {
      std::error_code error;
      const auto size = std::filesystem::file_size(host, error);
      if (!error && size < 0x10000000) {
        XELOGI("XamPackageManagerGetFileSize({}) -> {} (system file)",
               name.value(), size + kXdfItemHeaderSize);
        return uint32_t(size) + kXdfItemHeaderSize;
      }
    }
  }
  std::error_code error;
  const auto size = path.empty() ? 0 : std::filesystem::file_size(path, error);
  XELOGI("XamPackageManagerGetFileSize({}) -> {}", name.value(),
         error ? 0 : size);
  return error ? 0 : uint32_t(size);
}
DECLARE_XAM_EXPORT1(XamPackageManagerGetFileSize, kNone, kImplemented);

// 0x816E2ED0: Customize Avatar on Kinect and Metro: the Avatar Editor with
// launch data of 0x10C bytes - "EPIX", the user, the page to open, and a wide
// text for that page (up to 0x80 characters).
dword_result_t XamLaunchAvatarEditor_entry(dword_t user_index, dword_t page,
                                           lpu16string_t text) {
  XELOGI("XamLaunchAvatarEditor({:X}, {:X}, {})", uint32_t(user_index),
         uint32_t(page), text ? xe::to_utf8(text.value()) : "");
  uint32_t user = user_index;
  std::u16string place = text ? text.value() : std::u16string();
  // The first Metro dashboards' Friends and Avatar Store tiles
  // (b360_social_lua.cc).
  if (user == b360::kAvatarStoreUser || user == b360::kFriendsPageUser) {
    user = 0;
    while (user < XUserMaxUserCount - 1 &&
           !kernel_state()->xam_state()->IsUserSignedIn(user)) {
      ++user;
    }
    if (user_index == b360::kFriendsPageUser) {
      const uint32_t show = b360::XamLleExport(0x2BF);  // XamShowFriendsUI
      uint64_t args[] = {user};
      return show ? uint32_t(kernel_state()->processor()->Execute(
                        XThread::GetCurrentThread()->thread_state(), show, args,
                        xe::countof(args)))
                  : X_HRESULT_FROM_WIN32(X_ERROR_FILE_NOT_FOUND);
    }
    place = u"storelist:storefront";
  }
  return b360::LaunchAvatarEditorAt(user, page, place)
             ? X_E_SUCCESS
             : X_HRESULT_FROM_WIN32(X_ERROR_FILE_NOT_FOUND);
}
DECLARE_XAM_EXPORT1(XamLaunchAvatarEditor, kNone, kImplemented);

// The Messages page's Add Voice and Add Picture: the console records those in
// another of its online modules (Guide.Voicemail.xex), and they'd have nowhere
// to go: the friends get text, on Discord.
dword_result_t XamShowVoiceMailUI_entry(dword_t user_index) {
  b360::ShowNote("Message",
                 "Your friends get your messages on Discord, as text. Voice "
                 "and pictures can't be sent.");
  return X_ERROR_FUNCTION_FAILED;
}
DECLARE_XAM_EXPORT1(XamShowVoiceMailUI, kUI, kSketchy);

// Where one of the dashboard's online modules is: the user's own console's
// online folder, or the pretend Xbox LIVE's system files. That folder is from
// a Metro console, whose modules can call functions older dashboards don't have
// (its Dash.MP.Core.xex needs 10 that Kinect lacks), so for NXE and Kinect the
// system files (storage\system\<build>) go first.
static std::string DashModulePath(const std::string& name) {
  const uint32_t build = b360::DashBuild();
  const bool metro = !build || b360storage::DashFamily(build) == 3;
  std::string path =
      metro ? b360::OnlineModulePath(name) : b360storage::SystemFilePath(name);
  if (path.empty()) {
    path = metro ? b360storage::SystemFilePath(name)
                 : b360::OnlineModulePath(name);
  }
  return path;
}

// 0x816EA588: a system package's file path (by its file name) - the online
// modules from the user's console (b360_online), as ONLINE:\\<name>.
dword_result_t XamPackageManagerGetFilePathW_entry(lpu16string_t name,
                                                   lpvoid_t buffer,
                                                   dword_t buffer_chars) {
  if (!name || !buffer || !buffer_chars) {
    return X_E_INVALIDARG;
  }
  const std::string file = xe::to_utf8(name.value());
  const std::string path = DashModulePath(file);
  XELOGI("XamPackageManagerGetFilePathW({}) -> {}", file,
         path.empty() ? "not here" : path);
  if (path.empty()) {
    return X_HRESULT_FROM_WIN32(X_ERROR_FILE_NOT_FOUND);
  }
  xe::string_util::copy_and_swap_truncating(buffer.as<char16_t*>(),
                                            xe::to_utf16(path), buffer_chars);
  return X_E_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamPackageManagerGetFilePathW, kNone, kImplemented);

// ---------------------------------------------------------------- cloud
// storage

// 0x816A4E70: whether the user has turned on cloud saved games - not here.
dword_result_t XamNetworkStorageHasUserEnabledStorage_entry(
    dword_t user_index) {
  return 0;
}
DECLARE_XAM_EXPORT1(XamNetworkStorageHasUserEnabledStorage, kNone, kStub);

// 0x8170FF90: background downloads to cloud storage on or off - nothing to do.
dword_result_t XamBackgroundDownloadNetworkStorageEnable_entry(dword_t on) {
  return 0;
}
DECLARE_XAM_EXPORT1(XamBackgroundDownloadNetworkStorageEnable, kNone, kStub);

// 0x81710C88: a callback for cloud storage changes - there are none.
dword_result_t XamBackgroundDownloadNetworkStorageRegisterChangeCallback_entry(
    lpvoid_t callback) {
  return 0;
}
DECLARE_XAM_EXPORT1(XamBackgroundDownloadNetworkStorageRegisterChangeCallback,
                    kNone, kStub);

// 0x817F5EA8 (Xdf: the download framework for dashboard parts from Live) -
// started and stopped, never used offline.
dword_result_t XdfInitialize_entry() { return 0; }
DECLARE_XAM_EXPORT1(XdfInitialize, kNone, kStub);

dword_result_t XdfShutdown_entry() { return 0; }
DECLARE_XAM_EXPORT1(XdfShutdown, kNone, kStub);

// One of the dashboard's online modules (path from DashModulePath), loaded
// once and counted once more for each caller; its
// module handle, or 0.
static uint32_t LoadOnlineModule(const std::string& path) {
  uint32_t hmodule = 0;
  if (!path.empty()) {
    if (auto module = kernel_state()->GetModule(path)) {
      hmodule = module->hmodule_ptr();
    } else if (auto user_module = kernel_state()->LoadUserModule(path)) {
      if (XSUCCEEDED(kernel_state()->FinishLoadingUserModule(user_module))) {
        // Kept loaded until the dashboard unloads it (XexUnloadImage).
        hmodule = user_module.release()->hmodule_ptr();
      }
    }
  }
  if (hmodule) {
    auto ldr_data =
        kernel_memory()->TranslateVirtual<X_LDR_DATA_TABLE_ENTRY*>(hmodule);
    ldr_data->load_count++;
  }
  return hmodule;
}

// 0x817F6980 XdfLoadXex(name, overlapped, unknown, flags, unknown, hmodule):
// one of the dashboard's online modules (Dash.Social.lex ...) loaded for it.
// On a console Xdf finds it in the System Auxiliary partition's online
// folder, or downloads it from Live into the cache; returns E_PENDING and
// finishes through the overlapped (a Win32 code, the module handle in
// *hmodule). Here it
// comes from the user's own console's online folder (ONLINE:), or isn't
// there. Name, overlapped, flags and hmodule are all needed (E_INVALIDARG).
dword_result_t XdfLoadXex_entry(lpstring_t name, dword_t overlapped_ptr,
                                dword_t unknown1, dword_t flags,
                                dword_t unknown2, lpdword_t hmodule_ptr) {
  if (!name || !overlapped_ptr || !flags || !hmodule_ptr) {
    return 0x80070057;  // E_INVALIDARG
  }
  *hmodule_ptr = 0;
  const std::string module_name(
      xe::utf8::find_name_from_guest_path(name.value()));
  const std::string path = DashModulePath(module_name);
  const uint32_t hmodule = LoadOnlineModule(path);
  if (hmodule) {
    *hmodule_ptr = hmodule;
    XELOGI("Basically360: XdfLoadXex({}) - {} (flags {:X})", name.value(), path,
           uint32_t(flags));
    kernel_state()->CompleteOverlappedImmediate(overlapped_ptr,
                                                X_ERROR_SUCCESS);
  } else {
    XELOGW("Basically360: XdfLoadXex({}) - {} (flags {:X})", name.value(),
           path.empty() ? "not in the online folder" : "didn't load",
           uint32_t(flags));
    kernel_state()->CompleteOverlappedImmediate(overlapped_ptr,
                                                X_ERROR_FILE_NOT_FOUND);
  }
  return 0x8000000A;  // E_PENDING
}
DECLARE_XAM_EXPORT1(XdfLoadXex, kNone, kImplemented);

// XdfLoadXexFromCache(name, flags, unknown, hmodule): an online module that's
// already on the console, loaded at once (no download). The 17559 dashboard
// loads its Kinect library, dashnui.xex, this way at start; without it the
// Kinect cursor and hand managers are never made, and screens that use them
// (the search app's) crash on the missing one. From the online folder too.
dword_result_t XdfLoadXexFromCache_entry(lpstring_t name, dword_t flags,
                                         dword_t unknown,
                                         lpdword_t hmodule_ptr) {
  if (!name || !hmodule_ptr) {
    return 0x80070057;  // E_INVALIDARG
  }
  *hmodule_ptr = 0;
  const std::string module_name(
      xe::utf8::find_name_from_guest_path(name.value()));
  // (NXE/Kinect's livepack.xex: the pretend Xbox LIVE's system files.)
  const std::string path = DashModulePath(module_name);
  const uint32_t hmodule = LoadOnlineModule(path);
  if (!hmodule) {
    XELOGW("Basically360: XdfLoadXexFromCache({}) - {}", name.value(),
           path.empty() ? "not in the online folder" : "didn't load");
    return 0x80070002;  // HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND)
  }
  *hmodule_ptr = hmodule;
  XELOGI("Basically360: XdfLoadXexFromCache({}) - {}", name.value(), path);
  return 0;
}
DECLARE_XAM_EXPORT1(XdfLoadXexFromCache, kNone, kImplemented);

// Kinect dashboards read their LivePack's mediasite.xzp with
// XamPackageManagerGetFileSize(name) and XdfGetItem(name, buffer, size,
// overlapped, ?), then use the item from offset 0x11C (the download cache's
// own header). Both are answered from the pretend Xbox LIVE's system files
// (Xbox LIVE web\storage\system\<build>), with a zeroed header in front.

dword_result_t XdfGetItem_entry(lpstring_t name, lpvoid_t buffer, dword_t size,
                                lpvoid_t overlapped, dword_t unknown) {
  if (!name || !buffer) {
    return 0x80070057;  // E_INVALIDARG
  }
  std::filesystem::path host;
  const std::string file_name(
      xe::utf8::find_name_from_guest_path(name.value()));
  if (b360storage::SystemFilePath(file_name, nullptr, &host).empty()) {
    XELOGW("Basically360: XdfGetItem({}) - not in the system files", file_name);
    return 0x80070002;  // HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND)
  }
  std::ifstream in(host, std::ios::binary);
  std::vector<char> data((std::istreambuf_iterator<char>(in)),
                         std::istreambuf_iterator<char>());
  if (size < kXdfItemHeaderSize || data.size() > size - kXdfItemHeaderSize) {
    return 0x8007007A;  // HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER)
  }
  uint8_t* out = buffer.as<uint8_t*>();
  std::memset(out, 0, kXdfItemHeaderSize);
  std::memcpy(out + kXdfItemHeaderSize, data.data(), data.size());
  if (overlapped) {
    std::memset(overlapped, 0, 0x1C);
  }
  XELOGI("Basically360: XdfGetItem({}) - {} bytes from {}", file_name,
         data.size(), xe::path_to_utf8(host));
  return 0;
}
DECLARE_XAM_EXPORT1(XdfGetItem, kNone, kImplemented);

// XamVerifyXSignerSignature(buffer, size, payload_offset_ptr, kind, ?, ?):
// checks Microsoft's signature on a file fetched from Xbox LIVE
// (Dash.Search.xex checks its searchsettings.xml with it) and gives where the
// file's own bytes start after the signature. The pretend Xbox LIVE's files are
// the user's own and carry no signature: they're taken as they are, from their
// first byte (with no signature at all the search app would only take a file
// fetched over https://).
dword_result_t XamVerifyXSignerSignature_entry(lpvoid_t buffer, dword_t size,
                                               lpdword_t payload_offset_ptr,
                                               dword_t kind, dword_t unknown1,
                                               dword_t unknown2) {
  if (!buffer || !payload_offset_ptr) {
    return 0x80070057;  // E_INVALIDARG
  }
  *payload_offset_ptr = 0;
  XELOGI(
      "Basically360: XamVerifyXSignerSignature({} bytes, kind {}) - taken "
      "as it is",
      uint32_t(size), uint32_t(kind));
  return 0;  // S_OK
}
DECLARE_XAM_EXPORT1(XamVerifyXSignerSignature, kNone, kImplemented);

// 0x817F5898 XdfCancelRequest(overlapped, ...): requests here are finished
// at once, so there's never one to cancel.
dword_result_t XdfCancelRequest_entry(dword_t overlapped_ptr, dword_t unknown) {
  return 0;
}
DECLARE_XAM_EXPORT1(XdfCancelRequest, kNone, kStub);

// ---------------------------------------------------------------- reports

// 0x816E46A0 (web instrumentation: usage reports for Microsoft) - no report
// is ever made: the "no report" handle (-1), which the others ignore
// (0x816E3E68 returns at once for -1 or 0).
dword_result_t XamWebInstrumentationCreateReport_entry(dword_t a, dword_t b) {
  return 0xFFFFFFFF;
}
DECLARE_XAM_EXPORT1(XamWebInstrumentationCreateReport, kNone, kStub);

void XamWebInstrumentationSetUserVar_entry(dword_t report, dword_t a,
                                           dword_t b) {}
DECLARE_XAM_EXPORT1(XamWebInstrumentationSetUserVar, kNone, kStub);

dword_result_t XamWebInstrumentationSendReport_entry(dword_t report) {
  return 0;
}
DECLARE_XAM_EXPORT1(XamWebInstrumentationSendReport, kNone, kStub);

void XamWebInstrumentationDestroyReport_entry(dword_t report) {}
DECLARE_XAM_EXPORT1(XamWebInstrumentationDestroyReport, kNone, kStub);

// ---------------------------------------------------------------- fitness

// 0x8168F4E0: Kinect fitness started for a user (message 0xB0080).
dword_result_t XamFitnessInitialize_entry(lpvoid_t data) {
  if (!data) {
    return X_E_INVALIDARG;
  }
  return X_E_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamFitnessInitialize, kNone, kStub);

// 0x81698BF8: a 16-byte record ({size 0x10, ...}) of the body profile
// records - none.
dword_result_t XamFitnessClearBodyProfileRecords_entry(lpdword_t record) {
  if (!record) {
    return X_E_INVALIDARG;
  }
  if (record[0] != 0x10) {
    return static_cast<X_HRESULT>(0x8000FFFFL);
  }
  record[1] = 0;
  record[2] = 0;
  record[3] = 0;
  return X_E_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamFitnessClearBodyProfileRecords, kNone, kStub);

// ----------------------------------------------------------------------------
// The Guide's pages, asked for by the dashboard

// 0x816CAC60: whether one of the Guide's pages may open now, which it can't
// while another of the console's screens is up.
dword_result_t XamAppRequestLoadEx_entry(dword_t kind) {
  return b360::XamLleUiActive() ? 0 : 1;
}
DECLARE_XAM_EXPORT1(XamAppRequestLoadEx, kNone, kSketchy);

// 0x816CDD58: opens a page of the Guide's by its file name ("Guide.MP.Purchase
// .xex") with what it's to show, a counted string. The dashboards' stores do
// for their buttons that get or buy something.
dword_result_t XamAppLoad_entry(lpstring_t name, dword_t user_index,
                                lpvoid_t data, dword_t data_size, dword_t flags,
                                lpvoid_t overlapped) {
  constexpr uint32_t kCountedString = 0xFFFF0002;
  const std::string page = name ? name.value() : "";
  std::string arguments;
  if (data && data_size > 8) {
    const uint8_t* bytes = data.as<uint8_t*>();
    const uint32_t length =
        std::min(xe::load_and_swap<uint32_t>(bytes), uint32_t(data_size) - 8);
    if (xe::load_and_swap<uint32_t>(bytes + 4) == kCountedString) {
      arguments.assign(reinterpret_cast<const char*>(bytes + 8), length);
      arguments.resize(std::strlen(arguments.c_str()));
    }
  }
  XELOGI("XamAppLoad: {} ({})", page, arguments);
  // Never the page itself: it's Microsoft's payment page.
  if (utf8::lower_ascii(page) == "guide.mp.purchase.xex" &&
      b360catalog::Get(arguments)) {
    return X_ERROR_SUCCESS;
  }
  return X_ERROR_FUNCTION_FAILED;
}
DECLARE_XAM_EXPORT1(XamAppLoad, kNone, kSketchy);

}  // namespace xam
}  // namespace kernel
}  // namespace xe

DECLARE_XAM_EMPTY_REGISTER_EXPORTS(B360System);

/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2025 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <map>
#include <optional>
#include <ranges>
#include <string>
#include <thread>

#include "xenia/base/logging.h"
#include "xenia/base/threading.h"
#include "xenia/emulator.h"
#include "xenia/hid/input_system.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/title_id_utils.h"
#include "xenia/kernel/util/shim_utils.h"
#include "xenia/kernel/xam/b360_bridge.h"
#include "xenia/kernel/xam/b360_xamlle.h"
#include "xenia/kernel/xam/stats_store.h"
#include "xenia/kernel/xam/user_profile.h"
#include "xenia/kernel/xam/user_settings.h"
#include "xenia/kernel/xam/xam_private.h"
#include "xenia/kernel/xenumerator.h"
#include "xenia/xbox.h"

#include "third_party/stb/stb_image.h"

DECLARE_int32(user_language);
DECLARE_int32(user_country);
DECLARE_bool(xam_signin_live);
DECLARE_bool(b360_local_live);

namespace xe {
namespace kernel {
namespace xam {

X_HRESULT_result_t XamUserGetXUID_entry(dword_t user_index, dword_t type_mask,
                                        lpqword_t xuid_ptr) {
  assert_true(type_mask == 1 || type_mask == 2 || type_mask == 3 ||
              type_mask == 4 || type_mask == 7);
  if (!xuid_ptr) {
    return X_E_INVALIDARG;
  }

  *xuid_ptr = 0;

  if (user_index >= XUserMaxUserCount) {
    return X_E_INVALIDARG;
  }

  if (!kernel_state()->xam_state()->IsUserSignedIn(user_index)) {
    return X_E_NO_SUCH_USER;
  }

  const auto& user_profile =
      kernel_state()->xam_state()->GetUserProfile(user_index);

  uint32_t result = X_E_NO_SUCH_USER;
  uint64_t xuid = 0;

  auto type = user_profile->type() & type_mask;
  if (type & (2 | 4)) {
    // maybe online profile?
    xuid = user_profile->xuid();
    // Basically360: the dashboard asking for the online XUID (type 2) of a
    // profile signed in to the pretend Xbox LIVE gets its 0009... one, as a
    // console's xam gives. NXE, Kinect and Blades check its top bits: an
    // offline (E0...) XUID is a local profile, shown as "Disconnected".
    // The Avatar Editor's Avatar Store stays shut without one, too. Games keep
    // the offline one they've always had.
    if ((type & 2) && cvars::b360_local_live &&
        (kernel_state()->title_id() == kDashboardID ||
         kernel_state()->title_id() == kAvatarEditorID) &&
        user_profile->IsLiveEnabled() && user_profile->signin_state() == 2 &&
        user_profile->GetOnlineXUID()) {
      xuid = user_profile->GetOnlineXUID();
    }
    result = X_E_SUCCESS;
  } else if (type & 1) {
    // maybe offline profile?
    xuid = user_profile->xuid();
    result = X_E_SUCCESS;
  }
  *xuid_ptr = xuid;
  return result;
}
DECLARE_XAM_EXPORT1(XamUserGetXUID, kUserProfiles, kImplemented);

dword_result_t XamUserGetIndexFromXUID_entry(qword_t xuid, dword_t flags,
                                             lpdword_t index) {
  if (!index) {
    return X_E_INVALIDARG;
  }

  const uint8_t user_index = kernel_state()
                                 ->xam_state()
                                 ->profile_manager()
                                 ->GetUserIndexAssignedToProfile(xuid);

  if (user_index == XUserIndexAny) {
    return X_E_NO_SUCH_USER;
  }

  *index = user_index;

  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamUserGetIndexFromXUID, kUserProfiles, kImplemented);

dword_result_t XamUserGetSigninState_entry(dword_t user_index) {
  uint32_t signin_state = 0;
  if (user_index >= XUserMaxUserCount) {
    return signin_state;
  }

  if (kernel_state()->xam_state()->IsUserSignedIn(user_index)) {
    const auto& user_profile =
        kernel_state()->xam_state()->GetUserProfile(user_index);
    signin_state = user_profile->signin_state();
  }
  return signin_state;
}
DECLARE_XAM_EXPORT2(XamUserGetSigninState, kUserProfiles, kImplemented,
                    kHighFrequency);

X_HRESULT_result_t XamUserGetSigninInfo_entry(
    dword_t user_index, dword_t flags, pointer_t<X_USER_SIGNIN_INFO> info) {
  if (!info) {
    return X_E_INVALIDARG;
  }

  info.Zero();

  if (user_index >= XUserMaxUserCount) {
    return X_E_INVALIDARG;
  }

  if (!kernel_state()->xam_state()->IsUserSignedIn(user_index)) {
    return X_E_NO_SUCH_USER;
  }

  const auto& user_profile =
      kernel_state()->xam_state()->GetUserProfile(user_index);

  xe::string_util::copy_truncating(info->name, user_profile->name(),
                                   xe::countof(info->name));

  if (!flags || flags & X_USER_GET_SIGNIN_INFO_OFFLINE_XUID_ONLY) {
    info->xuid = user_profile->xuid();
  } else if (flags & X_USER_GET_SIGNIN_INFO_ONLINE_XUID_ONLY) {
    // Basically360: a Live profile's online XUID (the console's dashboard
    // asks for it)
    info->xuid = user_profile->GetOnlineXUID();
  }
  if (user_profile->IsLiveEnabled()) {
    info->flags = 1;  // XUSER_INFO_FLAG_LIVE_ENABLED
  }

  info->signin_state = user_profile->signin_state();
  return X_E_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamUserGetSigninInfo, kUserProfiles, kImplemented);

dword_result_t XamUserGetName_entry(dword_t user_index, dword_t buffer,
                                    dword_t buffer_len) {
  // Based on XAM only first byte is cleared on failure.
  if (user_index >= XUserMaxUserCount) {
    kernel_memory()->Zero(buffer, 1);
    return X_ERROR_INVALID_PARAMETER;
  }

  if (!kernel_state()->xam_state()->IsUserSignedIn(user_index)) {
    kernel_memory()->Zero(buffer, 1);
    return X_ERROR_NO_SUCH_USER;
  }

  const auto& user_profile =
      kernel_state()->xam_state()->GetUserProfile(user_index);

  // Because name is always limited to 15 characters we can assume length will
  // never exceed that limit.
  const auto& user_name = user_profile->name();

  // buffer_len includes null-terminator. user_name does not.
  const uint32_t bytes_to_copy = std::min(
      buffer_len.value(), static_cast<uint32_t>(user_name.length()) + 1);

  char* str_buffer = kernel_memory()->TranslateVirtual<char*>(buffer);
  xe::string_util::copy_truncating(str_buffer, user_name, bytes_to_copy);
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamUserGetName, kUserProfiles, kImplemented);

dword_result_t XamUserGetGamerTag_entry(dword_t user_index, dword_t buffer,
                                        dword_t buffer_len) {
  if (!buffer || buffer_len < 16) {
    return X_E_INVALIDARG;
  }

  if (user_index >= XUserMaxUserCount) {
    return X_E_INVALIDARG;
  }

  if (!kernel_state()->xam_state()->IsUserSignedIn(user_index)) {
    return X_E_NO_SUCH_USER;
  }

  const auto& user_profile =
      kernel_state()->xam_state()->GetUserProfile(user_index);
  auto user_name = xe::to_utf16(user_profile->name());

  char16_t* str_buffer = kernel_memory()->TranslateVirtual<char16_t*>(buffer);

  xe::string_util::copy_and_swap_truncating(
      str_buffer, user_name, std::min(buffer_len.value(), uint32_t(16)));
  return X_E_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamUserGetGamerTag, kUserProfiles, kImplemented);

namespace {

// Basically360 (b360_local_live): the gamer pictures of the friends
// Basically360 lists. The console's Guide asks for them in two ways: by the
// friend's XUID (its Friends page, XamReadTile), and by the picture key in the
// friend's settings (the gamer card on their profile and beside their messages,
// XamReadTileEx). The key made here is this "title" and the XUID:
constexpr uint32_t kFriendPictureTitle = 0x42333630;  // "B360"

// One of those friends (an online XUID that isn't anyone's signed in here).
bool IsDashboardFriend(uint64_t xuid) {
  if (!cvars::b360_local_live || (xuid >> 48) != 0x0009) {
    return false;
  }
  const auto xam_state = kernel_state()->xam_state();
  return !xam_state->GetUserProfile(xuid) &&
         !xam_state->GetUserProfileLive(xuid);
}

// A profile settings request that a friend's picture key is part of. Nothing
// else is known of friends: other requests for them fail as they always have.
bool WantsFriendPictureKey(uint32_t xuid_count, const be<uint64_t>* xuids,
                           uint32_t setting_count,
                           const be<uint32_t>* setting_ids) {
  constexpr auto kPictureKey =
      static_cast<uint32_t>(UserSettingId::XPROFILE_GAMERCARD_PICTURE_KEY);
  return std::find(setting_ids, setting_ids + setting_count, kPictureKey) !=
             setting_ids + setting_count &&
         std::any_of(xuids, xuids + xuid_count,
                     [](uint64_t xuid) { return IsDashboardFriend(xuid); });
}

// The settings of several users by XUID, friends among them: each user's
// settings after the one's before. A setting without a value has its default,
// as the console gives it.
void ReadSettingsWithFriends(uint32_t title_id, uint32_t xuid_count,
                             const be<uint64_t>* xuids, uint32_t setting_count,
                             const be<uint32_t>* setting_ids,
                             X_USER_READ_PROFILE_SETTINGS* out_header) {
  const uint32_t count = xuid_count * setting_count;
  auto out_setting = reinterpret_cast<X_USER_PROFILE_SETTING*>(&out_header[1]);
  out_header->setting_count = count;
  out_header->settings_ptr =
      kernel_state()->memory()->HostToGuestVirtual(out_setting);
  uint32_t data_ptr =
      out_header->settings_ptr + count * sizeof(X_USER_PROFILE_SETTING);
  std::fill_n(out_setting, count, X_USER_PROFILE_SETTING{});

  for (uint32_t i = 0; i < xuid_count; ++i) {
    const uint64_t xuid = xuids[i];
    const auto user = kernel_state()->xam_state()->GetUserProfile(xuid);
    const bool is_friend = IsDashboardFriend(xuid);
    for (uint32_t n = 0; n < setting_count; ++n, ++out_setting) {
      const uint32_t setting_id = setting_ids[n];
      out_setting->xuid = xuid;
      out_setting->setting_id = setting_id;
      if (!UserSetting::is_setting_valid(setting_id)) {
        continue;
      }
      if (user) {
        kernel_state()->xam_state()->user_tracker()->GetUserSetting(
            user->xuid(), title_id, setting_id, out_setting, data_ptr);
        continue;
      }
      std::optional<UserSetting> setting;
      if (is_friend &&
          setting_id == static_cast<uint32_t>(
                            UserSettingId::XPROFILE_GAMERCARD_PICTURE_KEY)) {
        const std::u16string key = xe::to_utf16(
            fmt::format("{:08x}{:016x}", kFriendPictureTitle, xuid));
        setting.emplace(UserSettingId::XPROFILE_GAMERCARD_PICTURE_KEY,
                        string_util::read_u16string_and_swap(key.c_str()));
      } else {
        setting = UserSetting::GetDefaultSetting(setting_id);
      }
      if (setting) {
        out_setting->source = setting->get_setting_source();
        setting->WriteToGuest(out_setting, data_ptr);
      }
    }
  }
}

}  // namespace

// https://github.com/oukiar/freestyledash/blob/master/Freestyle/Tools/Generic/xboxtools.cpp
uint32_t XamUserReadProfileSettingsEx(
    uint32_t title_id, uint32_t user_index, uint32_t xuid_count,
    be<uint64_t>* xuids, uint32_t setting_count, be<uint32_t>* setting_ids,
    uint32_t unused, be<uint32_t>* buffer_size_ptr, uint8_t* buffer,
    lpvoid_t overlapped_ptr) {
  // must have at least 1 to 32 settings
  if (setting_count < 1 || setting_count > 32) {
    return X_ERROR_INVALID_PARAMETER;
  }

  // buffer size pointer must be valid
  if (!buffer_size_ptr) {
    return X_ERROR_INVALID_PARAMETER;
  }

  // if buffer size is non-zero, buffer pointer must be valid
  auto buffer_size = static_cast<uint32_t>(*buffer_size_ptr);
  if (buffer_size && !buffer) {
    return X_ERROR_INVALID_PARAMETER;
  }

  uint32_t needed_header_size = 0;
  uint32_t needed_data_size = 0;
  for (uint32_t i = 0; i < setting_count; ++i) {
    needed_header_size += sizeof(X_USER_PROFILE_SETTING);
    AttributeKey setting_key;
    setting_key.value = static_cast<uint32_t>(setting_ids[i]);
    switch (static_cast<X_USER_DATA_TYPE>(setting_key.type)) {
      case X_USER_DATA_TYPE::WSTRING:
      case X_USER_DATA_TYPE::BINARY:
        needed_data_size += setting_key.size;
        break;
      default:
        break;
    }
  }
  if (xuids) {
    needed_header_size *= xuid_count;
    needed_data_size *= xuid_count;
  }
  needed_header_size += sizeof(X_USER_READ_PROFILE_SETTINGS);

  uint32_t needed_size = needed_header_size + needed_data_size;
  if (!buffer || buffer_size < needed_size) {
    if (!buffer_size) {
      *buffer_size_ptr = needed_size;
    }
    return X_ERROR_INSUFFICIENT_BUFFER;
  }

  auto run = [=](uint32_t& extended_error, uint32_t& length) {
    extended_error = 0;
    length = 0;

    // An XUID array with no XUIDs or more than 16 fails after the buffer size
    // check.
    if (xuids && (!xuid_count || xuid_count > 16)) {
      extended_error = X_E_INVALIDARG;
      return X_ERROR_FUNCTION_FAILED;
    }

    if (xuids &&
        WantsFriendPictureKey(xuid_count, xuids, setting_count, setting_ids)) {
      ReadSettingsWithFriends(
          title_id ? title_id : kernel_state()->title_id(), xuid_count, xuids,
          setting_count, setting_ids,
          reinterpret_cast<X_USER_READ_PROFILE_SETTINGS*>(buffer));
      return X_ERROR_SUCCESS;
    }

    auto user_profile = kernel_state()->xam_state()->GetUserProfile(user_index);

    if (!user_profile && !xuids) {
      extended_error = X_E_NO_SUCH_USER;
      return X_ERROR_FUNCTION_FAILED;
    }

    if (xuids) {
      uint64_t user_xuid = static_cast<uint64_t>(xuids[0]);
      if (!kernel_state()->xam_state()->IsUserSignedIn(user_xuid)) {
        extended_error = X_E_NO_SUCH_USER;
        return X_ERROR_FUNCTION_FAILED;
      }
      user_profile = kernel_state()->xam_state()->GetUserProfile(user_xuid);
    }

    if (!user_profile) {
      extended_error = X_E_NO_SUCH_USER;
      return X_ERROR_FUNCTION_FAILED;
    }

    auto out_header = reinterpret_cast<X_USER_READ_PROFILE_SETTINGS*>(buffer);
    auto out_setting =
        reinterpret_cast<X_USER_PROFILE_SETTING*>(&out_header[1]);
    out_header->setting_count = static_cast<uint32_t>(setting_count);
    out_header->settings_ptr =
        kernel_state()->memory()->HostToGuestVirtual(out_setting);

    uint32_t additional_data_buffer_ptr =
        out_header->settings_ptr +
        (setting_count * sizeof(X_USER_PROFILE_SETTING));

    std::fill_n(out_setting, setting_count, X_USER_PROFILE_SETTING{});

    for (uint32_t n = 0; n < setting_count; ++n) {
      const uint32_t setting_id = setting_ids[n];
      if (!UserSetting::is_setting_valid(setting_id)) {
        if (setting_id != 0) {
          XELOGE(
              "xeXamUserReadProfileSettingsEx requested unimplemented setting "
              "{:08X}",
              setting_id);
        }
        --out_header->setting_count;
        continue;
      }

      const bool is_valid =
          kernel_state()->xam_state()->user_tracker()->GetUserSetting(
              user_profile->xuid(),
              title_id ? title_id : kernel_state()->title_id(), setting_id,
              out_setting, additional_data_buffer_ptr);

      if (is_valid) {
        if (xuids) {
          out_setting->xuid = user_profile->xuid();
        } else {
          out_setting->xuid = -1;
          out_setting->user_index = user_index;
        }
      }
      ++out_setting;
    }

    extended_error = X_HRESULT_FROM_WIN32(X_STATUS_SUCCESS);
    length = 0;
    return X_STATUS_SUCCESS;
  };

  if (!overlapped_ptr) {
    uint32_t extended_error, length;
    return run(extended_error, length);
  }

  kernel_state()->CompleteOverlappedDeferredEx(run, overlapped_ptr);
  return X_ERROR_IO_PENDING;
}

dword_result_t XamUserReadProfileSettings_entry(
    dword_t title_id, dword_t user_index, dword_t xuid_count, lpqword_t xuids,
    dword_t setting_count, lpdword_t setting_ids, lpdword_t buffer_size_ptr,
    lpvoid_t buffer_ptr, lpvoid_t overlapped) {
  return XamUserReadProfileSettingsEx(title_id, user_index, xuid_count, xuids,
                                      setting_count, setting_ids, 0,
                                      buffer_size_ptr, buffer_ptr, overlapped);
}
DECLARE_XAM_EXPORT1(XamUserReadProfileSettings, kUserProfiles, kImplemented);

// xam 17559 (0x816B16A8): title, requesting user, xuid count, xuids, setting
// count (1-32), setting ids, flags, *results size, results, overlapped. The
// flags go into its XGI request (0xB000C) as they are; the size pointer is
// always the 8th argument (E_INVALIDARG without it). Basically360: Xenia took
// a nonzero 7th argument for the size pointer - the 360 dashboard's Social
// channel passes flags 6 when it reads its friends' gamer pictures, and the
// write to guest address 6 froze it.
dword_result_t XamUserReadProfileSettingsEx_entry(
    dword_t title_id, dword_t user_index, dword_t xuid_count, lpqword_t xuids,
    dword_t setting_count, lpdword_t setting_ids, dword_t flags,
    lpdword_t buffer_size_ptr, lpvoid_t buffer_ptr, lpvoid_t overlapped) {
  if (!buffer_size_ptr) {
    return X_ERROR_INVALID_PARAMETER;
  }
  return XamUserReadProfileSettingsEx(title_id, user_index, xuid_count, xuids,
                                      setting_count, setting_ids, 0,
                                      buffer_size_ptr, buffer_ptr, overlapped);
}
DECLARE_XAM_EXPORT1(XamUserReadProfileSettingsEx, kUserProfiles, kImplemented);

dword_result_t XamUserWriteProfileSettings_entry(
    dword_t title_id, dword_t user_index, dword_t setting_count,
    pointer_t<X_USER_PROFILE_SETTING> settings, lpvoid_t overlapped) {
  if (!setting_count || !settings) {
    return X_ERROR_INVALID_PARAMETER;
  }

  auto run = [=](uint32_t& extended_error, uint32_t& length) {
    bool was_avatar_setting_changed = false;
    const uint8_t user_index_bit = (1 << user_index) & 0xF;
    // Update and save settings.
    const auto& user_profile =
        kernel_state()->xam_state()->GetUserProfile(user_index);

    // Skip writing data about users with id != 0 they're not supported
    if (!user_profile) {
      extended_error = X_HRESULT_FROM_WIN32(X_ERROR_NO_SUCH_USER);
      length = 0;
      return X_ERROR_NO_SUCH_USER;
    }

    for (uint32_t n = 0; n < setting_count; ++n) {
      const UserSetting setting = UserSetting(&settings[n]);
      if (setting.get_setting_id() ==
          static_cast<uint32_t>(
              UserSettingId::XPROFILE_GAMERCARD_AVATAR_INFO_1)) {
        was_avatar_setting_changed = true;
      }

      if (!setting.is_valid_type()) {
        continue;
      }

      kernel_state()->xam_state()->user_tracker()->UpsertSetting(
          user_profile->xuid(), title_id, &setting);
    }

    kernel_state()->BroadcastNotification(
        kXNotificationSystemProfileSettingChanged, user_index_bit);
    if (was_avatar_setting_changed) {
      kernel_state()->BroadcastNotification(kXNotificationSystemAvatarChanged,
                                            user_index_bit);
    }

    extended_error = X_HRESULT_FROM_WIN32(X_STATUS_SUCCESS);
    length = 0;
    return X_STATUS_SUCCESS;
  };

  if (!overlapped) {
    uint32_t extended_error, length;
    return run(extended_error, length);
  }

  kernel_state()->CompleteOverlappedDeferredEx(run, overlapped);
  return X_ERROR_IO_PENDING;
}
DECLARE_XAM_EXPORT1(XamUserWriteProfileSettings, kUserProfiles, kImplemented);

dword_result_t XamUserCheckPrivilege_entry(dword_t user_index, dword_t mask,
                                           lpdword_t out_value) {
  if (user_index == XUserIndexAny) {
    for (uint8_t i = 0; i < XUserMaxUserCount; ++i) {
      const auto result = XamUserCheckPrivilege_entry(i, mask, out_value);
      if (result != X_ERROR_NO_SUCH_USER) {
        if (!cvars::xam_signin_live) {
          *out_value = 0;
        }
        return result;
      }
    }
    *out_value = 0;
    return X_ERROR_NO_SUCH_USER;
  }

  if (user_index >= XUserMaxUserCount) {
    return X_ERROR_INVALID_PARAMETER;
  }

  if (!kernel_state()->xam_state()->IsUserSignedIn(user_index)) {
    return X_ERROR_NO_SUCH_USER;
  }

  if (kernel_state()->xam_state()->GetUserProfile(user_index)->signin_state() !=
      static_cast<uint32_t>(SignInState::SignedInToLive)) {
    *out_value = 0;
    return X_ERROR_NOT_LOGGED_ON;
  }

  // If we deny everything, games should hopefully not try to do stuff.
  // Basically360: with --xam_signin_live the profile is presented as a Live
  // account in good standing, so grant what is asked for.
  *out_value = cvars::xam_signin_live ? 1 : 0;
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamUserCheckPrivilege, kUserProfiles, kStub);

dword_result_t XamUserContentRestrictionGetFlags_entry(dword_t user_index,
                                                       lpdword_t out_flags) {
  if (user_index >= XUserMaxUserCount && user_index != XUserIndexAny) {
    return X_ERROR_INVALID_PARAMETER;
  }

  if (!kernel_state()->xam_state()->IsUserSignedIn(user_index)) {
    return X_ERROR_NO_SUCH_USER;
  }

  // No restrictions?
  *out_flags = 0;
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamUserContentRestrictionGetFlags, kUserProfiles, kStub);

dword_result_t XamUserContentRestrictionGetRating_entry(dword_t user_index,
                                                        dword_t content_type,
                                                        lpdword_t out_unk2,
                                                        lpdword_t out_unk3) {
  // Content type 0 has no rating, even for an empty slot
  if (!content_type) {
    return X_ERROR_NOT_FOUND;
  }

  if (!kernel_state()->xam_state()->IsUserSignedIn(user_index)) {
    return X_ERROR_NO_SUCH_USER;
  }

  // Some games have special case paths for 3F that differ from the failure
  // path, so my guess is that's 'don't care'.
  *out_unk2 = 0x3F;
  *out_unk3 = 0;
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamUserContentRestrictionGetRating, kUserProfiles, kStub);

dword_result_t XamUserContentRestrictionCheckAccess_entry(
    dword_t user_index, dword_t unk1, dword_t content_type, dword_t unk3,
    dword_t unk4, lpdword_t out_unk5, dword_t overlapped_ptr) {
  *out_unk5 = 1;

  // Content type 0 completes synchronously even with an overlapped, which is
  // left untouched
  if (overlapped_ptr && content_type) {
    // TODO(benvanik): does this need the access arg on it?
    kernel_state()->CompleteOverlappedImmediate(overlapped_ptr,
                                                X_ERROR_SUCCESS);
    return X_ERROR_IO_PENDING;
  }

  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamUserContentRestrictionCheckAccess, kUserProfiles, kStub);

dword_result_t XamUserIsOnlineEnabled_entry(dword_t user_index) {
  if (user_index >= XUserMaxUserCount) {
    return 0;
  }

  if (!kernel_state()->xam_state()->IsUserSignedIn(user_index)) {
    return 0;
  }

  return kernel_state()
      ->xam_state()
      ->GetUserProfile(user_index)
      ->IsLiveEnabled();
}
DECLARE_XAM_EXPORT1(XamUserIsOnlineEnabled, kUserProfiles, kImplemented);

dword_result_t XamUserGetMembershipTier_entry(dword_t user_index) {
  if (user_index >= XUserMaxUserCount) {
    return X_XAMACCOUNTINFO::AccountSubscriptionTier::kSubscriptionTierNone;
  }

  if (!kernel_state()->xam_state()->IsUserSignedIn(user_index)) {
    return X_XAMACCOUNTINFO::AccountSubscriptionTier::kSubscriptionTierNone;
  }

  return kernel_state()
      ->xam_state()
      ->GetUserProfile(user_index)
      ->GetSubscriptionTier();
}
DECLARE_XAM_EXPORT1(XamUserGetMembershipTier, kUserProfiles, kImplemented);

dword_result_t XamUserGetMembershipTierFromXUID_entry(qword_t xuid) {
  auto profile = kernel_state()->xam_state()->GetUserProfile(xuid);
  if (!profile && xuid != 0) {
    // Basically360: the dashboards are handed the profile's online XUID
    // (pretend Xbox LIVE), and Kinect dashboards ask for the tier with it
    // (EcoLiveTier: Friends channel, Gold offers). Match it too, or the
    // dashboard thinks the profile has no Xbox LIVE membership.
    profile = kernel_state()->xam_state()->GetUserProfileLive(xuid);
  }
  if (!profile) {
    return X_XAMACCOUNTINFO::AccountSubscriptionTier::kSubscriptionTierNone;
  }

  return profile->GetSubscriptionTier();
}
DECLARE_XAM_EXPORT1(XamUserGetMembershipTierFromXUID, kUserProfiles,
                    kImplemented);

dword_result_t XamUserAreUsersFriends_entry(
    dword_t user_index, lpqword_t xuids_ptr, dword_t xuids_count,
    lpdword_t are_friends_ptr, pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  X_RESULT result = X_ERROR_SUCCESS;
  bool are_friends = false;

  // 415607D2 provides are_friends_ptr and overlapped_ptr possibly a bug?
  assert_true(!overlapped_ptr);

  if (are_friends_ptr) {
    *are_friends_ptr = 0;
  }

  if (user_index >= XUserMaxUserCount) {
    result = X_ERROR_INVALID_PARAMETER;
  } else {
    if (kernel_state()->xam_state()->IsUserSignedIn(user_index)) {
      const auto& user_profile =
          kernel_state()->xam_state()->GetUserProfile(user_index);

      // Check if we are signed into live
      if (user_profile->signin_state() != 2) {
        result = X_ERROR_NOT_LOGGED_ON;
      } else {
        // No friends!
        are_friends = true;
        result = X_ERROR_SUCCESS;
      }
    } else {
      result = X_ERROR_NO_SUCH_USER;
    }
  }

  if (overlapped_ptr) {
    assert_true(!are_friends_ptr);
    kernel_state()->CompleteOverlappedImmediateEx(
        overlapped_ptr,
        result == X_ERROR_SUCCESS ? X_ERROR_SUCCESS : X_ERROR_FUNCTION_FAILED,
        X_HRESULT_FROM_WIN32(result), are_friends);

    return X_ERROR_SUCCESS;
  }

  if (!overlapped_ptr && are_friends_ptr) {
    *are_friends_ptr = are_friends;
  }

  return result;
}
DECLARE_XAM_EXPORT1(XamUserAreUsersFriends, kUserProfiles, kSketchy);

dword_result_t XamUserCreateAchievementEnumerator_entry(
    dword_t title_id, dword_t user_index, qword_t xuid, dword_t flags,
    dword_t offset, dword_t count, lpdword_t buffer_size_ptr,
    lpdword_t handle_ptr) {
  if (!count || !buffer_size_ptr || !handle_ptr) {
    return X_ERROR_INVALID_PARAMETER;
  }

  if (user_index >= XUserMaxUserCount) {
    return X_ERROR_INVALID_PARAMETER;
  }

  size_t entry_size = sizeof(X_ACHIEVEMENT_DETAILS);
  if (flags & 7) {
    entry_size += X_ACHIEVEMENT_DETAILS::kStringBufferSize;
  }

  *buffer_size_ptr = static_cast<uint32_t>(entry_size * count);

  auto e = object_ref<XAchievementEnumerator>(
      new XAchievementEnumerator(kernel_state(), count, offset, flags));
  auto result = e->Initialize(user_index, 0xFB, 0xB000A, 0xB000B, 0);
  if (XFAILED(result)) {
    return result;
  }

  const auto user = kernel_state()->xam_state()->GetUserProfile(user_index);
  if (!user) {
    return X_ERROR_INVALID_PARAMETER;
  }

  uint64_t requester_xuid = user->xuid();
  if (xuid) {
    requester_xuid = xuid;
  }

  const uint32_t title_id_ =
      title_id ? static_cast<uint32_t>(title_id) : kernel_state()->title_id();

  const auto user_title_achievements =
      kernel_state()->achievement_manager()->GetTitleAchievements(
          requester_xuid, title_id_);

  for (const auto& entry : user_title_achievements) {
    auto unlock_time = X_FILETIME();
    if (entry.IsUnlocked() && entry.unlock_time.is_valid()) {
      unlock_time = entry.unlock_time;
    }

    auto item = AchievementDetails(
        entry.achievement_id, entry.achievement_name.c_str(),
        entry.unlocked_description.c_str(), entry.locked_description.c_str(),
        entry.image_id, entry.gamerscore, unlock_time, entry.flags);

    e->AppendItem(item);
  }

  *handle_ptr = e->handle();
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamUserCreateAchievementEnumerator, kUserProfiles,
                    kSketchy);

// Basically360: a title's avatar awards, earned or not (the Avatar Editor's
// Awards, and the console's xam for the wardrobe - which takes nothing of the
// user's, bought items neither, when this fails).
dword_result_t XamUserCreateAvatarAssetEnumerator_entry(
    dword_t user_index, dword_t title_id, qword_t xuid, dword_t flags,
    dword_t offset, dword_t count, lpdword_t buffer_size_ptr,
    lpdword_t handle_ptr) {
  if (user_index >= XUserMaxUserCount || !count || !buffer_size_ptr ||
      !handle_ptr) {
    return X_ERROR_INVALID_PARAMETER;
  }
  const auto user = kernel_state()->xam_state()->GetUserProfile(user_index);
  if (!user) {
    return X_ERROR_FUNCTION_FAILED;
  }
  auto e = object_ref<XAvatarAssetEnumerator>(
      new XAvatarAssetEnumerator(kernel_state(), count, offset, flags));
  const auto result = e->Initialize(user_index, 0xFB, 0xB0070, 0xB000B, 0);
  if (XFAILED(result)) {
    return result;
  }
  constexpr uint32_t kColourable = 0x1, kShowUnachieved = 0x8;
  for (auto& award : user->GetAvatarAwards(
           title_id ? uint32_t(title_id) : kernel_state()->title_id())) {
    XAvatarAssetEnumerator::Item item;
    item.info.award_id = uint32_t(award.info->award_id);
    std::memcpy(item.info.asset_id, &award.info->clothing_type,
                sizeof(item.info.asset_id));
    item.info.image_id = award.info->image_id;
    item.info.unlock_time_high = award.info->unlock_time_high;
    item.info.unlock_time_low = award.info->unlock_time_low;
    item.info.flags =
        (award.info->flags & uint32_t(AchievementFlags::kAchieved)) |
        kShowUnachieved | (award.info->colorizable ? kColourable : 0);
    item.info.sub_category = award.info->sub_category;
    item.name = std::move(award.name);
    item.description = std::move(award.description);
    item.unachieved = std::move(award.unachieved);
    e->AppendItem(std::move(item));
  }
  *buffer_size_ptr =
      uint32_t(XAvatarAssetEnumerator::ItemSize(flags) * uint32_t(count));
  *handle_ptr = e->handle();
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamUserCreateAvatarAssetEnumerator, kUserProfiles,
                    kImplemented);

dword_result_t XamUserCreateTitlesPlayedEnumerator_entry(
    dword_t title_id, dword_t user_index, qword_t xuid, dword_t starting_index,
    dword_t game_count, lpdword_t buffer_size_ptr, lpdword_t handle_ptr) {
  if (user_index >= XUserMaxUserCount || !game_count || !buffer_size_ptr ||
      !handle_ptr) {
    return X_ERROR_INVALID_PARAMETER;
  }

  const auto user = kernel_state()->xam_state()->GetUserProfile(user_index);
  if (!user) {
    return X_ERROR_FUNCTION_FAILED;
  }

  uint64_t requester_xuid = user->xuid();
  if (xuid) {
    requester_xuid = xuid;
  }

  *buffer_size_ptr = game_count * sizeof(XTitleEnumerator::XTITLE_PLAYED);

  auto e = object_ref<XTitleEnumerator>(
      new XTitleEnumerator(kernel_state(), game_count, starting_index));

  auto result =
      e->Initialize(user_index, 0xFB, 0xB0050, 0xB000B, 0, 0x28, nullptr);

  if (XFAILED(result)) {
    return result;
  }

  const auto user_titles =
      kernel_state()->xam_state()->user_tracker()->GetPlayedTitles(
          requester_xuid);

  for (const auto& title : user_titles) {
    e->AppendItem(title);
  }

  *handle_ptr = e->handle();
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamUserCreateTitlesPlayedEnumerator, kUserProfiles, kStub);

// Basically360: the friend a picture key made by ReadSettingsWithFriends is of;
// 0 for any other key.
static uint64_t FriendOfPictureKey(const X_USER_DATA* key) {
  constexpr size_t kKeyLength = sizeof(GamerPictureKey);
  if (!key || key->type != X_USER_DATA_TYPE::WSTRING ||
      !key->data.unicode.ptr ||
      key->data.unicode.size < kKeyLength * sizeof(char16_t)) {
    return 0;
  }
  const auto text = kernel_memory()->TranslateVirtual<const be<uint16_t>*>(
      key->data.unicode.ptr);
  std::string digits;
  for (size_t i = 0; i < kKeyLength; ++i) {
    const uint16_t c = text[i];
    if (c > 0x7F || !std::isxdigit(static_cast<unsigned char>(c))) {
      return 0;
    }
    digits.push_back(static_cast<char>(c));
  }
  if (std::strtoul(digits.substr(0, 8).c_str(), nullptr, 16) !=
      kFriendPictureTitle) {
    return 0;
  }
  const uint64_t xuid = std::strtoull(digits.c_str() + 8, nullptr, 16);
  return IsDashboardFriend(xuid) ? xuid : 0;
}

// Basically360: a friend's gamer picture (64 x 64, or 32 x 32 when small) into
// a tile request's buffer.
static uint32_t ReadFriendTile(uint64_t xuid, bool small_tile,
                               lpdword_t output_ptr, lpdword_t buffer_size_ptr,
                               pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  if (!buffer_size_ptr) {
    return X_ERROR_INVALID_PARAMETER;
  }

  const uint32_t buffer_size = *buffer_size_ptr;
  auto run = [=](uint32_t& extended_error, uint32_t& length) -> X_RESULT {
    const auto picture = b360::FriendPicture(xuid, small_tile ? 32 : 64);
    X_RESULT result = X_ERROR_SUCCESS;
    if (picture.empty()) {
      result = X_ERROR_FILE_NOT_FOUND;
    } else if (!output_ptr || buffer_size < picture.size()) {
      result = X_ERROR_INSUFFICIENT_BUFFER;
    } else {
      std::memcpy(output_ptr, picture.data(), picture.size());
    }
    *buffer_size_ptr = static_cast<uint32_t>(picture.size());
    XELOGD("Basically360: picture of friend {:016X} -> {} bytes ({:08X})", xuid,
           picture.size(), result);
    extended_error = X_HRESULT_FROM_WIN32(result);
    length = 0;
    return result;
  };

  if (!overlapped_ptr) {
    uint32_t extended_error, length;
    return run(extended_error, length);
  }

  kernel_state()->CompleteOverlappedDeferredEx(run, overlapped_ptr);
  return X_ERROR_IO_PENDING;
}

dword_result_t XamReadTile_entry(dword_t tile_type, dword_t title_id,
                                 qword_t item_id, dword_t user_index,
                                 lpdword_t output_ptr,
                                 lpdword_t buffer_size_ptr,
                                 pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  // Basically360: a gamer picture by XUID (the Guide's Friends page). The user
  // index is only who asks: friends had the player's own picture.
  const auto type = static_cast<XTileType>(tile_type.value());
  if ((type == XTileType::kGamerTile || type == XTileType::kGamerTileSmall ||
       type == XTileType::kPersonalGamerTile ||
       type == XTileType::kPersonalGamerTileSmall) &&
      IsDashboardFriend(item_id)) {
    return ReadFriendTile(item_id,
                          type == XTileType::kGamerTileSmall ||
                              type == XTileType::kPersonalGamerTileSmall,
                          output_ptr, buffer_size_ptr, overlapped_ptr);
  }

  auto user = kernel_state()->xam_state()->GetUserProfile(user_index);
  if (!user) {
    user = kernel_state()->xam_state()->GetUserProfile(item_id);
    if (!user) {
      return X_ERROR_INVALID_PARAMETER;
    }
  }

  if (!buffer_size_ptr) {
    return X_ERROR_INVALID_PARAMETER;
  }

  auto run = [=](uint32_t& extended_error, uint32_t& length) {
    std::span<const uint8_t> tile =
        kernel_state()->xam_state()->user_tracker()->GetIcon(
            user->xuid(), title_id, static_cast<XTileType>(tile_type.value()),
            item_id);

    auto result = X_ERROR_SUCCESS;

    if (tile.empty()) {
      result = X_ERROR_FILE_NOT_FOUND;
    }

    *buffer_size_ptr = static_cast<uint32_t>(tile.size());

    if (output_ptr) {
      memcpy(output_ptr, tile.data(), tile.size());
    } else {
      result = X_ERROR_INSUFFICIENT_BUFFER;
    }

    extended_error = X_HRESULT_FROM_WIN32(result);
    length = 0;
    return result;
  };

  if (!overlapped_ptr) {
    uint32_t extended_error, length;
    return run(extended_error, length);
  }

  kernel_state()->CompleteOverlappedDeferredEx(run, overlapped_ptr);
  return X_ERROR_IO_PENDING;
}
DECLARE_XAM_EXPORT1(XamReadTile, kUserProfiles, kSketchy);

// xam 17559 (0x81670C00): the 5th argument asks for the small picture of a key,
// the 6th is that key (tile type kGamerTileByKey, the console's gamer card).
dword_result_t XamReadTileEx_entry(
    dword_t tile_type, dword_t game_id, qword_t item_id, dword_t offset,
    dword_t small_tile, pointer_t<X_USER_DATA> key_ptr, lpdword_t output_ptr,
    lpdword_t buffer_size_ptr, pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  if (static_cast<XTileType>(tile_type.value()) == XTileType::kGamerTileByKey) {
    const uint64_t xuid = FriendOfPictureKey(key_ptr);
    if (xuid) {
      return ReadFriendTile(xuid, small_tile != 0, output_ptr, buffer_size_ptr,
                            overlapped_ptr);
    }
  }
  return XamReadTile_entry(tile_type, game_id, item_id, offset, output_ptr,
                           buffer_size_ptr, overlapped_ptr);
}
DECLARE_XAM_EXPORT1(XamReadTileEx, kUserProfiles, kSketchy);

dword_result_t XamParseGamerTileKey_entry(pointer_t<X_USER_DATA> key_ptr,
                                          lpdword_t title_id_ptr,
                                          lpdword_t big_tile_id_ptr,
                                          lpdword_t small_tile_id_ptr) {
  if (!key_ptr) {
    return X_ERROR_INVALID_PARAMETER;
  }

  // A key that isn't a string, or isn't hex, succeeds without being parsed
  if (key_ptr->type != X_USER_DATA_TYPE::WSTRING) {
    return X_ERROR_SUCCESS;
  }

  if (key_ptr->data.unicode.size > 0x64) {
    return X_ERROR_INVALID_PARAMETER;
  }

  if (!key_ptr->data.unicode.ptr) {
    return X_ERROR_INVALID_PARAMETER;
  }

  const std::string tile_key = xe::to_utf8(string_util::read_u16string_and_swap(
      kernel_memory()->TranslateVirtual<const char16_t*>(
          key_ptr->data.unicode.ptr)));

  if (tile_key.empty() || tile_key.size() != sizeof(GamerPictureKey)) {
    return X_ERROR_INVALID_PARAMETER;
  }

  const bool is_valid_hex_string = std::ranges::all_of(
      tile_key, [](unsigned char c) { return std::isxdigit(c); });

  if (!is_valid_hex_string) {
    return X_ERROR_SUCCESS;
  }

  const GamerPictureKey* gamer_picture_key =
      reinterpret_cast<const GamerPictureKey*>(tile_key.data());

  if (title_id_ptr) {
    *title_id_ptr = gamer_picture_key->GetTitleId();
  }

  if (big_tile_id_ptr) {
    *big_tile_id_ptr = gamer_picture_key->GetBigTileId();
  }

  if (small_tile_id_ptr) {
    *small_tile_id_ptr = gamer_picture_key->GetSmallTileId();
  }

  bool is_from_dash = false;
  bool is_avatar = false;
  bool is_custom = false;

  if (title_id_ptr) {
    is_from_dash = IsGamerPictureFromDash(*title_id_ptr);
    is_avatar = IsGamerPictureAvatar(*title_id_ptr);
    is_custom = IsGamerPictureCustom(*title_id_ptr);
  }

  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamParseGamerTileKey, kUserProfiles, kImplemented);

dword_result_t XamReadTileToTexture_entry(dword_t tile_type, dword_t title_id,
                                          qword_t tile_id, dword_t user_index,
                                          lpvoid_t buffer_ptr, dword_t stride,
                                          dword_t tile_height,
                                          dword_t overlapped_ptr) {
  if (!buffer_ptr) {
    return X_ERROR_INVALID_PARAMETER;
  }

  size_t buffer_size = size_t(stride) * size_t(tile_height);

  auto user = kernel_state()->xam_state()->GetUserProfile(user_index);
  if (!user) {
    return X_ERROR_INVALID_PARAMETER;
  }

  std::span<const uint8_t> tile =
      kernel_state()->xam_state()->user_tracker()->GetIcon(
          user->xuid(), title_id, static_cast<XTileType>(tile_type.value()),
          tile_id);

  if (tile.empty()) {
    return X_ERROR_SUCCESS;
  }

  int width, height, channels;
  unsigned char* imageData =
      stbi_load_from_memory(tile.data(), static_cast<int>(tile.size()), &width,
                            &height, &channels, STBI_rgb_alpha);

  size_t icon_dimmension_size = width * height;
  std::fill_n(reinterpret_cast<uint8_t*>(buffer_ptr.host_address()),
              icon_dimmension_size * sizeof(uint32_t), 0);

  for (int i = 0; i < icon_dimmension_size; i++) {
    unsigned char* pixel = &imageData[i * sizeof(uint32_t)];

    // RGBA to ARGB. TODO: Find faster method!
    // RGBA->AGBR
    std::swap(pixel[0], pixel[3]);
    // AGBR->ARBG
    std::swap(pixel[1], pixel[3]);
    // ARBG->ARGB
    std::swap(pixel[2], pixel[3]);
  }

  memcpy(buffer_ptr, imageData,
         std::min(buffer_size, static_cast<size_t>(icon_dimmension_size *
                                                   sizeof(uint32_t))));

  stbi_image_free(imageData);

  if (overlapped_ptr) {
    kernel_state()->CompleteOverlappedImmediate(overlapped_ptr,
                                                X_ERROR_SUCCESS);
    return X_ERROR_IO_PENDING;
  }
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamReadTileToTexture, kUserProfiles, kStub);

// Alias XUserAwardGamerPicture
dword_result_t XamWriteGamerTile_entry(
    dword_t user_index, dword_t title_id, dword_t big_tile_id,
    dword_t small_tile_id, dword_t for_enumerate,
    pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  if (user_index >= XUserMaxUserCount) {
    return X_ERROR_FUNCTION_FAILED;
  }

  // What is 0x10 flag?
  const uint32_t flags = (for_enumerate != 0 ? 0 : 0x10) | 1;

  const WriteTileType tile_type = static_cast<WriteTileType>((flags & 0xF));

  auto WriteGamerTileByKey = [=](uint32_t& extended_error, uint32_t& length) {
    extended_error = X_ERROR_SUCCESS;
    length = 0;

    auto user = kernel_state()->xam_state()->GetUserProfile(user_index);
    if (!user) {
      extended_error = X_E_INVALIDARG;
      return X_ERROR_FUNCTION_FAILED;
    }

    const uint32_t content_title_id =
        title_id ? title_id.value() : kernel_state()->title_id();

    const std::string gamerpic_key =
        fmt::format("{:08x}{:08x}{:08x}", content_title_id, big_tile_id.value(),
                    small_tile_id.value());

    const std::string big_gamerpic_filename =
        fmt::format("64_{}.png", gamerpic_key);

    const std::string small_gamerpic_filename =
        fmt::format("32_{}.png", gamerpic_key);

    const std::string common_content_str = fmt::format("{:016X}", 0);
    const std::string content_type_str =
        fmt::format("{:08X}", uint32_t(XContentType::kGamerPicture));
    const std::string content_title_id_str =
        fmt::format("{:08x}", content_title_id);

    const std::filesystem::path gamer_pictures_storage_path =
        kernel_state()->emulator()->content_root() / common_content_str /
        kDashboardStringID / content_type_str / content_title_id_str;

    const std::filesystem::path big_gamerpic_path =
        gamer_pictures_storage_path / big_gamerpic_filename;

    const std::filesystem::path small_gamerpic_path =
        gamer_pictures_storage_path / small_gamerpic_filename;

    const auto gamerpic_big_png =
        kernel_state()->xam_state()->spa_info()->GetIcon(big_tile_id);

    const auto gamerpic_small_png =
        kernel_state()->xam_state()->spa_info()->GetIcon(small_tile_id);

    const std::error_code ec =
        xe::filesystem::CreateFolder(gamer_pictures_storage_path);

    FILE* big_gamerpic_file = xe::filesystem::OpenFile(big_gamerpic_path, "ab");
    FILE* small_gamerpic_file =
        xe::filesystem::OpenFile(small_gamerpic_path, "ab");

    X_RESULT result = X_ERROR_SUCCESS;

    if (ec || !big_gamerpic_file || !small_gamerpic_file) {
      extended_error = X_E_FUNCTION_FAILED;
      return X_ERROR_FUNCTION_FAILED;
    }

    fwrite(gamerpic_big_png.data(), 1, gamerpic_big_png.size(),
           big_gamerpic_file);
    fclose(big_gamerpic_file);

    fwrite(gamerpic_small_png.data(), 1, gamerpic_small_png.size(),
           small_gamerpic_file);
    fclose(small_gamerpic_file);

    XELOGI("Player: {} Unlocked Gamerpic: {}", user->name(),
           big_gamerpic_filename);

    return result;
  };

  if (!overlapped_ptr) {
    uint32_t extended_error, length;
    X_RESULT result = WriteGamerTileByKey(extended_error, length);

    return result == X_ERROR_SUCCESS ? result : extended_error;
  }

  kernel_state()->CompleteOverlappedDeferredEx(WriteGamerTileByKey,
                                               overlapped_ptr);
  return X_ERROR_IO_PENDING;
}
DECLARE_XAM_EXPORT1(XamWriteGamerTile, kUserProfiles, kSketchy);

// Basically360: makes a picture (PNG, 64x64 and 32x32) the user's gamer
// picture, as the Avatar Editor's Gamer Picture page does.
dword_result_t XamWriteGamerTileEx_entry(
    dword_t user_index, dword_t flags, dword_t title_id, dword_t big_tile_id,
    dword_t small_tile_id, dword_t for_enumerate, lpvoid_t big_png,
    dword_t big_png_size, lpvoid_t small_png, dword_t small_png_size,
    pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  const auto user = kernel_state()->xam_state()->GetUserProfile(user_index);
  X_RESULT result = X_ERROR_NO_SUCH_USER;
  if (user) {
    const auto tracker = kernel_state()->xam_state()->user_tracker();
    const auto write = [&](lpvoid_t png, uint32_t size) {
      return png && size &&
             tracker->UpdateUserIcon(user->xuid(),
                                     {png.as<const uint8_t*>(), size});
    };
    const bool big = write(big_png, big_png_size);
    const bool small_one = write(small_png, small_png_size);
    result = big || small_one ? X_ERROR_SUCCESS : X_ERROR_FUNCTION_FAILED;
    XELOGI("XamWriteGamerTileEx: {}'s gamer picture: 64x64 {}, 32x32 {}",
           user->name(), big ? "written" : "not written",
           small_one ? "written" : "not written");
    if (result == X_ERROR_SUCCESS) {
      kernel_state()->BroadcastNotification(
          kXNotificationSystemProfileSettingChanged, 1u << user_index);
    }
  }
  if (overlapped_ptr) {
    kernel_state()->CompleteOverlappedImmediate(overlapped_ptr, result);
    return X_ERROR_IO_PENDING;
  }
  return result;
}
DECLARE_XAM_EXPORT1(XamWriteGamerTileEx, kUserProfiles, kImplemented);

dword_result_t XamSessionCreateHandle_entry(lpdword_t handle_ptr) {
  *handle_ptr = 0xCAFEDEAD;
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamSessionCreateHandle, kUserProfiles, kStub);

dword_result_t XamSessionRefObjByHandle_entry(dword_t handle,
                                              lpdword_t obj_ptr) {
  assert_true(handle == 0xCAFEDEAD);
  // TODO(PermaNull): Implement this properly,
  // For the time being returning 0xDEADF00D will prevent crashing.
  *obj_ptr = 0xDEADF00D;
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamSessionRefObjByHandle, kUserProfiles, kStub);

dword_result_t XamUserIsUnsafeProgrammingAllowed_entry(dword_t user_index,
                                                       dword_t pc_check,
                                                       lpdword_t result_ptr) {
  if (!result_ptr) {
    return X_ERROR_INVALID_PARAMETER;
  }

  if (user_index != XUserIndexAny && user_index >= XUserMaxUserCount) {
    return X_ERROR_INVALID_PARAMETER;
  }
  // ExGetXConfigSetting(3,0xf,&pc_flags,1,*size_out);
  // uint32_t result = XamUserCheckPrivilege_entry(user_index, 0xD4u,
  // result_ptr);

  *result_ptr = 1;

  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamUserIsUnsafeProgrammingAllowed, kUserProfiles, kStub);

dword_result_t XamUserGetSubscriptionType_entry(
    dword_t user_index, lpdword_t subscription_length_ptr,
    lpdword_t subscription_payment_ptr) {
  if (user_index >= XUserMaxUserCount) {
    return X_E_INVALIDARG;
  }

  if (!subscription_length_ptr || !subscription_payment_ptr) {
    return X_E_INVALIDARG;
  }

  const auto user_profile =
      kernel_state()->xam_state()->GetUserProfile(user_index);

  if (!user_profile) {
    return X_E_NO_SUCH_USER;
  }

  const auto [subscription_period, subscription_payment] =
      kernel_state()->xam_state()->user_tracker()->GetUserSubscriptionData(
          user_profile);

  *subscription_length_ptr = subscription_period;
  *subscription_payment_ptr = subscription_payment;

  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamUserGetSubscriptionType, kUserProfiles, kImplemented);

dword_result_t XamUserGetCachedUserFlags_entry(dword_t user_index) {
  if (!kernel_state()->xam_state()->IsUserSignedIn(user_index)) {
    return 0;
  }

  const auto& user_profile =
      kernel_state()->xam_state()->GetUserProfile(user_index);

  return user_profile->GetCachedFlags();
}
DECLARE_XAM_EXPORT1(XamUserGetCachedUserFlags, kUserProfiles, kImplemented);

dword_result_t XamUserGetUserFlags_entry(dword_t user_index) {
  if (!kernel_state()->xam_state()->IsUserSignedIn(user_index)) {
    return 0;
  }

  const auto& user_profile =
      kernel_state()->xam_state()->GetUserProfile(user_index);

  return user_profile->GetUserFlags();
}
DECLARE_XAM_EXPORT1(XamUserGetUserFlags, kUserProfiles, kImplemented);

dword_result_t XamUserGetUserFlagsFromXUID_entry(qword_t xuid) {
  const auto& user_profile = kernel_state()->xam_state()->GetUserProfile(xuid);
  if (!user_profile) {
    return 0;
  }

  return user_profile->GetUserFlags();
}
DECLARE_XAM_EXPORT1(XamUserGetUserFlagsFromXUID, kUserProfiles, kImplemented);

// A profile without a language or country, like an offline one, gets the
// console's setting.
dword_result_t XamUserGetOnlineLanguageFromXUID_entry(qword_t xuid) {
  const auto& user = kernel_state()->xam_state()->GetUserProfile(xuid);
  if (!user || !user->GetLanguage()) {
    return kernel_state()->xconfig()->ReadSetting<uint32_t>(
        XCONFIG_USER_CATEGORY, XCONFIG_USER_LANGUAGE);
  }
  return user->GetLanguage();
}
DECLARE_XAM_EXPORT1(XamUserGetOnlineLanguageFromXUID, kUserProfiles,
                    kImplemented);

dword_result_t XamUserGetOnlineCountryFromXUID_entry(qword_t xuid) {
  const auto& user = kernel_state()->xam_state()->GetUserProfile(xuid);
  if (!user || !user->GetCountry()) {
    return kernel_state()->xconfig()->ReadSetting<uint8_t>(
        XCONFIG_USER_CATEGORY, XCONFIG_USER_COUNTRY);
  }
  return user->GetCountry();
}
DECLARE_XAM_EXPORT1(XamUserGetOnlineCountryFromXUID, kUserProfiles,
                    kImplemented);

dword_result_t XamUserIsParentalControlled_entry(dword_t user_index) {
  /* Notes:
      - if (data_address < 1 || XamExecutingOnBehalfOfTitle == 0 || title id ==
     kDashboardID || user_type != offline) (type mask used in XamUserGetXUID) go
     forward else return false
  */
  const auto& user = kernel_state()->xam_state()->GetUserProfile(user_index);
  if (!user || !user->IsParentalControlled()) {
    return false;
  }
  return true;
}
DECLARE_XAM_EXPORT1(XamUserIsParentalControlled, kUserProfiles, kImplemented);

dword_result_t XamUserIsGuest_entry(dword_t user_index) {
  if (user_index >= XUserMaxUserCount) {
    return false;
  }

  return false;
}
DECLARE_XAM_EXPORT1(XamUserIsGuest, kUserProfiles, kStub);

// Basically360: XUserCreateStatsEnumeratorByXuid / ByRank / ByRating -
// (title, type 0 XUID / 1 rank / 2 rating, pivot, rows, spec count, specs,
// buffer size out, handle out). Rows come from the stats kept on this PC.
dword_result_t XamUserCreateStatsEnumerator_entry(
    dword_t title_id, dword_t type, qword_t pivot, dword_t num_rows,
    dword_t spec_count, lpvoid_t specs_ptr, lpdword_t buffer_size_ptr,
    lpdword_t handle_ptr) {
  if (!num_rows || num_rows > 100 || !spec_count || !specs_ptr ||
      !buffer_size_ptr || !handle_ptr || type > 2) {
    return X_ERROR_INVALID_PARAMETER;
  }
  auto specs = stats_store::ReadSpecs(specs_ptr.guest_address(), spec_count);
  *buffer_size_ptr = stats_store::ResultsSize(specs, num_rows);

  auto e = object_ref<XUserStatsEnumerator>(
      new XUserStatsEnumerator(kernel_state(), 1));
  const X_STATUS result = e->Initialize(0, 0xFB, 0xB0023, 0xB0024, 0);
  if (XFAILED(result)) {
    return result;
  }
  e->Setup(title_id, type, pivot, num_rows, specs_ptr.guest_address(),
           spec_count);

  *handle_ptr = e->handle();
  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamUserCreateStatsEnumerator, kUserProfiles, kImplemented);

dword_result_t XamUserGetUserTenure_entry(
    dword_t user_index, lpdword_t tenure_level_ptr, lpdword_t milestone_ptr,
    lpqword_t milestone_date_ptr, pointer_t<XAM_OVERLAPPED> overlap_ptr) {
  if (!kernel_state()->xam_state()->IsUserSignedIn(user_index)) {
    return X_E_NO_SUCH_USER;
  }

  const auto& user_profile =
      kernel_state()->xam_state()->GetUserProfile(user_index);

  if (const auto setting =
          kernel_state()->xam_state()->user_tracker()->GetSetting(
              user_profile, kDashboardID,
              static_cast<uint32_t>(UserSettingId::XPROFILE_TENURE_LEVEL))) {
    *tenure_level_ptr = std::get<int32_t>(setting->get_host_data());
  }

  if (const auto setting =
          kernel_state()->xam_state()->user_tracker()->GetSetting(
              user_profile, kDashboardID,
              static_cast<uint32_t>(
                  UserSettingId::XPROFILE_TENURE_MILESTONE))) {
    *milestone_ptr = std::get<int32_t>(setting->get_host_data());
  }

  if (const auto setting =
          kernel_state()->xam_state()->user_tracker()->GetSetting(
              user_profile, kDashboardID,
              static_cast<uint32_t>(
                  UserSettingId::XPROFILE_TENURE_NEXT_MILESTONE_DATE))) {
    *milestone_date_ptr = std::get<int64_t>(setting->get_host_data());
  }

  return X_ERROR_SUCCESS;
}
DECLARE_XAM_EXPORT1(XamUserGetUserTenure, kUserProfiles, kImplemented);

// https://github.com/TeaModz/XeLiveStealth-Full-Source/blob/d4a7439ac6241c4a13e883a6f156623d1c08f6eb/XeLive/Utils.cpp#L416
dword_result_t XamUserLogon_entry(lpqword_t xuids_ptr, dword_t flags,
                                  pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  const auto host_xuids_ptr =
      kernel_memory()->TranslateVirtual<xe::be<uint64_t>*>(xuids_ptr);

  const auto xuids = std::vector<xe::be<uint64_t>>(
      host_xuids_ptr, host_xuids_ptr + XUserMaxUserCount);

  if (!xuids_ptr) {
    return X_ERROR_INVALID_PARAMETER;
  }

  auto run = [xuids, flags](uint32_t& extended_error,
                            uint32_t& length) -> X_RESULT {
    auto const profile_manager = kernel_state()->xam_state()->profile_manager();

    X_STATUS result = X_ERROR_SUCCESS;

    if (flags & static_cast<uint32_t>(UserLogonFlags::AddUser)) {
      for (auto& xuid : xuids) {
        if (xuid) {
          profile_manager->Login(xuid, XUserIndexAny, true);
        }
      }
    }

    if (flags & static_cast<uint32_t>(UserLogonFlags::RemoveUser)) {
      for (auto& xuid : xuids) {
        const uint8_t assigned_index =
            profile_manager->GetUserIndexAssignedToProfile(xuid);

        if (xuid) {
          if (kernel_state()->xam_state()->IsUserSignedIn(xuid)) {
            profile_manager->Logout(assigned_index, true);
          }
        }
      }
    }

    // Basically360: the old dashboards (Blades 6770) call this on boot with
    // no profiles at all and OfflineOnly | ForceLiveLogOff | AddUser - their
    // own auto sign-in, which names nobody here (Xenia signs in the config's
    // profiles itself). Signing everyone out for it left Blades with nobody
    // signed in and saved that to the config, so every dashboard after it
    // started signed out. It only takes Xbox LIVE away (no LIVE here), so the
    // profiles stay signed in.
    const bool dash_names_nobody =
        kernel_state()->title_id() == kDashboardID &&
        std::all_of(xuids.begin(), xuids.end(),
                    [](const auto& xuid) { return !xuid; });
    if (dash_names_nobody &&
        (flags & static_cast<uint32_t>(UserLogonFlags::ForceLiveLogOff))) {
      XELOGI(
          "Basically360: the dashboard's sign-in names nobody "
          "(flags {:08X}) - the profiles signed in stay signed in",
          static_cast<uint32_t>(flags));
    }
    // Log everyone out
    if (!dash_names_nobody &&
        (flags & static_cast<uint32_t>(UserLogonFlags::ForceLiveLogOff))) {
      for (uint32_t user_index = 0; user_index < XUserMaxUserCount;
           user_index++) {
        if (kernel_state()->xam_state()->IsUserSignedIn(user_index)) {
          profile_manager->Logout(user_index, true);
        }
      }
    }

    extended_error = X_HRESULT_FROM_WIN32(result);
    length = 0;

    return result;
  };

  if (!overlapped_ptr) {
    uint32_t extended_error, length = 0;
    return run(extended_error, length);
  } else {
    kernel_state()->CompleteOverlappedDeferredEx(run, overlapped_ptr);
    return X_ERROR_IO_PENDING;
  }
}
DECLARE_XAM_EXPORT1(XamUserLogon, kUserProfiles, kImplemented);

namespace {
std::atomic<uint32_t> g_dash_signin_pending{0};
constexpr std::chrono::milliseconds kDashSigninFallback(3000);
}  // namespace

uint32_t TakeDashSigninPending() { return g_dash_signin_pending.exchange(0); }

// Basically360: the dashboard's own "sign in or out" screen signs a profile in
// with XamUserLogonEx - the profile it picked (as XamProfileEnumerate gave it:
// XUID then account) and flags (17559's dash: OfflineOnly | AddUser |
// NoPopupNotification). It was a stub that reported success and signed nobody
// in, so the dashboard waited for the sign-in change forever ("SIGNING
// IN..."). The profile is signed in on the controller last used (the one that
// pressed A), which sends the sign-in change the dashboard waits for;
// RemoveUser signs it out.
dword_result_t XamUserLogonEx_entry(pointer_t<X_PROFILEENUMRESULT> profile_ptr,
                                    dword_t flags,
                                    pointer_t<XAM_OVERLAPPED> overlapped_ptr) {
  if (!profile_ptr) {
    return X_ERROR_INVALID_PARAMETER;
  }
  const uint64_t xuid = profile_ptr->xuid_offline;
  uint32_t slot = kernel_state()->emulator()->input_system()->GetLastUsedSlot();
  if (slot >= XUserMaxUserCount) {
    slot = 0;
  }
  // The console's own Sign In (signin.xex, run by the real xam.xex when a
  // title asks for Sign In - the Blades dashboard's Initial Setup, for one)
  // signs the picked profile in here and closes. The title then checks for
  // the sign-in change as soon as the pop-up has gone (XN_SYS_UI), so it's
  // announced at once, as the console's xam does - held back, Blades' Initial
  // Setup asked for a profile again.
  const bool console_signin = b360::XamLleCallerIsSysApp();

  auto run = [xuid, flags, slot, console_signin](uint32_t& extended_error,
                                                 uint32_t& length) -> X_RESULT {
    auto const profile_manager = kernel_state()->xam_state()->profile_manager();
    const uint32_t f = flags;

    if (f & static_cast<uint32_t>(UserLogonFlags::RemoveUser)) {
      if (kernel_state()->xam_state()->IsUserSignedIn(xuid)) {
        XELOGI("XamUserLogonEx: {:016X} signed out", xuid);
        profile_manager->Logout(
            profile_manager->GetUserIndexAssignedToProfile(xuid), true);
      }
    } else if (!profile_manager->GetAccount(xuid)) {
      XELOGW("XamUserLogonEx: no profile {:016X}", xuid);
    } else if (console_signin) {
      XELOGI(
          "XamUserLogonEx: {:016X} on controller {} (flags {:08X}) by the "
          "console's Sign In, announced now",
          xuid, slot, f);
      profile_manager->Login(xuid, static_cast<uint8_t>(slot), true);
    } else if (kernel_state()->title_id() == kDashboardID) {
      // The dashboard: signed in now, announced later. Its sign-in thread
      // waits for this to complete and then asks for Sign In
      // (XamShowSigninUIp), and the dashboard only carries on (dash: and its
      // home) when that Sign In's pop-up closes after the sign-in change has
      // been seen. Announced here, the main thread could act on the change
      // before the Sign In was asked for - the title GPDs load in between,
      // slowly on a slow PC - and the screen stayed on "SIGNING IN..." for
      // good. So it's announced by that Sign In (xam_ui.cc), or after
      // kDashSigninFallback if none comes.
      XELOGI(
          "XamUserLogonEx: {:016X} on controller {} (flags {:08X}), "
          "announced with the dashboard's Sign In",
          xuid, slot, f);
      profile_manager->Login(xuid, static_cast<uint8_t>(slot), false);
      const uint32_t mask = 1u << slot;
      g_dash_signin_pending.fetch_or(mask);
      std::thread([mask]() {
        xe::threading::Sleep(kDashSigninFallback);
        const uint32_t left = g_dash_signin_pending.fetch_and(~mask) & mask;
        if (left) {
          XELOGI(
              "XamUserLogonEx: no Sign In from the dashboard, sign-in "
              "change for {:X} announced now",
              left);
          kernel_state()->BroadcastNotification(
              kXNotificationSystemSignInChanged, left);
        }
      }).detach();
    } else {
      XELOGI("XamUserLogonEx: {:016X} on controller {} (flags {:08X})", xuid,
             slot, f);
      profile_manager->LoginMultiple({{static_cast<uint8_t>(slot), xuid}});
    }

    extended_error = X_HRESULT_FROM_WIN32(X_ERROR_SUCCESS);
    length = 0;
    return X_ERROR_SUCCESS;
  };

  if (!overlapped_ptr) {
    uint32_t extended_error, length = 0;
    return run(extended_error, length);
  }
  kernel_state()->CompleteOverlappedDeferredEx(run, overlapped_ptr);
  return X_ERROR_IO_PENDING;
}
DECLARE_XAM_EXPORT1(XamUserLogonEx, kUserProfiles, kImplemented);

}  // namespace xam
}  // namespace kernel
}  // namespace xe

DECLARE_XAM_EMPTY_REGISTER_EXPORTS(User);

/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XAM_USER_PROFILE_H_
#define XENIA_KERNEL_XAM_USER_PROFILE_H_

#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "xenia/kernel/xam/user_property.h"
#include "xenia/kernel/xam/xam.h"
#include "xenia/kernel/xam/xdbf/gpd_info_profile.h"
#include "xenia/kernel/xam/xdbf/gpd_info_title.h"

namespace xe {
namespace kernel {
namespace xam {

enum class X_USER_PROFILE_SETTING_SOURCE : uint32_t {
  NO_VALUE = 0,
  DEFAULT = 1,  // Default value taken from default OS values.
  TITLE = 2,    // Value written by title or OS.
  PERMISSION_DENIED = 3,
};

struct X_USER_PROFILE_SETTING {
  xe::be<X_USER_PROFILE_SETTING_SOURCE> source;
  union {
    xe::be<uint32_t> user_index;
    xe::be<uint64_t> xuid;
  };
  xe::be<uint32_t> setting_id;
  union {
    uint8_t data_bytes[sizeof(X_USER_DATA)];
    X_USER_DATA data;
  };
};
static_assert_size(X_USER_PROFILE_SETTING, 40);

enum class X_USER_PROFILE_GAMERCARD_ZONE_OPTIONS {
  GAMERCARD_ZONE_NONE,
  GAMERCARD_ZONE_RR,
  GAMERCARD_ZONE_PRO,
  GAMERCARD_ZONE_FAMILY,
  GAMERCARD_ZONE_UNDERGROUND
};

enum class XTileType {
  kAchievement,
  kGameIcon,
  kGamerTile,
  kGamerTileSmall,
  kLocalGamerTile,
  kLocalGamerTileSmall,
  kBkgnd,
  kAwardedGamerTile,
  kAwardedGamerTileSmall,
  kGamerTileByImageId,
  kPersonalGamerTile,
  kPersonalGamerTileSmall,
  kGamerTileByKey,
  kAvatarGamerTile,
  kAvatarGamerTileSmall,
  kAvatarFullBody
};

// TODO: find filenames of other tile types that are stored in profile
inline const std::map<XTileType, std::string> kTileFileNames = {
    {XTileType::kGamerTile, "tile_64.png"},
    {XTileType::kGamerTileSmall, "tile_32.png"},
    {XTileType::kLocalGamerTile, "tile_64.png"},
    {XTileType::kLocalGamerTileSmall, "tile_32.png"},
    {XTileType::kAwardedGamerTile, "64_{:08x}{:08x}{:08x}.png"},
    {XTileType::kAwardedGamerTileSmall, "32_{:08x}{:08x}{:08x}.png"},
    {XTileType::kGamerTileByImageId, "{:d}_{:08x}{:08x}{:08x}.png"},
    {XTileType::kPersonalGamerTile, "pp_64.png"},
    {XTileType::kPersonalGamerTileSmall, "pp_32.png"},
    {XTileType::kAvatarGamerTile, "avtr_64.png"},
    {XTileType::kAvatarGamerTileSmall, "avtr_32.png"},
};

static constexpr std::pair<uint16_t, uint16_t> kProfileIconSize = {64, 64};
static constexpr std::pair<uint16_t, uint16_t> kProfileIconSizeSmall = {32, 32};

enum class SignInState : uint32_t {
  NotSignedIn,
  SignedInLocally,  // Offline
  SignedInToLive,   // Online
};

class UserProfile {
 public:
  UserProfile(const uint64_t xuid, const X_XAMACCOUNTINFO* account_info);

  uint64_t xuid() const { return xuid_; }
  uint64_t GetOnlineXUID() const {
    if (local_live_) {
      return local_live_xuid_;
    }
    return IsLiveEnabled() ? static_cast<uint64_t>(account_info_.xuid_online)
                           : 0;
  }

  std::string name() const { return account_info_.GetGamertagString(); }
  // Basically360: signed in locally, or to Xbox Live with
  // --xam_signin_live (for titles that only use the gamertag when online).
  uint32_t signin_state() const;
  uint32_t type() const { return 1 | 2; /* local | online profile? */ }

  uint32_t GetReservedFlags() const {
    return account_info_.GetReservedFlags() |
           (local_live_ ? uint32_t(X_XAMACCOUNTINFO::kLiveEnabled) : 0u);
  };
  uint32_t GetCachedFlags() const {
    uint32_t flags = account_info_.GetCachedFlags();
    if (local_live_ && !(flags & X_XAMACCOUNTINFO::kSubscriptionTierMask)) {
      flags |= uint32_t(X_XAMACCOUNTINFO::kSubscriptionTierGold) << 20;
    }
    return flags;
  };
  uint32_t GetUserFlags() const {
    return GetCachedFlags() | GetReservedFlags();
  };

  uint32_t GetCountry() const {
    return static_cast<uint32_t>(account_info_.GetCountry());
  };
  uint32_t GetSubscriptionTier() const {
    return (GetCachedFlags() & X_XAMACCOUNTINFO::kSubscriptionTierMask) >> 20;
  }
  uint32_t GetLanguage() const {
    return static_cast<uint32_t>(account_info_.GetLanguage());
  };

  bool IsParentalControlled() const {
    return account_info_.IsParentalControlled();
  };
  bool IsLiveEnabled() const {
    return local_live_ || account_info_.IsLiveEnabled();
  }
  // Basically360 (b360_local_live): a profile that isn't an Xbox Live one is
  // treated as one here - Live-enabled, an online XUID of its own, Gold - so
  // the console's dashboard and Guide show their Live parts, fed locally.
  // Only in what's reported: the profile's saved account isn't changed.
  bool IsLocalLive() const { return local_live_; }

  std::span<const uint8_t> GetProfileIcon(XTileType icon_type) {
    // Overwrite same types?
    if (icon_type == XTileType::kPersonalGamerTile ||
        icon_type == XTileType::kLocalGamerTile) {
      icon_type = XTileType::kGamerTile;
    }

    if (icon_type == XTileType::kPersonalGamerTileSmall ||
        icon_type == XTileType::kLocalGamerTileSmall) {
      icon_type = XTileType::kGamerTileSmall;
    }

    if (!profile_images_.contains(icon_type)) {
      return {};
    }

    return {profile_images_[icon_type].data(),
            profile_images_[icon_type].size()};
  }

  void GetPasscode(uint16_t* passcode) const {
    std::memcpy(passcode, account_info_.passcode,
                sizeof(account_info_.passcode));
  };

  // Basically360: a title's avatar awards, from its GPD.
  std::vector<GpdInfoTitle::AvatarAward> GetAvatarAwards(
      uint32_t title_id) const {
    const auto gpd = games_gpd_.find(title_id);
    return gpd == games_gpd_.cend() ? std::vector<GpdInfoTitle::AvatarAward>()
                                    : gpd->second.GetAvatarAwards();
  }
  // ... and a picture in it (PNG).
  std::span<const uint8_t> GetTitleImage(uint32_t title_id,
                                         uint64_t image_id) const {
    const auto gpd = games_gpd_.find(title_id);
    return gpd == games_gpd_.cend() ? std::span<const uint8_t>()
                                    : gpd->second.GetImage(image_id);
  }

  friend class UserTracker;
  friend class GpdAchievementBackend;

 private:
  bool local_live_ = false;
  uint64_t local_live_xuid_ = 0;
  uint64_t xuid_;
  X_XAMACCOUNTINFO account_info_;

  GpdInfoProfile dashboard_gpd_;
  std::map<uint32_t, GpdInfoTitle> games_gpd_;
  std::vector<Property> properties_;  // Includes contexts!
  std::mutex prop_mutex;              // 5841089C

  std::map<XTileType, std::vector<uint8_t>> profile_images_;

  GpdInfo* GetGpd(const uint32_t title_id);
  const GpdInfo* GetGpd(const uint32_t title_id) const;

  void LoadProfileGpds();
  void LoadProfileIcon(XTileType tile_type);
  void WriteProfileIcon(XTileType tile_type,
                        std::span<const uint8_t> icon_data);
  std::vector<uint8_t> LoadGpd(const uint32_t title_id);
  bool WriteGpd(const uint32_t title_id);
  bool RemoveGpd(const uint32_t title_id);
};

}  // namespace xam
}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XAM_USER_PROFILE_H_

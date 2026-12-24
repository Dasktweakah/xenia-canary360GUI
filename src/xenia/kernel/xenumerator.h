/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2025 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XENUMERATOR_H_
#define XENIA_KERNEL_XENUMERATOR_H_

#include <string>
#include <vector>

#include "xenia/kernel/xam/achievement_manager.h"
#include "xenia/kernel/xam/content_manager.h"
#include "xenia/kernel/xam/user_tracker.h"
#include "xenia/kernel/xam/xam.h"
#include "xenia/kernel/xobject.h"

namespace xe {
namespace kernel {

enum X_ENUMERATION_FLAGS : uint32_t {
  None = 0x0,
  Back = 0x1,
  Foreground = 0x2,
  MatchingInstance = 0x4,
  IncludePartialDownloads = 0x8,
  IncludeCorruptContent = 0x10,
};

struct X_KENUMERATOR {
  be<uint32_t> app_id;
  be<uint32_t> open_message;
  be<uint32_t> close_message;
  be<uint32_t> user_index;
  be<uint32_t> items_per_enumerate;
  be<uint32_t> flags;
};
static_assert_size(X_KENUMERATOR, 0x18);

struct X_ENUMERATE_PARAM {
  xe::be<uint32_t> user_index;
  xe::be<uint32_t> flags;
  xe::be<uint32_t> private_enum_structure_ptr;
  xe::be<uint32_t> buffer_ptr;  // XCONTENT_DATA_INTERNAL
  xe::be<uint32_t> buffer_size;
  xe::be<uint32_t> items_requested;
  xe::be<uint32_t> items_returned_ptr;
};
static_assert_size(X_ENUMERATE_PARAM, 0x1C);

struct X_KENUMERATOR_CONTENT_AGGREGATE {
  be<uint32_t> magic;
  be<uint32_t> handle;
};
static_assert_size(X_KENUMERATOR_CONTENT_AGGREGATE, 0x8);

class XEnumerator : public XObject {
 public:
  static const XObject::Type kObjectType = XObject::Type::Enumerator;

  XEnumerator(KernelState* kernel_state, size_t items_per_enumerate,
              size_t item_size);
  virtual ~XEnumerator();

  X_STATUS Initialize(uint32_t user_index, uint32_t app_id,
                      uint32_t open_message, uint32_t close_message,
                      uint32_t flags, uint32_t extra_size, void** extra_buffer);

  X_STATUS Initialize(uint32_t user_index, uint32_t app_id,
                      uint32_t open_message, uint32_t close_message,
                      uint32_t flags);

  template <typename T>
  X_STATUS Initialize(uint32_t user_index, uint32_t app_id,
                      uint32_t open_message, uint32_t close_message,
                      uint32_t flags, T** extra) {
    void* dummy;
    auto result = Initialize(user_index, app_id, open_message, close_message,
                             flags, static_cast<uint32_t>(sizeof(T)), &dummy);
    if (extra) {
      *extra = XFAILED(result) ? nullptr : static_cast<T*>(dummy);
    }
    return result;
  }

  virtual uint32_t WriteItems(uint8_t* buffer_data, uint32_t buffer_size,
                              uint32_t* written_count) = 0;

  size_t item_size() const { return item_size_; }
  size_t items_per_enumerate() const { return items_per_enumerate_; }
  size_t extra_size() const { return extra_size_; }

 private:
  size_t items_per_enumerate_;
  size_t item_size_;
  size_t extra_size_;
};

class XStaticUntypedEnumerator : public XEnumerator {
 public:
  XStaticUntypedEnumerator(KernelState* kernel_state,
                           size_t items_per_enumerate, size_t item_size)
      : XEnumerator(kernel_state, items_per_enumerate, item_size),
        item_count_(0),
        current_item_(0) {}

  size_t item_count() const { return item_count_; }

  uint8_t* AppendItem();

  // What WriteItems returns once every item has been handed out
  // (X_ERROR_NO_MORE_FILES unless set). Basically360: the media player's
  // (XMP) enumerators end with X_ERROR_NO_MORE_ITEMS on the console, and the
  // Kinect dashboard's picture and video pages treat anything else as a
  // failure and drop the list.
  void set_end_result(uint32_t result) { end_result_ = result; }

  uint32_t WriteItems(uint8_t* buffer_data, uint32_t buffer_size,
                      uint32_t* written_count) override;

 private:
  size_t item_count_;
  size_t current_item_;
  uint32_t end_result_ = X_ERROR_NO_MORE_FILES;
  std::vector<uint8_t> buffer_;
};

template <typename T>
class XStaticEnumerator : public XStaticUntypedEnumerator {
 public:
  XStaticEnumerator(KernelState* kernel_state, size_t items_per_enumerate)
      : XStaticUntypedEnumerator(kernel_state, items_per_enumerate, sizeof(T)) {
  }

  T* AppendItem() {
    return reinterpret_cast<T*>(XStaticUntypedEnumerator::AppendItem());
  }

  void AppendItem(const T& item) {
    auto ptr = AppendItem();
    item.Write(ptr);
  }
};

class XAchievementEnumerator : public XEnumerator {
 public:
  XAchievementEnumerator(KernelState* kernel_state, size_t items_per_enumerate,
                         size_t enumeration_offset, uint32_t flags)
      : XEnumerator(
            kernel_state, items_per_enumerate,
            sizeof(xam::X_ACHIEVEMENT_DETAILS) +
                (!!(flags & 7) ? xam::X_ACHIEVEMENT_DETAILS::kStringBufferSize
                               : 0)),
        current_item_(enumeration_offset),
        flags_(flags) {}

  void AppendItem(xam::AchievementDetails item) {
    items_.push_back(std::move(item));
  }

  uint32_t WriteItems(uint8_t* buffer_data, uint32_t buffer_size,
                      uint32_t* written_count) override;

 private:
  struct StringBuffer {
    uint8_t* data;
    size_t remaining_bytes;
  };

  uint32_t AppendString(StringBuffer& sb, const std::u16string_view string) {
    const size_t count = string.length() + 1;
    const size_t size = count * sizeof(char16_t);
    if (size > sb.remaining_bytes) {
      assert_always();
      return 0;
    }
    string_util::copy_and_swap_truncating(reinterpret_cast<char16_t*>(sb.data),
                                          string, count);
    sb.data += size;
    sb.remaining_bytes -= size;
    return static_cast<uint32_t>(reinterpret_cast<uintptr_t>(sb.data - size));
  }

 private:
  uint32_t flags_;
  std::vector<xam::AchievementDetails> items_;
  size_t current_item_ = 0;
};

// Basically360: avatar awards (XamUserCreateAvatarAssetEnumerator).
class XAvatarAssetEnumerator : public XEnumerator {
 public:
  struct XAVATARASSET {
    xe::be<uint32_t> award_id;
    uint8_t asset_id[16];
    xe::be<uint32_t> name_ptr;
    xe::be<uint32_t> description_ptr;
    xe::be<uint32_t> unachieved_ptr;
    xe::be<uint32_t> image_id;
    xe::be<uint32_t> unlock_time_high;
    xe::be<uint32_t> unlock_time_low;
    xe::be<uint32_t> flags;
    xe::be<uint32_t> sub_category;
  };
  static_assert_size(XAVATARASSET, 0x34);
  // An item's texts, with their 0s, in the room after all the records.
  struct Texts {
    xe::be<char16_t> name[32];
    xe::be<char16_t> description[100];
    xe::be<char16_t> unachieved[100];
  };
  static_assert_size(Texts, 0x1D0);
  struct Item {
    XAVATARASSET info;
    std::u16string name, description, unachieved;
  };

  static size_t ItemSize(uint32_t flags) {
    return sizeof(XAVATARASSET) + ((flags & 7) ? sizeof(Texts) : 0);
  }

  XAvatarAssetEnumerator(KernelState* kernel_state, size_t items_per_enumerate,
                         size_t enumeration_offset, uint32_t flags)
      : XEnumerator(kernel_state, items_per_enumerate, ItemSize(flags)),
        flags_(flags),
        current_item_(enumeration_offset) {}

  void AppendItem(Item item) { items_.push_back(std::move(item)); }

  uint32_t WriteItems(uint8_t* buffer_data, uint32_t buffer_size,
                      uint32_t* written_count) override;

 private:
  uint32_t flags_;
  std::vector<Item> items_;
  size_t current_item_ = 0;
};

class XTitleEnumerator : public XEnumerator {
 public:
  struct XTITLE_PLAYED {
    xam::X_XDBF_GPD_TITLE_PLAYED base;
    xe::be<char16_t> title_name[64];
  };

  XTitleEnumerator(KernelState* kernel_state, size_t items_per_enumerate,
                   size_t enumeration_offset)
      : XEnumerator(kernel_state, items_per_enumerate, sizeof(XTITLE_PLAYED)),
        current_item_(enumeration_offset) {}

  void AppendItem(const xam::TitleInfo& item) { items_.push_back(item); }

  uint32_t WriteItems(uint8_t* buffer_data, uint32_t buffer_size,
                      uint32_t* written_count) override;

 private:
  std::vector<xam::TitleInfo> items_;
  size_t current_item_ = 0;
};

class XUserStatsEnumerator : public XEnumerator {
 public:
  struct XUSER_STATS_SPEC {
    xe::be<uint32_t> ViewId;
    xe::be<uint32_t> NumColumnIds;
    xe::be<uint16_t> rgwColumnIds[0x40];
  };

  XUserStatsEnumerator(KernelState* kernel_state, size_t items_per_enumerate)
      : XEnumerator(kernel_state, items_per_enumerate, 0) {}

  // Basically360: what XUserCreateStatsEnumeratorBy* asked for (type 0 by
  // XUID, 1 by rank, 2 by rating; pivot is the XUID, rank or rating).
  void Setup(uint32_t title_id, uint32_t type, uint64_t pivot,
             uint32_t num_rows, uint32_t specs_ptr, uint32_t spec_count);

  uint32_t WriteItems(uint8_t* buffer_data, uint32_t buffer_size,
                      uint32_t* written_count) override;

 private:
  uint32_t title_id_ = 0;
  uint32_t type_ = 0;
  uint64_t pivot_ = 0;
  uint32_t num_rows_ = 0;
  uint32_t specs_ptr_ = 0;
  uint32_t spec_count_ = 0;
  bool done_ = false;
};

// Basically360: XMarketplaceCreateOfferEnumerator (XLIVEBASE 0x58040) - the
// title's offers from the list Basically360 writes before a game starts
// (<storage root>\marketplace\<title ID>.txt, from the Xbox 360 catalog it
// keeps), instead of Xbox LIVE's Marketplace.
class XMarketplaceOfferEnumerator : public XEnumerator {
 public:
  static constexpr uint32_t kItemSize = 0xA48;  // offer + its strings
  XMarketplaceOfferEnumerator(KernelState* kernel_state,
                              size_t items_per_enumerate)
      : XEnumerator(kernel_state, items_per_enumerate, kItemSize) {}

  uint32_t WriteItems(uint8_t* buffer_data, uint32_t buffer_size,
                      uint32_t* written_count) override;
  void set_extra_size(uint32_t n) { extra_size_ = n; }

 private:
  // Minecraft's first release (kind 4, XMarketplaceCreateOfferEnumerator-
  // ByOffering) asks with the older XMARKETPLACE_CONTENTOFFER_INFO: 0x68 a
  // offer (no price text; points at +0x64), 0x9DC an offer with its strings.
  static constexpr uint32_t kOldItemSize = 0x9DC;
  uint32_t extra_size_ = 0;
  uint32_t kind_ = 1;
  struct Offer {
    uint64_t offer_id = 0;
    uint32_t type = 0;
    uint8_t content_id[20] = {};
    bool purchased = false;
    uint32_t points = 0;
    uint32_t package_size = 0;
    uint32_t install_size = 0;
    std::u16string name, sell_text, price_text;
  };
  void Load();
  bool loaded_ = false;
  std::vector<Offer> offers_;
  size_t current_ = 0;
};

class XMPCreateUserPlaylistEnumerator : public XEnumerator {
 public:
  XMPCreateUserPlaylistEnumerator(KernelState* kernel_state,
                                  size_t items_per_enumerate)
      : XEnumerator(kernel_state, items_per_enumerate,
                    sizeof(xam::XMP_USER_PLAYLIST_INFO)) {}

  size_t item_count() const { return items_.size(); }

  void AppendItem(const xam::XMP_USER_PLAYLIST_INFO& item) {
    items_.push_back(item);
  }

  uint32_t WriteItems(uint8_t* buffer_data, uint32_t buffer_size,
                      uint32_t* written_count) override;

 private:
  std::vector<xam::XMP_USER_PLAYLIST_INFO> items_;
  size_t current_item_ = 0;
};

class ProfileEnumerator : public XEnumerator {
 public:
  ProfileEnumerator(KernelState* kernel_state, size_t items_per_enumerate)
      : XEnumerator(kernel_state, items_per_enumerate,
                    sizeof(xam::X_PROFILEENUMRESULT)) {}

  size_t item_count() const { return items_.size(); }

  void AppendItem(const xam::X_PROFILEENUMRESULT& item) {
    items_.push_back(item);
  }

  uint32_t WriteItems(uint8_t* buffer_data, uint32_t buffer_size,
                      uint32_t* written_count) override;

 private:
  std::vector<xam::X_PROFILEENUMRESULT> items_;
  size_t current_item_ = 0;
};

class ContentEnumerator : public XEnumerator {
 public:
  ContentEnumerator(KernelState* kernel_state, size_t items_per_enumerate,
                    size_t item_size)
      : XEnumerator(kernel_state, items_per_enumerate, item_size) {}

  size_t item_count() const { return items_.size(); }

  void AppendItem(const xam::XCONTENT_DATA_INTERNAL& item) {
    items_.push_back(item);
  }

  uint32_t WriteItems(uint8_t* buffer_data, uint32_t buffer_size,
                      uint32_t* written_count) override;

 private:
  std::vector<xam::XCONTENT_DATA_INTERNAL> items_;
  size_t current_item_ = 0;
};

}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XENUMERATOR_H_

/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2025 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 */

#include "xenia/kernel/xenumerator.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>

#include "xenia/base/logging.h"
#include "xenia/base/string_util.h"
#include "xenia/emulator.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/xam/stats_store.h"

namespace xe {
namespace kernel {

XEnumerator::XEnumerator(KernelState* kernel_state, size_t items_per_enumerate,
                         size_t item_size)
    : XObject(kernel_state, kObjectType),
      items_per_enumerate_(items_per_enumerate),
      item_size_(item_size) {}

XEnumerator::~XEnumerator() = default;

X_STATUS XEnumerator::Initialize(uint32_t user_index, uint32_t app_id,
                                 uint32_t open_message, uint32_t close_message,
                                 uint32_t flags, uint32_t extra_size,
                                 void** extra_buffer) {
  auto native_object = CreateNative(sizeof(X_KENUMERATOR) + extra_size);
  if (!native_object) {
    return X_STATUS_NO_MEMORY;
  }
  auto guest_object = reinterpret_cast<X_KENUMERATOR*>(native_object);
  guest_object->app_id = app_id;
  guest_object->open_message = open_message;
  guest_object->close_message = close_message;
  guest_object->user_index = user_index;
  guest_object->items_per_enumerate =
      static_cast<uint32_t>(items_per_enumerate_);
  guest_object->flags = flags;
  if (extra_buffer) {
    *extra_buffer =
        !extra_buffer ? nullptr : &native_object[sizeof(X_KENUMERATOR)];
  }

  extra_size_ = extra_size;
  return X_STATUS_SUCCESS;
}

X_STATUS XEnumerator::Initialize(uint32_t user_index, uint32_t app_id,
                                 uint32_t open_message, uint32_t close_message,
                                 uint32_t flags) {
  return Initialize(user_index, app_id, open_message, close_message, flags, 0,
                    nullptr);
}

uint8_t* XStaticUntypedEnumerator::AppendItem() {
  size_t offset = buffer_.size();
  buffer_.resize(offset + item_size());
  item_count_++;
  return const_cast<uint8_t*>(&buffer_.data()[offset]);
}

uint32_t XStaticUntypedEnumerator::WriteItems(uint8_t* buffer_data,
                                              uint32_t buffer_size,
                                              uint32_t* written_count) {
  const size_t actual_count =
      std::min(item_count_ - current_item_, items_per_enumerate());
  if (!actual_count) {
    return end_result_;
  }

  assert_false(buffer_size < item_size());

  const size_t available_count = buffer_size / item_size();
  const size_t size = actual_count * item_size();
  const size_t offset = current_item_ * item_size();

  // Some enumerators expect buffer_size to be respected for now assert.
  assert_false(actual_count > available_count);

  std::memcpy(buffer_data, buffer_.data() + offset, size);

  current_item_ += actual_count;

  if (written_count) {
    *written_count = static_cast<uint32_t>(actual_count);
  }

  return X_ERROR_SUCCESS;
}

uint32_t XAchievementEnumerator::WriteItems(uint8_t* buffer_data,
                                            uint32_t buffer_size,
                                            uint32_t* written_count) {
  const size_t actual_count =
      std::min(items_.size() - current_item_, items_per_enumerate());
  if (!actual_count) {
    return X_ERROR_NO_MORE_FILES;
  }

  const size_t available_count = buffer_size / item_size();

  // Unknown if buffer_size should be respected.
  assert_false(actual_count > available_count);

  auto details = reinterpret_cast<xam::X_ACHIEVEMENT_DETAILS*>(buffer_data);
  size_t string_offset =
      items_per_enumerate() * sizeof(xam::X_ACHIEVEMENT_DETAILS);
  auto string_buffer = StringBuffer{
      &buffer_data[string_offset],
      actual_count * xam::X_ACHIEVEMENT_DETAILS::kStringBufferSize};
  for (size_t i = 0; i < actual_count; ++i, ++current_item_) {
    const auto& item = items_[current_item_];
    details[i].id = item.id;
    details[i].label_ptr =
        !!(flags_ & 1) ? AppendString(string_buffer, item.label) : 0;
    details[i].description_ptr =
        !!(flags_ & 2) ? AppendString(string_buffer, item.description) : 0;
    details[i].unachieved_ptr =
        !!(flags_ & 4) ? AppendString(string_buffer, item.unachieved) : 0;
    details[i].image_id = item.image_id;
    details[i].gamerscore = item.gamerscore;
    details[i].unlock_time.high_part = item.unlock_time.high_part;
    details[i].unlock_time.low_part = item.unlock_time.low_part;
    details[i].flags = item.flags;
  }

  if (written_count) {
    *written_count = static_cast<uint32_t>(actual_count);
  }

  return X_ERROR_SUCCESS;
}

uint32_t XAvatarAssetEnumerator::WriteItems(uint8_t* buffer_data,
                                            uint32_t buffer_size,
                                            uint32_t* written_count) {
  if (current_item_ >= items_.size()) {
    return X_ERROR_NO_MORE_FILES;
  }
  const size_t count =
      std::min({items_.size() - current_item_, items_per_enumerate(),
                size_t(buffer_size) / item_size()});
  if (!count) {
    return X_ERROR_INSUFFICIENT_BUFFER;
  }
  auto assets = reinterpret_cast<XAVATARASSET*>(buffer_data);
  auto texts = reinterpret_cast<Texts*>(assets + items_per_enumerate());
  auto memory = kernel_state()->memory();
  const auto put = [&](xe::be<char16_t>* to, size_t room,
                       const std::u16string& text) {
    const size_t length = std::min(room - 1, text.size());
    std::copy_n(text.begin(), length, to);
    to[length] = 0;
    return memory->HostToGuestVirtual(to);
  };
  for (size_t i = 0; i < count; ++i, ++current_item_) {
    const auto& item = items_[current_item_];
    assets[i] = item.info;
    if (flags_ & 1) {
      assets[i].name_ptr = put(texts[i].name, 32, item.name);
    }
    if (flags_ & 2) {
      assets[i].description_ptr =
          put(texts[i].description, 100, item.description);
    }
    if (flags_ & 4) {
      assets[i].unachieved_ptr = put(texts[i].unachieved, 100, item.unachieved);
    }
  }
  if (written_count) {
    *written_count = static_cast<uint32_t>(count);
  }
  return X_ERROR_SUCCESS;
}

uint32_t XTitleEnumerator::WriteItems(uint8_t* buffer_data,
                                      uint32_t buffer_size,
                                      uint32_t* written_count) {
  const size_t actual_count =
      std::min(items_.size() - current_item_, items_per_enumerate());
  if (!actual_count) {
    return X_ERROR_NO_MORE_FILES;
  }

  const size_t available_count = buffer_size / item_size();

  // Unknown if buffer_size should be respected.
  assert_false(actual_count > available_count);

  auto details = reinterpret_cast<XTITLE_PLAYED*>(buffer_data);

  for (size_t i = 0; i < actual_count; ++i, ++current_item_) {
    const auto& item = items_[current_item_];
    details[i].base.title_id = item.id;
    details[i].base.achievements_count = item.achievements_count;
    details[i].base.achievements_unlocked = item.unlocked_achievements_count;
    details[i].base.gamerscore_total = item.gamerscore_amount;
    details[i].base.gamerscore_earned = item.title_earned_gamerscore;
    details[i].base.online_achievement_count =
        item.online_unlocked_achievements;
    details[i].base.all_avatar_awards.earned = item.all_avatar_awards.earned;
    details[i].base.all_avatar_awards.possible =
        item.all_avatar_awards.possible;
    details[i].base.male_avatar_awards.earned = item.male_avatar_awards.earned;
    details[i].base.male_avatar_awards.possible =
        item.male_avatar_awards.possible;
    details[i].base.female_avatar_awards.earned =
        item.female_avatar_awards.earned;
    details[i].base.female_avatar_awards.possible =
        item.female_avatar_awards.possible;
    details[i].base.flags = item.flags;

    // On console if title is played offline this field is set to 0.
    details[i].base.last_played = X_FILETIME((uint64_t)0);
    string_util::copy_and_swap_truncating(
        reinterpret_cast<char16_t*>(details[i].title_name), item.title_name,
        xe::countof(details[i].title_name));
  }

  if (written_count) {
    *written_count = static_cast<uint32_t>(actual_count);
  }

  return X_ERROR_SUCCESS;
}

void XUserStatsEnumerator::Setup(uint32_t title_id, uint32_t type,
                                 uint64_t pivot, uint32_t num_rows,
                                 uint32_t specs_ptr, uint32_t spec_count) {
  title_id_ = title_id;
  type_ = type;
  pivot_ = pivot;
  num_rows_ = num_rows;
  specs_ptr_ = specs_ptr;
  spec_count_ = spec_count;
}

// Basically360: one page - the rows the leaderboard asked for, from the stats
// kept on this PC (stats_store.h); then no more.
uint32_t XUserStatsEnumerator::WriteItems(uint8_t* buffer_data,
                                          uint32_t buffer_size,
                                          uint32_t* written_count) {
  if (done_) {
    return X_ERROR_NO_MORE_FILES;
  }
  done_ = true;
  using xam::stats_store::Pick;
  const Pick pick = type_ == 1   ? Pick::kRank
                    : type_ == 2 ? Pick::kRating
                                 : Pick::kXuidPivot;
  auto specs = xam::stats_store::ReadSpecs(specs_ptr_, spec_count_);
  const uint32_t guest =
      kernel_state()->memory()->HostToGuestVirtual(buffer_data);
  const uint32_t result = xam::stats_store::Fill(
      title_id_, specs, pick, {}, pivot_, num_rows_, guest, buffer_size);
  XELOGI("XUserStatsEnumerator(type {}, pivot {:X}, {} rows) -> {:08X}", type_,
         pivot_, num_rows_, result);
  if (written_count) {
    *written_count = result == X_ERROR_SUCCESS ? spec_count_ : 0;
  }
  return result;
}

uint32_t XMPCreateUserPlaylistEnumerator::WriteItems(uint8_t* buffer_data,
                                                     uint32_t buffer_size,
                                                     uint32_t* written_count) {
  // Fixed 545408C0 freezing at main menu.
  std::memset(buffer_data, 0, buffer_size);

  const size_t actual_count =
      std::min(items_.size() - current_item_, items_per_enumerate());
  if (!actual_count) {
    return X_ERROR_NO_MORE_FILES;
  }

  const size_t available_count = buffer_size / item_size();
  const size_t valid_count = std::min(actual_count, available_count);

  xam::XMP_USER_PLAYLIST_INFO* results =
      reinterpret_cast<xam::XMP_USER_PLAYLIST_INFO*>(buffer_data);

  std::copy_n(items_.begin() + current_item_, valid_count, results);

  current_item_ += valid_count;

  if (written_count) {
    *written_count = static_cast<uint32_t>(valid_count);
  }

  return X_ERROR_SUCCESS;
}

uint32_t ProfileEnumerator::WriteItems(uint8_t* buffer_data,
                                       uint32_t buffer_size,
                                       uint32_t* written_count) {
  const size_t actual_count =
      std::min(items_.size() - current_item_, items_per_enumerate());
  if (!actual_count) {
    return X_ERROR_NO_MORE_FILES;
  }

  // FFFE07D1 provides buffer_size of 0.
  xam::X_PROFILEENUMRESULT* profiles =
      reinterpret_cast<xam::X_PROFILEENUMRESULT*>(buffer_data);

  std::copy_n(items_.begin() + current_item_, actual_count, profiles);

  current_item_ += actual_count;

  if (written_count) {
    *written_count = static_cast<uint32_t>(actual_count);
  }

  return X_ERROR_SUCCESS;
}

uint32_t ContentEnumerator::WriteItems(uint8_t* buffer_data,
                                       uint32_t buffer_size,
                                       uint32_t* written_count) {
  const size_t actual_count =
      std::min(items_.size() - current_item_, items_per_enumerate());
  if (!actual_count) {
    return X_ERROR_NO_MORE_FILES;
  }

  // Switch between different item_size.
  switch (item_size()) {
    case sizeof(xam::XCONTENT_DATA): {
      // 4E4D07F0 does not respect buffer_size, possibly bug?
      xam::XCONTENT_DATA* contents =
          reinterpret_cast<xam::XCONTENT_DATA*>(buffer_data);

      std::copy_n(items_.begin() + current_item_, actual_count, contents);
      break;
    }
    case sizeof(xam::XCONTENT_DATA_AGGREGATE): {
      xam::XCONTENT_DATA_AGGREGATE* contents =
          reinterpret_cast<xam::XCONTENT_DATA_AGGREGATE*>(buffer_data);

      std::copy_n(items_.begin() + current_item_, actual_count, contents);
      break;
    }
    case sizeof(xam::XCONTENT_DATA_INTERNAL): {
      xam::XCONTENT_DATA_INTERNAL* contents =
          reinterpret_cast<xam::XCONTENT_DATA_INTERNAL*>(buffer_data);

      std::copy_n(items_.begin() + current_item_, actual_count, contents);
      break;
    }
    default:
      return X_ERROR_NO_MORE_FILES;
  }

  current_item_ += actual_count;

  if (written_count) {
    *written_count = static_cast<uint32_t>(actual_count);
  }

  return X_ERROR_SUCCESS;
}

// The offer list's lines: offer ID, offer type (hex), content ID (40 hex),
// purchased (0/1), points, package size, install size, name, description,
// price text - separated by tabs.
void XMarketplaceOfferEnumerator::Load() {
  loaded_ = true;
  // What the title asked for (XMarketplaceCreateOfferEnumerator's own fields,
  // after the X_KENUMERATOR header): offer types +0x14, categories +0x24.
  const uint8_t* extra =
      kernel_state()->memory()->TranslateVirtual<uint8_t*>(guest_object()) +
      sizeof(X_KENUMERATOR);
  const uint32_t types = xe::load_and_swap<uint32_t>(extra + 0x14);
  // +0x18: how it lists - 1 by offer type (XMarketplaceCreateOfferEnumerator,
  // Minecraft TU68: 0xA48 a offer). Others (4: by offer ID, as Minecraft's
  // first release asks, with another layout) get no offers, as before.
  const uint32_t kind = xe::load_and_swap<uint32_t>(extra + 0x18);
  const uint32_t title_id = kernel_state()->title_id();
  // Kind 4 (by offer ID - Minecraft's first release, its Download Content):
  // the offers it names. Where its list is isn't known for certain, so it's
  // looked for: a pointer in its fields to <count> offer IDs of this title
  // (count beside it). None found: every content offer (type 2).
  std::vector<uint64_t> wanted;
  if (kind == 4) {
    const uint32_t n = std::min<uint32_t>(extra_size_, 0x100);
    std::string hex;
    for (uint32_t i = 0; i < n; ++i) {
      hex += fmt::format("{:02X}", extra[i]);
    }
    XELOGI("Marketplace: offer list kind 4, {} a time, {} bytes of fields {}",
           items_per_enumerate(), extra_size_, hex);
    auto* mem = kernel_state()->memory();
    for (uint32_t i = 0; i + 4 <= n && wanted.empty(); i += 4) {
      const uint32_t ptr = xe::load_and_swap<uint32_t>(extra + i);
      if (ptr < 0x10000 || ptr >= 0xE0000000) {
        continue;
      }
      for (int d : {4, -4, 8, -8}) {
        if (int(i) + d < 0 || i + d + 4 > n) {
          continue;
        }
        const uint32_t count = xe::load_and_swap<uint32_t>(extra + i + d);
        if (!count || count > 256) {
          continue;
        }
        // (readable all the way: a wrong guess mustn't touch unmapped memory)
        bool readable = true;
        for (uint32_t a = ptr & ~0xFFFu; a < ptr + count * 8 && readable;
             a += 0x1000) {
          auto* heap = mem->LookupHeap(a);
          uint32_t protect = 0;
          readable = heap && heap->QueryProtect(a, &protect) &&
                     (protect & kMemoryProtectRead);
        }
        if (!readable) {
          continue;
        }
        const uint8_t* ids = mem->TranslateVirtual<uint8_t*>(ptr);
        bool all = true;
        for (uint32_t k = 0; k < count && all; ++k) {
          all = (xe::load_and_swap<uint64_t>(ids + k * 8) >> 32) == title_id;
        }
        if (all) {
          for (uint32_t k = 0; k < count; ++k) {
            wanted.push_back(xe::load_and_swap<uint64_t>(ids + k * 8));
          }
          XELOGI("Marketplace: kind 4 asks for {} offer(s) (list at +{:X})",
                 count, i);
          break;
        }
      }
    }
    // (209a992 listed them, and the game as it shipped crashed as it started:
    // until its layout is known, the list is only logged - none given.)
    XELOGI("Marketplace: kind 4 - {} offer(s) wanted, none given (yet)",
           wanted.size());
    xe::FlushLog();
    return;
  } else if (kind != 1) {
    XELOGI("Marketplace: offer list kind {} - not listed", kind);
    return;
  }
  kind_ = kind;
  auto path = kernel_state()->emulator()->storage_root() / "marketplace" /
              fmt::format("{:08X}.txt", title_id);
  std::ifstream f(path, std::ios::binary);
  std::string line;
  size_t all = 0;
  while (std::getline(f, line)) {
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }
    std::vector<std::string> c;
    std::stringstream ss(line);
    std::string part;
    while (std::getline(ss, part, '\t')) {
      c.push_back(part);
    }
    if (c.size() < 10) {
      continue;
    }
    ++all;
    Offer o;
    o.offer_id = std::strtoull(c[0].c_str(), nullptr, 16);
    o.type = static_cast<uint32_t>(std::strtoul(c[1].c_str(), nullptr, 16));
    for (size_t i = 0; i < 20 && i * 2 + 1 < c[2].size(); ++i) {
      o.content_id[i] = static_cast<uint8_t>(
          std::strtoul(c[2].substr(i * 2, 2).c_str(), nullptr, 16));
    }
    o.purchased = c[3] == "1";
    o.points = static_cast<uint32_t>(std::strtoul(c[4].c_str(), nullptr, 10));
    o.package_size =
        static_cast<uint32_t>(std::strtoul(c[5].c_str(), nullptr, 10));
    o.install_size =
        static_cast<uint32_t>(std::strtoul(c[6].c_str(), nullptr, 10));
    o.name = xe::to_utf16(c[7]);
    o.sell_text = xe::to_utf16(c[8]);
    o.price_text = xe::to_utf16(c[9]);
    if (kind == 4) {
      if (wanted.empty() ? o.type != 2
                         : std::find(wanted.begin(), wanted.end(),
                                     o.offer_id) == wanted.end()) {
        continue;
      }
    } else if (types && !(o.type & types)) {
      continue;
    }
    offers_.push_back(std::move(o));
  }
  XELOGI("Marketplace: {} of {} offer(s) for {:08X} (types {:08X}) from {}",
         offers_.size(), all, title_id, types, xe::path_to_utf8(path));
}

uint32_t XMarketplaceOfferEnumerator::WriteItems(uint8_t* buffer_data,
                                                 uint32_t buffer_size,
                                                 uint32_t* written_count) {
  if (!loaded_) {
    Load();
  }
  const size_t count =
      std::min(offers_.size() - current_, items_per_enumerate());
  if (!count) {
    return X_ERROR_NO_MORE_FILES;
  }
  const bool old_layout = kind_ == 4;
  const uint32_t kOffer = old_layout ? 0x68 : 0x70;
  if (buffer_size < count * (old_layout ? kOldItemSize : kItemSize)) {
    return X_ERROR_INSUFFICIENT_BUFFER;
  }
  std::memset(buffer_data, 0, buffer_size);
  const uint32_t guest =
      kernel_state()->memory()->HostToGuestVirtual(buffer_data);
  uint32_t at = static_cast<uint32_t>(count * kOffer);
  const uint32_t title_id = kernel_state()->title_id();
  std::u16string title_name =
      xe::to_utf16(kernel_state()->emulator()->title_name());
  // A string (with its terminator) into the buffer: its length in characters
  // at len_at, its address at ptr_at.
  auto put = [&](uint8_t* o, uint32_t len_at, uint32_t ptr_at,
                 std::u16string text, size_t max_chars) {
    if (text.size() > max_chars) {
      text.resize(max_chars);
    }
    const uint32_t bytes = static_cast<uint32_t>((text.size() + 1) * 2);
    if (at + bytes > buffer_size) {
      return;
    }
    for (size_t i = 0; i < text.size(); ++i) {
      xe::store_and_swap<uint16_t>(buffer_data + at + i * 2, text[i]);
    }
    xe::store_and_swap<uint32_t>(o + len_at,
                                 static_cast<uint32_t>(text.size() + 1));
    xe::store_and_swap<uint32_t>(o + ptr_at, guest + at);
    at += (bytes + 3) & ~3u;
  };
  for (size_t i = 0; i < count; ++i) {
    const Offer& of = offers_[current_ + i];
    uint8_t* o = buffer_data + i * kOffer;
    xe::store_and_swap<uint64_t>(o + 0x00, of.offer_id);
    xe::store_and_swap<uint32_t>(o + 0x18, of.type);
    std::memcpy(o + 0x1C, of.content_id, 20);
    xe::store_and_swap<uint32_t>(o + 0x30, 1);           // unrestricted
    xe::store_and_swap<uint32_t>(o + 0x34, 0xFFFFFFFF);  // licence mask
    xe::store_and_swap<uint32_t>(o + 0x38, title_id);
    xe::store_and_swap<uint32_t>(o + 0x3C, 0);  // category
    xe::store_and_swap<uint32_t>(o + 0x48, of.purchased ? 1 : 0);
    xe::store_and_swap<uint32_t>(o + 0x4C, of.package_size);
    xe::store_and_swap<uint32_t>(o + 0x50, of.install_size);
    put(o, 0x10, 0x14, of.name, 100);
    put(o, 0x40, 0x44, title_name, 60);
    put(o, 0x54, 0x58, of.sell_text, 900);
    if (old_layout) {
      xe::store_and_swap<uint32_t>(o + 0x64, of.points);
    } else {
      xe::store_and_swap<uint32_t>(o + 0x6C, of.points);
      put(o, 0x64, 0x68, of.price_text, 30);
    }
  }
  current_ += count;
  if (written_count) {
    *written_count = static_cast<uint32_t>(count);
  }
  return X_ERROR_SUCCESS;
}

}  // namespace kernel
}  // namespace xe

/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Basically360: the avatar items the user owns.                              *
 ******************************************************************************
 */

#include "xenia/kernel/xam/b360_avatar_closet.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>

#include "xenia/base/byte_order.h"
#include "xenia/base/filesystem.h"
#include "xenia/base/logging.h"
#include "xenia/base/string.h"
#include "xenia/base/utf8.h"
#include "xenia/emulator.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/util/shim_utils.h"
#include "xenia/kernel/xam/content_manager.h"
#include "xenia/kernel/xam/xcontent/xcontent_package.h"
#include "xenia/kernel/xam/xcontent/xcontent_package_directory.h"

namespace xe {
namespace kernel {
namespace xam {
namespace b360closet {

namespace {

constexpr char kTypeFolder[] = "00009000";

std::mutex mutex_;
// What's been read of the packages, by path (their headers don't change).
std::map<std::filesystem::path, Owned> known_;

std::filesystem::path ContentRoot() {
  return kernel_state()->emulator()->content_root() / kCommonContentDirectory;
}

// 32 hexadecimal digits, with or without the dashes.
bool ParseId(std::string_view text, std::array<uint8_t, 16>* id) {
  size_t digits = 0;
  for (char c : text) {
    if (c == '-') {
      continue;
    }
    const int value = c >= '0' && c <= '9'   ? c - '0'
                      : c >= 'a' && c <= 'f' ? c - 'a' + 10
                      : c >= 'A' && c <= 'F' ? c - 'A' + 10
                                             : -1;
    if (value < 0 || digits == 32) {
      return false;
    }
    uint8_t& byte = (*id)[digits / 2];
    byte = digits % 2 ? uint8_t(byte | value) : uint8_t(value << 4);
    ++digits;
  }
  return digits == 32;
}

std::string Digits(const std::array<uint8_t, 16>& id) {
  std::string text;
  for (uint8_t byte : id) {
    text += fmt::format("{:02X}", byte);
  }
  return text;
}

std::filesystem::path PathOf(const std::array<uint8_t, 16>& id) {
  const std::string digits = Digits(id);
  return ContentRoot() / digits.substr(24) / kTypeFolder / digits;
}

// The model's file is a list of blocks, little endian, each with its type, size
// and a 1 in front. The first (8) says what it is: a version, the body, a 1,
// the parts of the avatar it goes on, its sub category and the skeletons it
// fits. An item with colours to pick from has them next (7).
struct Model {
  uint32_t sub_category = 0;
  uint32_t colours = 0;
  uint8_t skeletons = 0;
};

bool ReadModel(const std::vector<uint8_t>& data, Model* model) {
  constexpr size_t kAbout = 0x20, kAboutBlock = 8;
  constexpr size_t kColours = 0x3C, kColoursBlock = 7;
  constexpr size_t kBlockHeader = 12;
  if (data.size() < 0x60 || std::memcmp(data.data(), "STRB", 4)) {
    return false;
  }
  const auto word = [&](size_t at) {
    return uint32_t(data[at] | data[at + 1] << 8 | data[at + 2] << 16 |
                    uint32_t(data[at + 3]) << 24);
  };
  if (word(kAbout) != kAboutBlock) {
    return false;
  }
  model->sub_category = word(kAbout + kBlockHeader + 10);
  model->skeletons = data[kAbout + kBlockHeader + 14];
  if (word(kColours) == kColoursBlock) {
    model->colours = word(kColours + kBlockHeader);
  }
  return true;
}

Owned Describe(const std::filesystem::path& path,
               const std::array<uint8_t, 16>& id) {
  Owned owned;
  owned.id = id;
  owned.path = path;
  if (auto package = kernel_state()->content_manager()->OpenPackage(path)) {
    const auto& metadata = *package->GetContainerMetadata();
    const auto& asset = metadata.metadata_v2.avatar_asset_data;
    owned.name = package->GetContentMetadata().display_name();
    // (Kept little endian on the console, unlike the rest of the header.)
    owned.sub_category = xe::byte_swap(asset.sub_category.get());
    owned.colourable = asset.colorizable != 0;
    owned.skeletons = asset.skeleton_version_mask;
  }
  if (owned.name.empty()) {
    owned.name = u"Avatar item";
  }
  return owned;
}

bool WriteFile(const std::filesystem::path& path,
               const std::vector<uint8_t>& data) {
  auto file = xe::filesystem::OpenFile(path, "wb");
  if (!file) {
    return false;
  }
  const bool written =
      std::fwrite(data.data(), 1, data.size(), file) == data.size();
  return !std::fclose(file) && written;
}

}  // namespace

uint32_t Owned::mask() const { return xe::load_and_swap<uint32_t>(id.data()); }

uint32_t Owned::body() const { return id[7] & 0xF; }

std::vector<Owned> All() {
  std::vector<Owned> all;
  std::lock_guard<std::mutex> lock(mutex_);
  for (const auto& title : xe::filesystem::ListDirectories(ContentRoot())) {
    const auto folder = title.path / title.name / kTypeFolder;
    std::error_code error;
    if (!std::filesystem::is_directory(folder, error)) {
      continue;
    }
    for (const auto& entry : xe::filesystem::ListFiles(folder)) {
      std::array<uint8_t, 16> id;
      if (!ParseId(xe::path_to_utf8(entry.name), &id)) {
        continue;
      }
      const auto path = folder / entry.name;
      auto it = known_.find(path);
      if (it == known_.end()) {
        it = known_.emplace(path, Describe(path, id)).first;
      }
      all.push_back(it->second);
    }
  }
  std::stable_sort(all.begin(), all.end(), [](const Owned& a, const Owned& b) {
    return a.name < b.name;
  });
  return all;
}

bool Owns(std::string_view id) {
  std::array<uint8_t, 16> bytes;
  std::error_code error;
  return ParseId(id, &bytes) && std::filesystem::exists(PathOf(bytes), error);
}

bool Read(std::string_view id, bool picture, std::vector<uint8_t>* out) {
  std::array<uint8_t, 16> bytes;
  std::error_code error;
  if (!ParseId(id, &bytes)) {
    return false;
  }
  const auto path = PathOf(bytes);
  const char* name = picture ? b360items::kPictureName : b360items::kAssetName;
  if (std::filesystem::is_directory(path, error)) {
    return b360items::ReadFile(path / name, out);
  }
  if (!std::filesystem::exists(path, error)) {
    return false;
  }
  // The console's own package.
  return b360items::ReadPackageFile(path, name, out);
}

bool Add(const b360items::Collection& items, const b360items::Item& item) {
  std::array<uint8_t, 16> id;
  std::vector<uint8_t> model;
  const std::vector<uint8_t> picture = b360items::PictureOf(item, false);
  if (!ParseId(item.id, &id) || !b360items::ReadAsset(item, &model)) {
    XELOGW("Basically360 avatar closet: {} can't be read", item.id);
    return false;
  }
  Model about;
  if (!ReadModel(model, &about)) {
    XELOGW("Basically360 avatar closet: {} isn't an avatar item", item.id);
    return false;
  }

  const auto path = PathOf(id);
  std::error_code error;
  std::filesystem::create_directories(path, error);
  if (error || !WriteFile(path / b360items::kAssetName, model) ||
      !WriteFile(path / b360items::kPictureName, picture)) {
    XELOGW("Basically360 avatar closet: {} can't be written",
           xe::path_to_utf8(path));
    return false;
  }

  auto container = std::make_unique<XContentContainerHeader>();
  std::memset(container.get(), 0, sizeof(*container));
  auto& header = container->content_header;
  header.magic = XContentPackageType::kCon;
  header.header_size = sizeof(XContentHeader) + sizeof(XContentMetadata);
  auto& metadata = container->content_metadata;
  metadata.content_type = XContentType::kAvatarItem;
  metadata.metadata_version = 2;
  metadata.content_size = model.size() + picture.size();
  metadata.data_file_count = 1;
  metadata.volume_type = XContentVolumeType::kStfs;
  metadata.execution_info.title_id = item.title_id();
  auto& asset = metadata.metadata_v2.avatar_asset_data;
  asset.sub_category = xe::byte_swap(about.sub_category);
  asset.colorizable = xe::byte_swap(uint32_t(about.colours > 1));
  std::memcpy(asset.asset_id, id.data(), id.size());
  asset.skeleton_version_mask = about.skeletons;
  metadata.set_display_name(XLanguage::kEnglish, xe::to_utf16(item.title));
  metadata.set_description(XLanguage::kEnglish, xe::to_utf16(item.description));
  if (const auto game = items.games.find(item.title_id());
      game != items.games.end()) {
    metadata.set_title_name(xe::to_utf16(game->second));
  } else {
    metadata.set_title_name(xe::to_utf16(item.shelf));
  }
  if (picture.size() <= XContentMetadata::kThumbLengthV2) {
    metadata.thumbnail_size = uint32_t(picture.size());
    metadata.title_thumbnail_size = uint32_t(picture.size());
    std::copy(picture.begin(), picture.end(), metadata.thumbnail);
    std::copy(picture.begin(), picture.end(), metadata.title_thumbnail);
  }
  container->set_file_name(Digits(id));
  const auto header_path = path.parent_path().parent_path() /
                           kGameContentHeaderDirName / kTypeFolder /
                           (Digits(id) + ".header");
  if (ContentManager::ExtractContentHeader(header_path, *container)) {
    XELOGW("Basically360 avatar closet: {} can't be written",
           xe::path_to_utf8(header_path));
    return false;
  }
  {
    std::lock_guard<std::mutex> lock(mutex_);
    known_.erase(path);
  }
  XELOGI("Basically360 avatar closet: \"{}\" ({}) added", item.title, item.id);
  return true;
}

}  // namespace b360closet
}  // namespace xam
}  // namespace kernel
}  // namespace xe

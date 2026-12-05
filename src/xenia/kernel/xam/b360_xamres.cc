/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Basically360: the real xam.xex's resources from the user's own copy.      *
 ******************************************************************************
 */

#include "xenia/kernel/xam/b360_xamres.h"

#include <cstring>
#include <filesystem>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "xenia/base/cvar.h"
#include "xenia/base/filesystem.h"
#include "xenia/base/logging.h"
#include "xenia/base/string.h"
#include "xenia/base/utf8.h"
#include "xenia/cpu/lzx.h"
#include "xenia/cpu/xex_module.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/util/shim_utils.h"
#include "xenia/kernel/util/xex2_info.h"
#include "xenia/vfs/devices/host_path_entry.h"

DEFINE_path(b360_xam_xex, "",
            "Basically360: the console's own xam.xex (17559), read for its "
            "resources (the dashboard's loading ring, gamer card frames...). "
            "Empty: xam.xex beside the title's own xex.",
            "Kernel");

namespace xe {
namespace kernel {
namespace xam {
namespace b360 {

namespace {

std::mutex mutex_;
bool tried_ = false;
std::vector<uint8_t> image_;  // the decompressed image
uint32_t load_address_ = 0;
struct Resource {
  uint32_t address;
  uint32_t size;
  uint32_t guest = 0;  // its copy in guest memory, once asked for
};
std::map<std::string, Resource> resources_;

std::filesystem::path FindXamXex() {
  if (!cvars::b360_xam_xex.empty()) {
    return cvars::b360_xam_xex;
  }
  // The 360's dashboard's folder holds its xam.xex too (Chris's "Metro
  // Dashboard 17559": dash.xex, xam.xex).
  auto entry = kernel_state()->file_system()->ResolvePath("game:\\xam.xex");
  if (auto host = dynamic_cast<vfs::HostPathEntry*>(entry)) {
    return host->host_path();
  }
  return {};
}

// The image of an unencrypted xex (basic or LZX compression, or none): the
// console's own system files are stored that way.
bool ReadImage(const std::vector<uint8_t>& file) {
  if (file.size() < sizeof(xex2_header)) {
    return false;
  }
  auto header = reinterpret_cast<const xex2_header*>(file.data());
  if (header->magic != cpu::kXEX2Signature ||
      header->header_size > file.size() ||
      header->security_offset + sizeof(xex2_security_info) > file.size()) {
    XELOGW("Basically360: xam.xex isn't an XEX2 file");
    return false;
  }
  auto security = reinterpret_cast<const xex2_security_info*>(
      file.data() + header->security_offset);
  load_address_ = security->load_address;
  const uint32_t image_size = security->image_size;
  xex2_opt_file_format_info* format = nullptr;
  if (!cpu::XexModule::GetOptHeader(header, XEX_HEADER_FILE_FORMAT_INFO,
                                    &format) ||
      !format) {
    return false;
  }
  if (format->encryption_type != XEX_ENCRYPTION_NONE) {
    XELOGW("Basically360: xam.xex is encrypted - not read");
    return false;
  }
  const uint8_t* src = file.data() + header->header_size;
  const size_t src_size = file.size() - header->header_size;
  image_.assign(image_size, 0);
  switch (format->compression_type) {
    case XEX_COMPRESSION_NONE:
      std::memcpy(image_.data(), src, std::min<size_t>(src_size, image_size));
      return true;
    case XEX_COMPRESSION_BASIC: {
      const uint32_t count = (format->info_size - 8) / 8;
      size_t in = 0, out = 0;
      for (uint32_t i = 0; i < count; ++i) {
        const auto& block = format->compression_info.basic.blocks[i];
        const uint32_t data_size = block.data_size;
        if (in + data_size > src_size || out + data_size > image_size) {
          return false;
        }
        std::memcpy(image_.data() + out, src + in, data_size);
        in += data_size;
        out += data_size + block.zero_size;
      }
      return true;
    }
    case XEX_COMPRESSION_NORMAL: {
      // De-block (each block: its size, its hash, then 2-byte-sized chunks),
      // then LZX.
      std::vector<uint8_t> packed;
      packed.reserve(src_size);
      const auto& normal = format->compression_info.normal;
      xex2_compressed_block_info block = normal.first_block;
      size_t at = 0;
      while (block.block_size) {
        if (at + block.block_size > src_size || block.block_size < 24) {
          return false;
        }
        const uint8_t* p = src + at;
        const uint8_t* end = p + block.block_size;
        xex2_compressed_block_info next;
        std::memcpy(&next, p, sizeof(next));
        p += 24;
        while (p + 2 <= end) {
          const size_t chunk = (size_t(p[0]) << 8) | p[1];
          p += 2;
          if (!chunk || p + chunk > end) {
            break;
          }
          packed.insert(packed.end(), p, p + chunk);
          p += chunk;
        }
        at += block.block_size;
        block = next;
      }
      return lzx_decompress(packed.data(), packed.size(), image_.data(),
                            image_size, normal.window_size, nullptr, 0) == 0;
    }
    default:
      return false;
  }
}

void Load() {
  tried_ = true;
  auto path = FindXamXex();
  if (path.empty() || !std::filesystem::exists(path)) {
    XELOGI("Basically360: no xam.xex to read xam's resources from");
    return;
  }
  std::vector<uint8_t> file;
  {
    FILE* f = xe::filesystem::OpenFile(path, "rb");
    if (!f) {
      XELOGW("Basically360: can't open {}", xe::path_to_utf8(path));
      return;
    }
    std::fseek(f, 0, SEEK_END);
    file.resize(size_t(std::ftell(f)));
    std::fseek(f, 0, SEEK_SET);
    file.resize(std::fread(file.data(), 1, file.size(), f));
    std::fclose(f);
  }
  if (!ReadImage(file)) {
    XELOGW("Basically360: couldn't read {}'s image", xe::path_to_utf8(path));
    image_.clear();
    return;
  }
  auto header = reinterpret_cast<const xex2_header*>(file.data());
  xex2_opt_resource_info* info = nullptr;
  if (cpu::XexModule::GetOptHeader(header, XEX_HEADER_RESOURCE_INFO, &info) &&
      info) {
    const uint32_t count = (info->size - 4) / sizeof(xex2_resource);
    for (uint32_t i = 0; i < count; ++i) {
      const auto& r = info->resources[i];
      std::string name(r.name, strnlen(r.name, 8));
      const uint32_t address = r.address;
      const uint32_t size = r.size;
      if (address >= load_address_ &&
          size_t(address - load_address_) + size <= image_.size()) {
        resources_[name] = Resource{address, size};
      }
    }
  }
  XELOGI("Basically360: xam's resources from {} ({} sections)",
         xe::path_to_utf8(path), resources_.size());
}

}  // namespace

bool XamSection(std::string_view name, uint32_t* data_ptr, uint32_t* size) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!tried_) {
    Load();
  }
  auto it = resources_.find(std::string(name.substr(0, name.find('\0'))));
  if (it == resources_.end()) {
    return false;
  }
  auto& r = it->second;
  if (!r.guest) {
    auto memory = kernel_state()->memory();
    r.guest = memory->SystemHeapAlloc(r.size, 0x1000);
    if (!r.guest) {
      return false;
    }
    std::memcpy(memory->TranslateVirtual(r.guest),
                image_.data() + (r.address - load_address_), r.size);
  }
  if (data_ptr) {
    *data_ptr = r.guest;
  }
  if (size) {
    *size = r.size;
  }
  return true;
}

bool XamImageBytes(uint32_t address, uint32_t size, std::vector<uint8_t>* out) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!tried_) {
    Load();
  }
  if (image_.empty() || address < load_address_ ||
      size_t(address - load_address_) + size > image_.size()) {
    return false;
  }
  const uint8_t* from = image_.data() + (address - load_address_);
  out->assign(from, from + size);
  return true;
}

bool XamFile(std::string_view section, std::string_view name,
             uint32_t* data_ptr, uint32_t* size) {
  uint32_t base = 0, length = 0;
  if (!XamSection(section, &base, &length) || length < 22) {
    return false;
  }
  const uint8_t* b = kernel_state()->memory()->TranslateVirtual(base);
  auto be32 = [&](size_t o) {
    return (uint32_t(b[o]) << 24) | (uint32_t(b[o + 1]) << 16) |
           (uint32_t(b[o + 2]) << 8) | b[o + 3];
  };
  if (std::memcmp(b, "XUIZ", 4) != 0) {
    return false;
  }
  // "XUIZ", version, total size, 0, table size (u32), file count (u16), then
  // {u32 size, u32 offset, u8 name length, name}; the files follow the table.
  const size_t table = be32(16);
  const uint32_t count = (uint32_t(b[20]) << 8) | b[21];
  const size_t files = 22 + table;
  size_t p = 22;
  for (uint32_t i = 0; i < count && p + 9 <= length; ++i) {
    const uint32_t file_size = be32(p);
    const uint32_t offset = be32(p + 4);
    const size_t name_length = b[p + 8];
    if (p + 9 + name_length > length) {
      break;
    }
    std::string_view file_name(reinterpret_cast<const char*>(b + p + 9),
                               name_length);
    p += 9 + name_length;
    if (xe::utf8::equal_case(file_name, name) &&
        files + offset + file_size <= length) {
      if (data_ptr) {
        *data_ptr = base + uint32_t(files + offset);
      }
      if (size) {
        *size = file_size;
      }
      return true;
    }
  }
  return false;
}

}  // namespace b360
}  // namespace xam
}  // namespace kernel
}  // namespace xe

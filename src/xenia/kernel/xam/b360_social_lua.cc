/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Basically360: the Friends and Avatar Store tiles on the Metro dashboards'  *
 * built-in Social page.                                                      *
 ******************************************************************************
 */

#include "xenia/kernel/xam/b360_social_lua.h"

#include <bit>
#include <cstring>
#include <map>
#include <mutex>
#include <optional>
#include <string_view>
#include <utility>

#include "xenia/base/logging.h"
#include "xenia/base/memory.h"
#include "xenia/base/utf8.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/util/shim_utils.h"
#include "xenia/kernel/xam/b360_avatar_editor.h"
#include "xenia/kernel/xam/b360_online.h"
#include "xenia/kernel/xam/b360_xamlle.h"

namespace xe {
namespace kernel {
namespace xam {
namespace b360 {

namespace {
constexpr std::string_view kSectionName = "soclua";
constexpr std::string_view kPageName = "HubChannel.lub";
constexpr const char* kFriendsModule = "Guide.Friends.xex";
constexpr std::string_view kFriendsIcon = "sharedres://ico_32x_Friend.png";
constexpr std::string_view kStoreIcon =
    "common://ico_32x_AvatarMarketplace.png";

// Compiled Lua 5.1 as the console has it: big-endian, 4-byte int, size_t and
// instructions, 8-byte numbers.
constexpr uint8_t kLuaHeader[] = {0x1B, 'L',  'u',  'a',  0x51, 0x00,
                                  0x00, 0x04, 0x04, 0x04, 0x08, 0x00};
enum LuaOp : uint32_t {
  kLoadConstant = 1,
  kGetGlobal = 5,
  kGetTable = 6,
  kSetTable = 9,
  kNewTable = 10,
  kJump = 22,
  kReturn = 30,
  kSetList = 34,
};
constexpr uint32_t kConstant = 0x100;  // a B or C operand that's a constant
constexpr uint32_t kMaxDepth = 32;
constexpr uint32_t kImageHeap = 0x90000000;

constexpr uint32_t Op(LuaOp op, uint32_t a, uint32_t b, uint32_t c) {
  return op | a << 6 | c << 14 | b << 23;
}
constexpr uint32_t OpBx(LuaOp op, uint32_t a, uint32_t bx) {
  return op | a << 6 | bx << 14;
}
// The jump at instruction from goes on at instruction to.
constexpr uint32_t OpJump(size_t from, size_t to) {
  return OpBx(kJump, 0, static_cast<uint32_t>(to - from - 1 + 0x1FFFF));
}

struct LuaConstant {
  uint8_t type = 0;  // 0 nil, 1 boolean, 3 number, 4 string
  bool truth = false;
  std::string_view text;
};

struct LuaFunction {
  size_t stack_at = 0;       // the number of registers (a byte)
  size_t code_at = 0;        // the instructions' count, then they follow
  size_t constants_at = 0;   // the constants' count
  size_t constants_end = 0;  // where the next constant would go
  size_t lines_at = 0;       // the line numbers' count
  std::vector<uint32_t> code;
  std::vector<LuaConstant> constants;
  uint32_t lines = 0;
};

class LuaReader {
 public:
  explicit LuaReader(std::string_view data) : data_(data) {}

  // Every function of the chunk, or nothing if it isn't one.
  std::optional<std::vector<LuaFunction>> Read() {
    std::vector<LuaFunction> functions;
    if (data_.size() < sizeof(kLuaHeader) ||
        std::memcmp(data_.data(), kLuaHeader, sizeof(kLuaHeader)) != 0) {
      return std::nullopt;
    }
    at_ = sizeof(kLuaHeader);
    if (!Function(&functions, 0)) {
      return std::nullopt;
    }
    return functions;
  }

 private:
  bool Skip(size_t bytes) {
    if (bytes > data_.size() - at_) {
      return false;
    }
    at_ += bytes;
    return true;
  }
  bool Byte(uint8_t* value) {
    const size_t at = at_;
    if (!Skip(1)) {
      return false;
    }
    *value = static_cast<uint8_t>(data_[at]);
    return true;
  }
  bool Int(uint32_t* value) {
    const size_t at = at_;
    if (!Skip(4)) {
      return false;
    }
    *value = xe::load_and_swap<uint32_t>(data_.data() + at);
    return true;
  }
  bool Text(std::string_view* text) {
    uint32_t length;
    if (!Int(&length)) {
      return false;
    }
    const size_t at = at_;
    if (!Skip(length)) {
      return false;
    }
    // (With its closing zero.)
    *text = data_.substr(at, length ? length - 1 : 0);
    return true;
  }

  bool Function(std::vector<LuaFunction>* functions, uint32_t depth) {
    LuaFunction f;
    std::string_view text;
    uint32_t count;
    if (depth > kMaxDepth || !Text(&text) || !Skip(8 + 3)) {
      return false;
    }
    f.stack_at = at_;
    if (!Skip(1)) {
      return false;
    }
    f.code_at = at_;
    if (!Int(&count) || count > (data_.size() - at_) / 4) {
      return false;
    }
    f.code.resize(count);
    for (auto& instruction : f.code) {
      Int(&instruction);
    }
    f.constants_at = at_;
    if (!Int(&count) || count > data_.size() - at_) {
      return false;
    }
    f.constants.resize(count);
    for (auto& constant : f.constants) {
      uint8_t truth;
      if (!Byte(&constant.type)) {
        return false;
      }
      switch (constant.type) {
        case 0:
          break;
        case 1:
          if (!Byte(&truth)) {
            return false;
          }
          constant.truth = truth != 0;
          break;
        case 3:
          if (!Skip(8)) {
            return false;
          }
          break;
        case 4:
          if (!Text(&constant.text)) {
            return false;
          }
          break;
        default:
          return false;
      }
    }
    f.constants_end = at_;
    if (!Int(&count)) {
      return false;
    }
    for (uint32_t i = 0; i < count; ++i) {
      if (!Function(functions, depth + 1)) {
        return false;
      }
    }
    f.lines_at = at_;
    if (!Int(&f.lines) || f.lines > (data_.size() - at_) / 4 ||
        !Skip(size_t(f.lines) * 4) || !Int(&count)) {
      return false;
    }
    for (uint32_t i = 0; i < count; ++i) {
      if (!Text(&text) || !Skip(8)) {
        return false;
      }
    }
    if (!Int(&count)) {
      return false;
    }
    for (uint32_t i = 0; i < count; ++i) {
      if (!Text(&text)) {
        return false;
      }
    }
    functions->push_back(std::move(f));
    return true;
  }

  std::string_view data_;
  size_t at_ = 0;
};

void PutInt(std::string* out, uint32_t value) {
  char bytes[4];
  xe::store_and_swap<uint32_t>(bytes, value);
  out->append(bytes, sizeof(bytes));
}

// The page's code with the tile that has this icon as a button for user (one of
// the numbers in b360_social_lua.h), or nothing if the tile isn't in it.
std::optional<std::string> PatchPage(std::string_view page,
                                     std::string_view icon, uint32_t user) {
  const auto functions = LuaReader(page).Read();
  if (!functions) {
    return std::nullopt;
  }
  for (const auto& f : *functions) {
    // The tile's description, made one line at a time:
    //   SlotType = "promo", Icon = <icon>, ..., ForwardInput = true
    const auto key_is = [&](size_t index, std::string_view key) {
      const uint32_t code = f.code[index];
      const uint32_t b = code >> 23;
      return (code & 0x3F) == kSetTable && b >= kConstant &&
             b - kConstant < f.constants.size() &&
             f.constants[b - kConstant].text == key;
    };
    const auto value = [&](size_t index) {
      const uint32_t c = f.code[index] >> 14 & 0x1FF;
      return c >= kConstant && c - kConstant < f.constants.size()
                 ? f.constants[c - kConstant]
                 : LuaConstant();
    };
    size_t type_at = 0;
    size_t forward_at = 0;
    for (size_t i = 1; i < f.code.size() && !forward_at; ++i) {
      if (!key_is(i, "Icon") || value(i).text != icon ||
          !key_is(i - 1, "SlotType") || value(i - 1).text != "promo") {
        continue;
      }
      type_at = i - 1;
      for (size_t j = i + 1; j < f.code.size() && j < i + 8; ++j) {
        if ((f.code[j] & 0x3F) != kSetTable) {
          break;
        }
        if (key_is(j, "ForwardInput")) {
          forward_at = j;
          break;
        }
      }
    }
    if (!forward_at) {
      continue;
    }
    const uint32_t tile = f.code[type_at] >> 6 & 0xFF;
    // Three more registers, all free here: the description is the last thing
    // put together before the call that makes the tile.
    if (static_cast<uint8_t>(page[f.stack_at]) < tile + 4 ||
        (f.lines && f.lines != f.code.size())) {
      return std::nullopt;
    }

    std::string new_constants;
    uint32_t constants = static_cast<uint32_t>(f.constants.size());
    const auto constant = [&](std::string_view text) {
      for (uint32_t i = 0; i < f.constants.size(); ++i) {
        if (f.constants[i].type == 4 && f.constants[i].text == text) {
          return i;
        }
      }
      new_constants.push_back(4);
      PutInt(&new_constants, static_cast<uint32_t>(text.size() + 1));
      new_constants.append(text);
      new_constants.push_back(0);
      return constants++;
    };
    const uint32_t button = constant("button") | kConstant;
    const uint32_t slot_type = constant("SlotType") | kConstant;
    const uint32_t press_action = constant("PressAction") | kConstant;
    const uint32_t press_params = constant("PressParams") | kConstant;
    const uint32_t social = constant("Social");
    const uint32_t launch = constant("LaunchAvatarEditor") | kConstant;
    const uint32_t number_at = constants++;
    new_constants.push_back(3);
    char number[8];
    xe::store_and_swap<uint64_t>(
        number, std::bit_cast<uint64_t>(static_cast<double>(user)));
    new_constants.append(number, sizeof(number));
    if (constants > kConstant) {
      return std::nullopt;
    }

    // In place of ForwardInput (which leaves the press to the tile's scene):
    //   PressAction = Social.LaunchAvatarEditor
    //   PressParams = {user}
    // from the function's end and back. It has to end with a RETURN.
    std::vector<uint32_t> code = f.code;
    code[type_at] = Op(kSetTable, tile, slot_type, button);
    code[forward_at] = OpJump(forward_at, code.size());
    const uint32_t r1 = tile + 1, r2 = tile + 2, r3 = tile + 3;
    code.insert(code.end(), {
                                OpBx(kGetGlobal, r1, social),
                                Op(kGetTable, r1, r1, launch),
                                Op(kSetTable, tile, press_action, r1),
                                Op(kNewTable, r2, 1, 0),
                                OpBx(kLoadConstant, r3, number_at),
                                Op(kSetList, r2, 1, 1),
                                Op(kSetTable, tile, press_params, r2),
                            });
    code.push_back(OpJump(code.size(), forward_at + 1));
    code.push_back(Op(kReturn, 0, 1, 0));

    std::string out(page.substr(0, f.code_at));
    PutInt(&out, static_cast<uint32_t>(code.size()));
    for (const uint32_t instruction : code) {
      PutInt(&out, instruction);
    }
    PutInt(&out, constants);
    out.append(
        page.substr(f.constants_at + 4, f.constants_end - f.constants_at - 4));
    out.append(new_constants);
    out.append(page.substr(f.constants_end, f.lines_at - f.constants_end));
    if (f.lines) {
      // The new instructions belong to the line they replace.
      const size_t lines_end = f.lines_at + 4 + size_t(f.lines) * 4;
      const auto line = page.substr(f.lines_at + 4 + forward_at * 4, 4);
      PutInt(&out, static_cast<uint32_t>(code.size()));
      out.append(page.substr(f.lines_at + 4, size_t(f.lines) * 4));
      for (size_t i = f.code.size(); i < code.size(); ++i) {
        out.append(line);
      }
      out.append(page.substr(lines_end));
    } else {
      out.append(page.substr(f.lines_at));
    }
    return out;
  }
  return std::nullopt;
}

std::mutex mutex_;
// Guest address of the dashboard's section -> the copy and its size (or the
// section itself when there was nothing to change).
std::map<uint32_t, std::pair<uint32_t, uint32_t>> copies_;
}  // namespace

bool AddSocialButtons(std::vector<uint8_t>* package, bool friends, bool store) {
  // "XUIZ", version, whole size, 0, the file list's size, the files' count;
  // then for each file its size, its place after the list, and its name.
  constexpr size_t kListAt = 0x16;
  auto& data = *package;
  if (data.size() < kListAt || std::memcmp(data.data(), "XUIZ", 4) != 0) {
    return false;
  }
  const uint32_t list_size = xe::load_and_swap<uint32_t>(data.data() + 0x10);
  const uint16_t files = xe::load_and_swap<uint16_t>(data.data() + 0x14);
  if (list_size > data.size() - kListAt) {
    return false;
  }
  const size_t files_at = kListAt + list_size;
  size_t at = kListAt;
  for (uint16_t i = 0; i < files; ++i) {
    if (at + 9 > files_at || at + 9 + data[at + 8] > files_at) {
      return false;
    }
    const std::string_view name(
        reinterpret_cast<const char*>(data.data()) + at + 9, data[at + 8]);
    if (!xe::utf8::equal_case(name, kPageName)) {
      at += 9 + name.size();
      continue;
    }
    const uint32_t size = xe::load_and_swap<uint32_t>(data.data() + at);
    const uint32_t offset = xe::load_and_swap<uint32_t>(data.data() + at + 4);
    if (offset > data.size() - files_at ||
        size > data.size() - files_at - offset) {
      return false;
    }
    std::string page(
        reinterpret_cast<const char*>(data.data()) + files_at + offset, size);
    bool changed = false;
    const auto button = [&](std::string_view icon, uint32_t user) {
      if (auto patched = PatchPage(page, icon, user)) {
        page = std::move(*patched);
        changed = true;
      }
    };
    if (friends) {
      button(kFriendsIcon, kFriendsPageUser);
    }
    if (store) {
      button(kStoreIcon, kAvatarStoreUser);
    }
    if (!changed) {
      return false;
    }
    // The new page goes last; the old one stays where it was, unused.
    xe::store_and_swap<uint32_t>(data.data() + at,
                                 static_cast<uint32_t>(page.size()));
    xe::store_and_swap<uint32_t>(data.data() + at + 4,
                                 static_cast<uint32_t>(data.size() - files_at));
    data.insert(data.end(), page.begin(), page.end());
    xe::store_and_swap<uint32_t>(data.data() + 8,
                                 static_cast<uint32_t>(data.size()));
    return true;
  }
  return false;
}

uint32_t PatchSocialSection(const std::string& name, uint32_t address,
                            uint32_t* size) {
  if (!address || !*size || !xe::utf8::equal_case(name, kSectionName)) {
    return address;
  }
  const bool friends =
      XamLleLoaded() && !OnlineModulePath(kFriendsModule).empty();
  const bool store = !AvatarEditorPath().empty();
  if (!friends && !store) {
    return address;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  auto found = copies_.find(address);
  if (found == copies_.end()) {
    std::pair<uint32_t, uint32_t> copy = {address, *size};
    auto* memory = kernel_state()->memory();
    const auto* section = memory->TranslateVirtual<const uint8_t*>(address);
    std::vector<uint8_t> package(section, section + *size);
    if (AddSocialButtons(&package, friends, store)) {
      // The dashboard only runs Lua from executable images (0x80000000 to
      // 0x9FFFFFFF, checked with KeGetImagePageTableEntry), so the copy goes
      // to the end of their 4 KB page heap, away from the images.
      auto* heap = memory->LookupHeap(kImageHeap);
      uint32_t guest = 0;
      if (heap->Alloc(static_cast<uint32_t>(package.size()), heap->page_size(),
                      kMemoryAllocationReserve | kMemoryAllocationCommit,
                      kMemoryProtectRead | kMemoryProtectWrite, true, &guest)) {
        std::memcpy(memory->TranslateVirtual(guest), package.data(),
                    package.size());
        copy = {guest, static_cast<uint32_t>(package.size())};
        XELOGI(
            "Basically360: the built-in Social page's tiles open Friends ({}) "
            "and the Avatar Store ({}) ({} bytes, copy at {:08X})",
            friends, store, package.size(), guest);
      }
    }
    found = copies_.emplace(address, copy).first;
  }
  *size = found->second.second;
  return found->second.first;
}

}  // namespace b360
}  // namespace xam
}  // namespace kernel
}  // namespace xe

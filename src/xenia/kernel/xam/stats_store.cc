/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Basically360 leaderboards - see stats_store.h.                             *
 ******************************************************************************
 */

#include "xenia/kernel/xam/stats_store.h"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>

#include "xenia/base/logging.h"
#include "xenia/base/string_util.h"
#include "xenia/emulator.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/util/game_info_database.h"
#include "xenia/kernel/util/shim_utils.h"
#include "xenia/kernel/xam/lan_live.h"
#include "xenia/kernel/xam/xam_state.h"
#include "xenia/xbox.h"

namespace xe {
namespace kernel {
namespace xam {
namespace stats_store {

namespace {

// A stat: its XUSER_DATA type and value (whole numbers in i, the rest in d).
struct Value {
  uint8_t type = kDataNull;
  int64_t i = 0;
  double d = 0;
  bool is_float() const { return type == kDataDouble || type == kDataFloat; }
  double num() const { return is_float() ? d : static_cast<double>(i); }
};

struct Row {
  std::string gamertag;
  std::map<uint32_t, Value> props;  // property id -> value
};

// view id -> xuid -> row
using Title = std::map<uint32_t, std::map<uint64_t, Row>>;

std::mutex mutex_;
std::map<uint32_t, Title> titles_;
std::map<uint32_t, bool> loaded_;

uint32_t CurrentTitle(uint32_t title_id) {
  return title_id ? title_id : kernel_state()->title_id();
}

std::filesystem::path FilePath(uint32_t title_id) {
  return kernel_state()->emulator()->storage_root() / "leaderboards" /
         fmt::format("{:08X}.txt", title_id);
}

// The file: one stat per line - view xuid property type value gamertag.
Title& Load(uint32_t title_id) {
  Title& t = titles_[title_id];
  if (loaded_[title_id]) {
    return t;
  }
  loaded_[title_id] = true;
  std::ifstream f(FilePath(title_id));
  std::string line;
  while (std::getline(f, line)) {
    std::istringstream s(line);
    uint32_t view = 0, prop = 0, type = 0;
    uint64_t xuid = 0;
    std::string value, gamertag;
    if (!(s >> std::hex >> view >> xuid >> prop >> type >> value)) {
      continue;
    }
    std::getline(s, gamertag);
    if (!gamertag.empty() && gamertag[0] == ' ') {
      gamertag.erase(0, 1);
    }
    Value v;
    v.type = static_cast<uint8_t>(type);
    if (v.is_float()) {
      v.d = std::strtod(value.c_str(), nullptr);
    } else {
      v.i = std::strtoll(value.c_str(), nullptr, 10);
    }
    Row& row = t[view][xuid];
    row.props[prop] = v;
    if (!gamertag.empty()) {
      row.gamertag = gamertag;
    }
  }
  return t;
}

void Save(uint32_t title_id) {
  const Title& t = titles_[title_id];
  auto path = FilePath(title_id);
  std::error_code ec;
  std::filesystem::create_directories(path.parent_path(), ec);
  auto part = path;
  part += ".part";
  {
    std::ofstream f(part, std::ios::trunc);
    for (const auto& [view, rows] : t) {
      for (const auto& [xuid, row] : rows) {
        for (const auto& [prop, v] : row.props) {
          f << fmt::format("{:08X} {:016X} {:08X} {:X} ", view, xuid, prop,
                           v.type);
          if (v.is_float()) {
            f << fmt::format("{}", v.d);
          } else {
            f << v.i;
          }
          f << " " << row.gamertag << "\n";
        }
      }
    }
  }
  std::filesystem::rename(part, path, ec);
  if (ec) {
    XELOGE("Leaderboards: couldn't save {}: {}", xe::path_to_utf8(path),
           ec.message());
  }
}

std::string GamertagOf(uint64_t xuid, uint32_t title_id) {
  auto xam = kernel_state()->xam_state();
  if (auto user = xam->GetUserProfileLive(xuid)) {
    return user->name();
  }
  if (auto user = xam->GetUserProfile(xuid)) {
    return user->name();
  }
  for (const auto& f : lan_live::Friends(title_id)) {
    if (f.xuid == xuid) {
      return f.gamertag;
    }
  }
  return "";
}

std::optional<util::GameInfoDatabase::StatsView> ViewOf(uint32_t view_id) {
  auto db = kernel_state()->emulator()->game_info_database();
  if (!db || !db->IsValid()) {
    return std::nullopt;
  }
  return db->GetStatsView(view_id);
}

// The view's field for a property (its aggregation) or a column (attribute).
const util::GameInfoDatabase::Field* FieldBy(
    const util::GameInfoDatabase::StatsView& view, uint32_t property_id,
    int attribute_id) {
  for (const auto* list :
       {&view.shared_view.column_entries, &view.shared_view.row_entries}) {
    for (const auto& field : *list) {
      if (attribute_id >= 0 ? field.attribute_id == attribute_id
                            : field.property_id == property_id) {
        return &field;
      }
    }
  }
  return nullptr;
}

Value ReadData(const uint8_t* p) {  // an XUSER_DATA
  Value v;
  v.type = p[0];
  const uint8_t* u = p + 8;
  switch (v.type) {
    case kDataInt32:
      v.i = static_cast<int32_t>(xe::load_and_swap<uint32_t>(u));
      break;
    case kDataInt64:
    case kDataDateTime:
      v.i = static_cast<int64_t>(xe::load_and_swap<uint64_t>(u));
      break;
    case kDataDouble:
      v.d = xe::load_and_swap<double>(u);
      break;
    case kDataFloat:
      v.d = xe::load_and_swap<float>(u);
      break;
    default:
      v.type = kDataNull;  // (strings and blobs aren't kept)
      break;
  }
  return v;
}

void WriteData(uint8_t* p, const Value& v) {
  std::memset(p, 0, 0x10);
  p[0] = v.type;
  uint8_t* u = p + 8;
  switch (v.type) {
    case kDataInt32:
      xe::store_and_swap<uint32_t>(u, static_cast<uint32_t>(v.i));
      break;
    case kDataInt64:
    case kDataDateTime:
      xe::store_and_swap<uint64_t>(u, static_cast<uint64_t>(v.i));
      break;
    case kDataDouble:
      xe::store_and_swap<double>(u, v.d);
      break;
    case kDataFloat:
      xe::store_and_swap<float>(u, static_cast<float>(v.d));
      break;
    default:
      p[0] = kDataNull;
      break;
  }
}

Value Aggregate(const Value& old, const Value& now, uint16_t aggregation) {
  if (old.type == kDataNull || old.type != now.type) {
    return now;
  }
  Value v = now;
  switch (static_cast<AggregationType>(aggregation)) {
    case AggregationType::kSum:
      v.i = old.i + now.i;
      v.d = old.d + now.d;
      break;
    case AggregationType::kMax:
      if (old.num() > now.num()) {
        v = old;
      }
      break;
    case AggregationType::kMin:
      if (old.num() < now.num()) {
        v = old;
      }
      break;
    default:  // kLast
      break;
  }
  return v;
}

// A row's rating: the view's rating field (attribute 0xFFFE), else its first
// column's property.
int64_t RatingOf(const util::GameInfoDatabase::StatsView* view,
                 const Row& row) {
  uint32_t prop = 0;
  if (view) {
    if (auto f = FieldBy(*view, 0, 0xFFFE)) {
      prop = f->property_id;
    } else if (!view->shared_view.column_entries.empty()) {
      prop = view->shared_view.column_entries[0].property_id;
    }
  }
  auto it = prop ? row.props.find(prop) : row.props.begin();
  if (it == row.props.end()) {
    return 0;
  }
  return it->second.is_float() ? static_cast<int64_t>(it->second.d)
                               : it->second.i;
}

}  // namespace

std::vector<Spec> ReadSpecs(uint32_t specs_ptr, uint32_t count) {
  std::vector<Spec> out;
  auto mem = kernel_state()->memory();
  for (uint32_t i = 0; i < count && specs_ptr; ++i) {
    const uint8_t* p =
        mem->TranslateVirtual<uint8_t*>(specs_ptr + i * kSpecSize);
    Spec s;
    s.view_id = xe::load_and_swap<uint32_t>(p);
    uint32_t n = std::min<uint32_t>(xe::load_and_swap<uint32_t>(p + 4), 0x40);
    for (uint32_t c = 0; c < n; ++c) {
      s.columns.push_back(xe::load_and_swap<uint16_t>(p + 8 + c * 2));
    }
    out.push_back(std::move(s));
  }
  return out;
}

uint32_t ResultsSize(const std::vector<Spec>& specs, uint32_t rows) {
  uint32_t size = kResultsSize;
  for (const auto& s : specs) {
    size += kViewSize + rows * (kRowSize + 4);
    size += rows * static_cast<uint32_t>(s.columns.size()) * (kColumnSize + 4);
  }
  return size;
}

void WriteStats(uint32_t title_id, uint64_t xuid, uint32_t view_count,
                uint32_t views_ptr) {
  title_id = CurrentTitle(title_id);
  auto mem = kernel_state()->memory();
  std::string gamertag = GamertagOf(xuid, title_id);
  std::lock_guard<std::mutex> lock(mutex_);
  Title& t = Load(title_id);
  uint32_t written = 0;
  for (uint32_t i = 0; i < view_count && views_ptr; ++i) {
    const uint8_t* vp = mem->TranslateVirtual<uint8_t*>(views_ptr + i * 12);
    uint32_t view_id = xe::load_and_swap<uint32_t>(vp);
    uint32_t prop_count = xe::load_and_swap<uint32_t>(vp + 4);
    uint32_t props_ptr = xe::load_and_swap<uint32_t>(vp + 8);
    auto view = ViewOf(view_id);
    Row& row = t[view_id][xuid];
    if (!gamertag.empty()) {
      row.gamertag = gamertag;
    }
    for (uint32_t j = 0; j < prop_count && props_ptr; ++j) {
      const uint8_t* pp = mem->TranslateVirtual<uint8_t*>(props_ptr + j * 0x18);
      uint32_t prop = xe::load_and_swap<uint32_t>(pp);
      Value v = ReadData(pp + 8);
      if (v.type == kDataNull) {
        continue;
      }
      uint16_t aggregation = 0;
      if (view) {
        if (auto f = FieldBy(*view, prop, -1)) {
          aggregation = f->aggregation_type;
        }
      }
      auto old = row.props.find(prop);
      row.props[prop] =
          old == row.props.end() ? v : Aggregate(old->second, v, aggregation);
      ++written;
    }
  }
  XELOGI("Leaderboards: {} ({:016X}) wrote {} stat(s) in {} view(s)", gamertag,
         xuid, written, view_count);
  Save(title_id);
}

uint32_t Fill(uint32_t title_id, const std::vector<Spec>& specs, Pick pick,
              const std::vector<uint64_t>& xuids, uint64_t pivot,
              uint32_t num_rows, uint32_t results_ptr, uint32_t results_size) {
  title_id = CurrentTitle(title_id);
  auto mem = kernel_state()->memory();
  std::lock_guard<std::mutex> lock(mutex_);
  Title& t = Load(title_id);

  struct Ranked {
    uint64_t xuid;
    const Row* row;
    int64_t rating;
    uint32_t rank;
  };
  struct Out {
    uint32_t view_id;
    uint32_t total;
    std::vector<Ranked> rows;
    const Spec* spec;
    std::optional<util::GameInfoDatabase::StatsView> view;
  };
  std::vector<Out> outs;
  uint32_t need = kResultsSize;
  for (const auto& spec : specs) {
    Out o{spec.view_id, 0, {}, &spec, ViewOf(spec.view_id)};
    std::vector<Ranked> all;
    auto vit = t.find(spec.view_id);
    if (vit != t.end()) {
      for (const auto& [xuid, row] : vit->second) {
        all.push_back(
            {xuid, &row, RatingOf(o.view ? &*o.view : nullptr, row), 0});
      }
    }
    std::stable_sort(all.begin(), all.end(), [](const auto& a, const auto& b) {
      return a.rating > b.rating;
    });
    for (size_t i = 0; i < all.size(); ++i) {
      all[i].rank = static_cast<uint32_t>(i + 1);
    }
    o.total = static_cast<uint32_t>(all.size());
    size_t first = 0;
    switch (pick) {
      case Pick::kXuids:
        for (const auto& r : all) {
          if (std::find(xuids.begin(), xuids.end(), r.xuid) != xuids.end()) {
            o.rows.push_back(r);
          }
        }
        break;
      case Pick::kRank:
        first = pivot ? static_cast<size_t>(pivot - 1) : 0;
        break;
      case Pick::kXuidPivot:
        for (size_t i = 0; i < all.size(); ++i) {
          if (all[i].xuid == pivot) {
            first = i > num_rows / 2 ? i - num_rows / 2 : 0;
          }
        }
        break;
      case Pick::kRating:
        first = all.size();
        for (size_t i = 0; i < all.size(); ++i) {
          if (all[i].rating <= static_cast<int64_t>(pivot)) {
            first = i;
            break;
          }
        }
        break;
    }
    if (pick != Pick::kXuids) {
      for (size_t i = first; i < all.size() && o.rows.size() < num_rows; ++i) {
        o.rows.push_back(all[i]);
      }
    }
    need += kViewSize + static_cast<uint32_t>(o.rows.size()) *
                            (kRowSize + kColumnSize * static_cast<uint32_t>(
                                                          spec.columns.size()));
    outs.push_back(std::move(o));
  }
  if (need > results_size || !results_ptr) {
    return X_ERROR_INSUFFICIENT_BUFFER;
  }

  uint8_t* base = mem->TranslateVirtual<uint8_t*>(results_ptr);
  std::memset(base, 0, results_size);
  uint32_t at = kResultsSize;
  const uint32_t views_at = at;
  at += kViewSize * static_cast<uint32_t>(outs.size());
  xe::store_and_swap<uint32_t>(base, static_cast<uint32_t>(outs.size()));
  xe::store_and_swap<uint32_t>(base + 4,
                               outs.empty() ? 0 : results_ptr + views_at);
  for (size_t v = 0; v < outs.size(); ++v) {
    const Out& o = outs[v];
    uint8_t* vp = base + views_at + v * kViewSize;
    const uint32_t rows_at = at;
    at += kRowSize * static_cast<uint32_t>(o.rows.size());
    xe::store_and_swap<uint32_t>(vp, o.view_id);
    xe::store_and_swap<uint32_t>(vp + 4, o.total);
    xe::store_and_swap<uint32_t>(vp + 8, static_cast<uint32_t>(o.rows.size()));
    xe::store_and_swap<uint32_t>(vp + 12,
                                 o.rows.empty() ? 0 : results_ptr + rows_at);
    for (size_t r = 0; r < o.rows.size(); ++r) {
      const Ranked& rk = o.rows[r];
      uint8_t* rp = base + rows_at + r * kRowSize;
      xe::store_and_swap<uint64_t>(rp, rk.xuid);
      xe::store_and_swap<uint32_t>(rp + 8, rk.rank);
      xe::store_and_swap<uint64_t>(rp + 0x10, static_cast<uint64_t>(rk.rating));
      std::string tag = rk.row->gamertag;
      if (tag.empty()) {
        tag = GamertagOf(rk.xuid, title_id);
      }
      std::strncpy(reinterpret_cast<char*>(rp + 0x18), tag.c_str(), 15);
      const auto& cols = o.spec->columns;
      xe::store_and_swap<uint32_t>(rp + 0x28,
                                   static_cast<uint32_t>(cols.size()));
      xe::store_and_swap<uint32_t>(rp + 0x2C,
                                   cols.empty() ? 0 : results_ptr + at);
      for (uint16_t col : cols) {
        uint8_t* cp = base + at;
        at += kColumnSize;
        xe::store_and_swap<uint16_t>(cp, col);
        Value val;
        if (col == 0xFFFF) {
          val.type = kDataInt32;
          val.i = rk.rank;
        } else if (col == 0xFFFE) {
          val.type = kDataInt64;
          val.i = rk.rating;
        } else if (o.view) {
          if (auto f = FieldBy(*o.view, 0, col)) {
            auto it = rk.row->props.find(f->property_id);
            if (it != rk.row->props.end()) {
              val = it->second;
            }
          }
        }
        WriteData(cp + 8, val);
      }
    }
  }
  return X_ERROR_SUCCESS;
}

}  // namespace stats_store
}  // namespace xam
}  // namespace kernel
}  // namespace xe

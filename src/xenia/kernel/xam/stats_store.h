/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Basically360 leaderboards: the stats a title writes (XSessionWriteStats)   *
 * are kept on this PC, one file per title, and read back as its leaderboards *
 * (XUserReadStats, XUserCreateStatsEnumeratorByRank/ByXuid/ByRating). There  *
 * is no Xbox LIVE here, so a leaderboard holds the profiles that played on   *
 * this PC, ranked among themselves.                                          *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XAM_STATS_STORE_H_
#define XENIA_KERNEL_XAM_STATS_STORE_H_

#include <cstdint>
#include <vector>

namespace xe {
namespace kernel {
namespace xam {
namespace stats_store {

// XUSER_DATA types.
enum : uint8_t {
  kDataContext = 0,
  kDataInt32 = 1,
  kDataInt64 = 2,
  kDataDouble = 3,
  kDataUnicode = 4,
  kDataFloat = 5,
  kDataBinary = 6,
  kDataDateTime = 7,
  kDataNull = 0xFF,
};

// Guest structure sizes (8-byte aligned, as the XDK lays them out).
constexpr uint32_t kResultsSize = 8;    // XUSER_STATS_READ_RESULTS
constexpr uint32_t kViewSize = 0x10;    // XUSER_STATS_VIEW
constexpr uint32_t kRowSize = 0x30;     // XUSER_STATS_ROW
constexpr uint32_t kColumnSize = 0x18;  // XUSER_STATS_COLUMN
constexpr uint32_t kSpecSize = 0x88;    // XUSER_STATS_SPEC

// One XUSER_STATS_SPEC: a view and the columns wanted from it.
struct Spec {
  uint32_t view_id = 0;
  std::vector<uint16_t> columns;
};

// Reads count specs from guest memory.
std::vector<Spec> ReadSpecs(uint32_t specs_ptr, uint32_t count);

// The buffer XUserReadStats / a stats enumerator needs (the title's own
// XUserReadStats wrapper works it out the same way, with a little slack).
uint32_t ResultsSize(const std::vector<Spec>& specs, uint32_t rows);

// XSessionWriteStats: buffer = session, xuid (u64 at +8), view count (+0x10),
// XSESSION_VIEW_PROPERTIES* (+0x14).
void WriteStats(uint32_t title_id, uint64_t xuid, uint32_t view_count,
                uint32_t views_ptr);

// How rows are picked.
enum class Pick { kXuids, kRank, kXuidPivot, kRating };

// Fills an XUSER_STATS_READ_RESULTS at results_ptr (results_size bytes):
// one view per spec. kXuids: the rows of those XUIDs (only the ones with
// stats); kRank: num_rows from rank `pivot`; kXuidPivot: num_rows around the
// XUID `pivot`; kRating: num_rows from the first rating <= pivot.
// Returns X_ERROR_SUCCESS, or ERROR_INSUFFICIENT_BUFFER.
uint32_t Fill(uint32_t title_id, const std::vector<Spec>& specs, Pick pick,
              const std::vector<uint64_t>& xuids, uint64_t pivot,
              uint32_t num_rows, uint32_t results_ptr, uint32_t results_size);

}  // namespace stats_store
}  // namespace xam
}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XAM_STATS_STORE_H_

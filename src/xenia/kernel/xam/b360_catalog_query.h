/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Basically360: Xbox LIVE Marketplace's older catalog service, which the     *
 * Avatar Store (b360_avatar_store) and the Kinect dashboards' Game           *
 * Marketplace (b360_game_store) ask:                                         *
 *   /Catalog/Catalog.asmx/Query?methodName=FindGames&Names=PageSize&Values=  *
 *   10&Names=MediaTypes&Values=1&Names=MediaTypes&Values=21&...              *
 * What the two have in common: reading a question, writing an answer.        *
 ******************************************************************************
 */

#ifndef XENIA_KERNEL_XAM_B360_CATALOG_QUERY_H_
#define XENIA_KERNEL_XAM_B360_CATALOG_QUERY_H_

#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace xe {
namespace kernel {
namespace xam {
namespace b360catalog {

// Paths, in lower case. The purchase history is on the console's own
// connection to Xbox LIVE, which has this host name.
constexpr char kCatalogPath[] = "/catalog/catalog.asmx/query";
constexpr char kHistoryHost[] = "live";
constexpr char kHistoryPath[] = "/xbos/history.asmx/query";

// Text for an XML element or attribute.
std::string Escaped(std::string_view text);
std::string UrlDecoded(std::string_view text);

// A question: its method and each named value, in the order they came.
struct Question {
  std::string method;
  std::map<std::string, std::vector<std::string>> values;  // names lower case

  explicit Question(std::string_view query);

  const std::vector<std::string>& All(const std::string& name) const;
  uint32_t Number(const std::string& name, uint32_t otherwise = 0) const;
  std::vector<uint32_t> Numbers(const std::string& name) const;
};

// Which part of a list of count was asked for (PageSize and PageNum).
struct Page {
  size_t from;
  size_t to;
};
Page PageOf(const Question& question, size_t count);

// An answer: its entries, how many there are in all and how many here.
std::string Feed(const std::string& entries, size_t total, size_t here);

// A title's own ID in the catalog.
std::string TitleMedia(uint32_t title_id);

}  // namespace b360catalog
}  // namespace xam
}  // namespace kernel
}  // namespace xe

#endif  // XENIA_KERNEL_XAM_B360_CATALOG_QUERY_H_

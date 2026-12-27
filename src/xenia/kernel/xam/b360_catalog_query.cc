/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Basically360: Xbox LIVE Marketplace's older catalog service.               *
 ******************************************************************************
 */

#include "xenia/kernel/xam/b360_catalog_query.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>

#include "third_party/fmt/include/fmt/format.h"
#include "xenia/base/utf8.h"

namespace xe {
namespace kernel {
namespace xam {
namespace b360catalog {

std::string Escaped(std::string_view text) {
  std::string out;
  for (char c : text) {
    switch (c) {
      case '&':
        out += "&amp;";
        break;
      case '<':
        out += "&lt;";
        break;
      case '>':
        out += "&gt;";
        break;
      case '"':
        out += "&quot;";
        break;
      default:
        out += c;
    }
  }
  return out;
}

std::string UrlDecoded(std::string_view text) {
  std::string out;
  for (size_t i = 0; i < text.size(); ++i) {
    if (text[i] == '%' && i + 2 < text.size() &&
        std::isxdigit(uint8_t(text[i + 1])) &&
        std::isxdigit(uint8_t(text[i + 2]))) {
      out += char(std::strtoul(std::string(text.substr(i + 1, 2)).c_str(),
                               nullptr, 16));
      i += 2;
    } else {
      out += text[i] == '+' ? ' ' : text[i];
    }
  }
  return out;
}

Question::Question(std::string_view query) {
  std::string name;
  size_t from = 0;
  while (from < query.size()) {
    size_t end = query.find('&', from);
    if (end == std::string_view::npos) {
      end = query.size();
    }
    const std::string_view part = query.substr(from, end - from);
    from = end + 1;
    const size_t equals = part.find('=');
    if (equals == std::string_view::npos) {
      continue;
    }
    const std::string key = utf8::lower_ascii(part.substr(0, equals));
    const std::string value = UrlDecoded(part.substr(equals + 1));
    if (key == "methodname") {
      method = value;
    } else if (key == "names") {
      name = utf8::lower_ascii(value);
    } else if (key == "values" && !name.empty()) {
      values[name].push_back(value);
    }
  }
}

const std::vector<std::string>& Question::All(const std::string& name) const {
  static const std::vector<std::string> kNone;
  const auto it = values.find(name);
  return it == values.end() ? kNone : it->second;
}

uint32_t Question::Number(const std::string& name, uint32_t otherwise) const {
  const auto& all = All(name);
  return all.empty() ? otherwise
                     : uint32_t(std::strtoul(all[0].c_str(), nullptr, 10));
}

std::vector<uint32_t> Question::Numbers(const std::string& name) const {
  std::vector<uint32_t> out;
  for (const auto& value : All(name)) {
    out.push_back(uint32_t(std::strtoul(value.c_str(), nullptr, 10)));
  }
  return out;
}
Page PageOf(const Question& question, size_t count) {
  const size_t size = question.Number("pagesize", 100);
  const size_t number = std::max<size_t>(question.Number("pagenum", 1), 1);
  const size_t from = std::min(count, (number - 1) * size);
  return {from, std::min(count, from + size)};
}

std::string Feed(const std::string& entries, size_t total, size_t here) {
  return fmt::format(
      "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
      "<a:feed xmlns:a=\"http://www.w3.org/2005/Atom\" "
      "xmlns=\"http://marketplace.xboxlive.com/resource/product/v1\">"
      "<totalItems>{}</totalItems><numItems>{}</numItems>{}</a:feed>",
      total, here, entries);
}

std::string TitleMedia(uint32_t title_id) {
  return fmt::format("66ACD000-77FE-1000-9115-D802{:08X}", title_id);
}

}  // namespace b360catalog
}  // namespace xam
}  // namespace kernel
}  // namespace xe

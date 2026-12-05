#include "diagnostics/diagnostics.hpp"

#include <string>
#include <vector>

#include "core/assert.hpp"
#include "gostd/strings.hpp"

namespace tspp::diagnostics {

std::string_view categoryName(Category category) {
  switch (category) {
    case Category::Warning:
      return "warning";
    case Category::Error:
      return "error";
    case Category::Suggestion:
      return "suggestion";
    case Category::Message:
      return "message";
  }
  core::fatal("Unhandled diagnostic category");
}

std::string format(std::string_view text, std::span<const std::string> args) {
  if (args.empty()) {
    return std::string(text);
  }
  std::vector<std::string> valid;
  valid.reserve(args.size());
  for (const std::string& arg : args) {
    valid.push_back(gostd::strings::toValidUTF8(arg, "\xEF\xBF\xBD"));
  }
  // Go: regexp `{(\d+)}` replaced left to right.
  std::string out;
  out.reserve(text.size());
  size_t i = 0;
  while (i < text.size()) {
    if (text[i] == '{') {
      size_t j = i + 1;
      while (j < text.size() && text[j] >= '0' && text[j] <= '9') {
        j++;
      }
      if (j > i + 1 && j < text.size() && text[j] == '}') {
        size_t index = 0;
        for (size_t k = i + 1; k < j; ++k) {
          index = index * 10 + static_cast<size_t>(text[k] - '0');
        }
        TSPP_ASSERT(index < valid.size(), "Invalid formatting placeholder");
        out.append(valid[index]);
        i = j + 1;
        continue;
      }
    }
    out.push_back(text[i]);
    i++;
  }
  return out;
}

}  // namespace tspp::diagnostics

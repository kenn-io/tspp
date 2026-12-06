// Port of tsc/internal/tspath/dynamic.go (the functions ported so far).

#include "tspath/path.hpp"

namespace tspp::tspath {

bool isEncodedDynamicFileName(std::string_view path) { return path.starts_with(dynamicURIFileNamePrefix); }

std::string canonicalDynamicURIPath(std::string_view path) {
  if (isEncodedDynamicFileName(path) && getRootLength(path) == static_cast<int32_t>(path.size()) &&
      !hasTrailingDirectorySeparator(path)) {
    return std::string(path) + directorySeparator;
  }
  return std::string(path);
}

}  // namespace tspp::tspath

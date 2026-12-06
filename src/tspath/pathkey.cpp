// Port of tsc/internal/tspath/pathkey.go (the functions ported so far).

#include "tspath/path.hpp"

namespace tspp::tspath {

PathKey CaseSensitivity::pathKey(const RootedPath& path) const {
  if (isEncodedDynamicFileName(path.asString())) {
    return PathKey(canonicalDynamicURIPath(path.asString()));
  }
  return PathKey(canonicalize(path.asString()));
}

bool PathKey::extensionIsOneOf(std::span<const std::string_view> extensions) const {
  return fileExtensionIsOneOf(value_, extensions);
}

bool PathKey::hasJSFileExtension() const { return tspath::hasJSFileExtension(value_); }

PathKey PathKey::caseInsensitiveKey() const {
  if (isEncodedDynamicFileName(value_)) {
    return *this;
  }
  return PathKey(toFileNameLowerCase(value_));
}

}  // namespace tspp::tspath

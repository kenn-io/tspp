// Port of tsc/internal/tspath/pathkey.go (the functions ported so far).

#include "tspath/path.hpp"

namespace tspp::tspath {

PathKey CaseSensitivity::pathKey(const RootedPath& path) const {
  if (isEncodedDynamicFileName(path.asString())) {
    return PathKey(canonicalDynamicURIPath(path.asString()));
  }
  return PathKey(canonicalize(path.asString()));
}

}  // namespace tspp::tspath

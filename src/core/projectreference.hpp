#pragma once

// Port of tsc/internal/core/projectreference.go.

#include <string>

#include "tspath/path.hpp"

namespace tspp::core {

struct ProjectReference {
  // Path is a normalized path on disk.
  tspath::RootedPath path;
  // OriginalPath is the path as it was originally written.
  std::string originalPath;
  // Circular indicates that this reference is intended to form a circularity.
  bool circular = false;
  friend bool operator==(const ProjectReference&, const ProjectReference&) = default;
};

}  // namespace tspp::core

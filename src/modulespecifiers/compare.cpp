// Port of tsc/internal/modulespecifiers/compare.go.
#include "modulespecifiers/internal.hpp"

namespace tspp::modulespecifiers {
int countPathComponents(std::string_view path) {
  if (path.starts_with("./")) {
    path.remove_prefix(2);
  }
  return static_cast<int>(std::ranges::count(path, '/'));
}
}  // namespace tspp::modulespecifiers

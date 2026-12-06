#pragma once

// Port of tsc/internal/repo: where the TypeScript checkout tspp ports lives. Go finds its module root from the source
// file's path; tspp's is the pinned ts-ref/tsc checkout (scripts/ts-ref.sh setup), fixed at build time.

#include <string>

namespace tspp::repo {

const std::string& rootPath();
const std::string& testDataPath();

}  // namespace tspp::repo

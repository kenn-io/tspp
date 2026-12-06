#include "repo/repo.hpp"

namespace tspp::repo {

const std::string& rootPath() {
  static const std::string path = TSPP_TS_REF_ROOT;
  return path;
}

const std::string& testDataPath() {
  static const std::string path = rootPath() + "/testdata";
  return path;
}

}  // namespace tspp::repo

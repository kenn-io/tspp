// Port of tsc/internal/module/cache.go (the parts ported so far: ResolutionData).

#include "module/module.hpp"

namespace tspp::module {

std::shared_ptr<ResolutionData> newResolutionData(const ResolverOptions& opts) {
  auto data = std::make_shared<ResolutionData>();
  data->compilerOptions = opts.compilerOptions;
  data->typingsLocation = opts.typingsLocation;
  data->projectName = opts.projectName;
  data->extraExtensions = opts.extraExtensions;
  data->packageJsonInfoCache = opts.packageJsonCache;
  if (data->packageJsonInfoCache == nullptr) {
    data->packageJsonInfoCache = std::make_shared<packagejson::InfoCache>(opts.host->fs().caseSensitivity());
  }
  return data;
}

}  // namespace tspp::module

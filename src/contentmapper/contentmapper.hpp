#pragma once

// Port of tsc/internal/contentmapper/contentmapper.go (the parts config parsing uses). tspp does not run content
// mappers; tsconfig parsing validates their declarations as tsgo does.

#include <map>
#include <string>
#include <string_view>

#include "core/slice.hpp"
#include "gostd/strings.hpp"
#include "tspath/path.hpp"

namespace tspp::contentmapper {

// Go Mapper, with the Definition fields config parsing reads.
struct Mapper {
  std::string package;
  core::Slice<std::string> extensions;
  core::Slice<std::string> include;
  std::map<std::string, std::string> outputExtensions;
};

inline bool isValidExtension(std::string_view extension) {
  return extension.size() > 1 && extension[0] == '.' && extension.find_first_of("/\\") == std::string_view::npos;
}

inline bool hasReservedSourceExtension(std::string_view extension) {
  for (const auto& extensions : tspath::allSupportedExtensionsWithJson) {
    for (std::string_view nativeExtension : extensions) {
      if (extension.size() >= nativeExtension.size() &&
          gostd::strings::equalFold(extension.substr(extension.size() - nativeExtension.size()), nativeExtension)) {
        return true;
      }
    }
  }
  return false;
}

}  // namespace tspp::contentmapper

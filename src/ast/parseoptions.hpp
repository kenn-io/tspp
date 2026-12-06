#pragma once

// Port of tsc/internal/ast/parseoptions.go (the option types and external module detection; computing the options
// arrives with the program).

#include <string>

namespace tspp::ast {

struct ExternalModuleIndicatorOptions {
  bool jsx = false;
  bool force = false;
};

struct SourceFileParseOptions {
  std::string fileName;  // Go tspath.RootedFilePath
  std::string pathKey;   // Go tspath.PathKey
  ExternalModuleIndicatorOptions externalModuleIndicatorOptions;
};

struct SourceFile;

void setExternalModuleIndicator(SourceFile* file, const ExternalModuleIndicatorOptions& opts);

}  // namespace tspp::ast

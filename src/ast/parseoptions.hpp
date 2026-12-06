#pragma once

// Port of tsc/internal/ast/parseoptions.go (the option types and external module detection; computing the options
// arrives with the program).

#include <string>

#include "tspath/path.hpp"

namespace tspp::ast {

struct ExternalModuleIndicatorOptions {
  bool jsx = false;
  bool force = false;
};

struct SourceFileParseOptions {
  tspath::RootedFilePath fileName;
  tspath::PathKey pathKey;
  ExternalModuleIndicatorOptions externalModuleIndicatorOptions;
};

struct SourceFile;

void setExternalModuleIndicator(SourceFile* file, const ExternalModuleIndicatorOptions& opts);

}  // namespace tspp::ast

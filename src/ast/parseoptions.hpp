#pragma once

// Port of tsc/internal/ast/parseoptions.go.

#include <string>

#include "core/options.gen.hpp"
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
struct SourceFileMetaData;

ExternalModuleIndicatorOptions getExternalModuleIndicatorOptions(const tspath::RootedFilePath& fileName,
                                                                 const core::CompilerOptions& options,
                                                                 const SourceFileMetaData& metadata);

void setExternalModuleIndicator(SourceFile* file, const ExternalModuleIndicatorOptions& opts);

}  // namespace tspp::ast

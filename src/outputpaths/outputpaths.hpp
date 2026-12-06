#pragma once

// Port of tsc/internal/outputpaths (outputpaths.go, commonsourcedirectory.go): where emit writes a source file's
// outputs. Ported so far: the declaration output name, which project references map sources to. tspp does not run
// content mappers, so a host never reports a content-mapper extension.

#include <functional>
#include <span>

#include "core/options.gen.hpp"
#include "tspath/path.hpp"

namespace tspp::outputpaths {

class OutputPathsHost {
 public:
  virtual ~OutputPathsHost() = default;
  virtual tspath::RootedDirectoryPath commonSourceDirectory() = 0;
  virtual tspath::CaseSensitivity caseSensitivity() const = 0;
};

// outputpaths.go
tspath::RootedFilePath getOutputDeclarationFileNameWorker(const tspath::RootedFilePath& inputFileName,
                                                          const core::CompilerOptions& options, OutputPathsHost& host);

// commonsourcedirectory.go
tspath::RootedDirectoryPath getCommonSourceDirectory(const core::CompilerOptions& options,
                                                     const std::function<std::vector<tspath::RootedFilePath>()>& files,
                                                     const tspath::RootedDirectoryPath& currentDirectory,
                                                     tspath::CaseSensitivity caseSensitivity);

}  // namespace tspp::outputpaths

#pragma once

// Port of tsc/internal/outputpaths (outputpaths.go, commonsourcedirectory.go): where emit writes a source file's
// outputs. Ported so far: what the program's option checks and project references use. tspp does not run content
// mappers, so a host never reports a content-mapper extension and no file has external output.

#include <functional>
#include <span>
#include <string_view>
#include <vector>

#include "core/options.gen.hpp"
#include "tspath/path.hpp"

namespace tspp::ast {
struct SourceFile;
}

namespace tspp::outputpaths {

class OutputPathsHost {
 public:
  virtual ~OutputPathsHost() = default;
  virtual tspath::RootedDirectoryPath commonSourceDirectory() = 0;
  virtual tspath::CaseSensitivity caseSensitivity() const = 0;
};

// outputpaths.go

struct OutputPaths {
  tspath::RootedFilePath jsFilePath;
  tspath::RootedFilePath sourceMapFilePath;
  tspath::RootedFilePath declarationFilePath;
  tspath::RootedFilePath declarationMapPath;
};

struct ForceEmitPaths {
  bool dts = false;
  bool js = false;
  bool declarationMap = false;
};

OutputPaths getOutputPathsFor(const ast::SourceFile& sourceFile, const core::CompilerOptions& options,
                              OutputPathsHost& host, ForceEmitPaths force);
// Go ForEachEmittedFile, without content-mapped external outputs: calls action for each source file's outputs until
// it returns true, and returns whether it did.
bool forEachEmittedFile(OutputPathsHost& host, const core::CompilerOptions& options,
                        const std::function<bool(const OutputPaths&, const ast::SourceFile&)>& action,
                        std::span<ast::SourceFile* const> sourceFiles, bool forceDtsEmit);
tspath::RootedFilePath getOutputJSFileNameWorker(const tspath::RootedFilePath& inputFileName,
                                                 const core::CompilerOptions& options, OutputPathsHost& host);
tspath::RootedFilePath getOutputDeclarationFileNameWorker(const tspath::RootedFilePath& inputFileName,
                                                          const core::CompilerOptions& options, OutputPathsHost& host);
std::string_view getOutputExtension(std::string_view fileName, core::JsxEmit jsx);
std::string_view getOutputExtensionForFileName(const tspath::RootedFilePath& fileName, core::JsxEmit jsx);
tspath::RootedFilePath getSourceFileNameInNewDir(const tspath::RootedFilePath& fileName,
                                                 const tspath::RootedDirectoryPath& newDirPath,
                                                 const tspath::RootedDirectoryPath& commonSourceDirectory,
                                                 tspath::CaseSensitivity caseSensitivity);
tspath::RootedFilePath getSourceMapFilePath(const tspath::RootedFilePath& jsFilePath,
                                            const core::CompilerOptions& options);
tspath::RootedFilePath getBuildInfoFileName(const core::CompilerOptions& options,
                                            tspath::CaseSensitivity caseSensitivity);

// commonsourcedirectory.go
tspath::RootedDirectoryPath getComputedCommonSourceDirectory(std::span<const tspath::RootedFilePath> emittedFiles,
                                                             const tspath::RootedDirectoryPath& currentDirectory,
                                                             tspath::CaseSensitivity caseSensitivity);
// checkSourceFilesBelongToPath may be null.
tspath::RootedDirectoryPath getCommonSourceDirectory(
    const core::CompilerOptions& options, const std::function<std::vector<tspath::RootedFilePath>()>& files,
    const tspath::RootedDirectoryPath& currentDirectory, tspath::CaseSensitivity caseSensitivity,
    const std::function<bool(std::span<const tspath::RootedFilePath>, const tspath::RootedDirectoryPath&)>&
        checkSourceFilesBelongToPath = nullptr);

}  // namespace tspp::outputpaths

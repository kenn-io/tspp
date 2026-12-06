// Port of tsc/internal/compiler/emitter.go (the functions ported so far: which source files emit).

#include "compiler/compiler.hpp"
#include "core/compileroptions.hpp"
#include "core/tristate.hpp"
#include "outputpaths/outputpaths.hpp"

namespace tspp::compiler {

bool sourceFileMayBeEmitted(const ast::SourceFile& sourceFile, const Program& host, bool forceDtsEmit,
                            bool forceJsEmit) {
  const core::CompilerOptions& options = host.options();
  // Js files are emitted only if option is enabled
  if (!forceJsEmit && core::isTrue(options.noEmitForJsFiles) && ast::isSourceFileJS(&sourceFile)) {
    return false;
  }

  // Declaration files are not emitted
  if (sourceFile.isDeclarationFile) {
    return false;
  }

  // Go skips content-mapped files that emit no declarations here; tspp has none.

  // Source file from node_modules are not emitted
  if (host.isSourceFileFromExternalLibrary(&sourceFile)) {
    return false;
  }

  // forcing dts emit => file needs to be emitted
  if (forceDtsEmit || forceJsEmit) {
    return true;
  }

  // Check other conditions for file emit
  // Source files from referenced projects are not emitted
  if (host.getProjectReferenceFromSource(sourceFile.parseOptions.pathKey) != nullptr) {
    return false;
  }

  // Any non json file should be emitted
  if (!ast::isJsonSourceFile(&sourceFile)) {
    return true;
  }

  // Json file is not emitted if outDir is not specified
  if (options.outDir.empty()) {
    return false;
  }

  // Otherwise, if rootDir is specified or a config file exists, we know the common source directory and can check if
  // the file would be emitted in the same location
  if (!options.rootDir.empty() || !options.configFilePath.empty()) {
    tspath::RootedDirectoryPath commonDir = outputpaths::getCommonSourceDirectory(
        options, [] { return std::vector<tspath::RootedFilePath>(); }, host.baseDirectory(), host.caseSensitivity());
    tspath::RootedFilePath outputPath = outputpaths::getSourceFileNameInNewDir(sourceFile.fileName(), options.outDir,
                                                                               commonDir, host.caseSensitivity());
    if (host.caseSensitivity().compareFilePaths(sourceFile.fileName(), outputPath) == 0) {
      return false;
    }
  }

  return true;
}

std::vector<ast::SourceFile*> getSourceFilesToEmit(const Program& host, bool forceDtsEmit, bool forceJsEmit) {
  std::vector<ast::SourceFile*> result;
  for (ast::SourceFile* sourceFile : host.getSourceFiles()) {
    if (sourceFileMayBeEmitted(*sourceFile, host, forceDtsEmit, forceJsEmit)) {
      result.push_back(sourceFile);
    }
  }
  return result;
}

}  // namespace tspp::compiler

// Port of tsc/internal/outputpaths/commonsourcedirectory.go.

#include "outputpaths/outputpaths.hpp"

namespace tspp::outputpaths {

namespace {

tspath::RootedDirectoryPath computeCommonSourceDirectoryOfFilenames(std::span<const tspath::RootedFilePath> fileNames,
                                                                    const tspath::RootedDirectoryPath& currentDirectory,
                                                                    tspath::CaseSensitivity caseSensitivity) {
  if (fileNames.empty()) {
    // Can happen when all input files are .d.ts files.
    return currentDirectory;
  }
  return caseSensitivity.commonDirectoryOfFiles(fileNames);
}

}  // namespace

tspath::RootedDirectoryPath getComputedCommonSourceDirectory(std::span<const tspath::RootedFilePath> emittedFiles,
                                                             const tspath::RootedDirectoryPath& currentDirectory,
                                                             tspath::CaseSensitivity caseSensitivity) {
  return computeCommonSourceDirectoryOfFilenames(emittedFiles, currentDirectory, caseSensitivity);
}

tspath::RootedDirectoryPath getCommonSourceDirectory(
    const core::CompilerOptions& options, const std::function<std::vector<tspath::RootedFilePath>()>& files,
    const tspath::RootedDirectoryPath& currentDirectory, tspath::CaseSensitivity caseSensitivity,
    const std::function<bool(std::span<const tspath::RootedFilePath>, const tspath::RootedDirectoryPath&)>&
        checkSourceFilesBelongToPath) {
  tspath::RootedDirectoryPath commonSourceDirectory;
  if (!options.rootDir.empty()) {
    // If a rootDir is specified use it as the commonSourceDirectory
    commonSourceDirectory = options.rootDir;
    if (checkSourceFilesBelongToPath) {
      checkSourceFilesBelongToPath(files(), commonSourceDirectory);
    }
  } else if (!options.configFilePath.empty()) {
    // If the rootDir is not specified, then the common source directory is the directory of the config file.
    commonSourceDirectory = options.configFilePath.directory();
    if (checkSourceFilesBelongToPath) {
      checkSourceFilesBelongToPath(files(), commonSourceDirectory);
    }
  } else {
    commonSourceDirectory = computeCommonSourceDirectoryOfFilenames(files(), currentDirectory, caseSensitivity);
  }
  return commonSourceDirectory;
}

}  // namespace tspp::outputpaths

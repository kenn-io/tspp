// Port of tsc/internal/outputpaths/commonsourcedirectory.go (the functions ported so far).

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

// Go GetCommonSourceDirectory without checkSourceFilesBelongToPath, which only the program passes.
tspath::RootedDirectoryPath getCommonSourceDirectory(const core::CompilerOptions& options,
                                                     const std::function<std::vector<tspath::RootedFilePath>()>& files,
                                                     const tspath::RootedDirectoryPath& currentDirectory,
                                                     tspath::CaseSensitivity caseSensitivity) {
  tspath::RootedDirectoryPath commonSourceDirectory;
  if (!options.rootDir.empty()) {
    // If a rootDir is specified use it as the commonSourceDirectory
    commonSourceDirectory = options.rootDir;
  } else if (!options.configFilePath.empty()) {
    // If the rootDir is not specified, then the common source directory is the directory of the config file.
    commonSourceDirectory = options.configFilePath.directory();
  } else {
    commonSourceDirectory = computeCommonSourceDirectoryOfFilenames(files(), currentDirectory, caseSensitivity);
  }
  return commonSourceDirectory;
}

}  // namespace tspp::outputpaths

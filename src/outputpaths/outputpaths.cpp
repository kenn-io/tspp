// Port of tsc/internal/outputpaths/outputpaths.go (the functions ported so far).

#include "outputpaths/outputpaths.hpp"

namespace tspp::outputpaths {

namespace {

tspath::RootedFilePath changeToDeclarationExtension(const tspath::RootedFilePath& path);
tspath::RootedFilePath getOutputFileNameWithoutChangingExtension(const tspath::RootedFilePath& inputFileName,
                                                                 const tspath::RootedDirectoryPath& outputDirectory,
                                                                 OutputPathsHost& host);

tspath::RootedFilePath changeToDeclarationExtensionForSource(const tspath::RootedFilePath& path,
                                                             const tspath::RootedFilePath& source,
                                                             OutputPathsHost& host);

}  // namespace

tspath::RootedFilePath getOutputDeclarationFileNameWorker(const tspath::RootedFilePath& inputFileName,
                                                          const core::CompilerOptions& options, OutputPathsHost& host) {
  tspath::RootedDirectoryPath dir = options.declarationDir;
  if (dir.empty()) {
    dir = options.outDir;
  }
  tspath::RootedFilePath path = getOutputFileNameWithoutChangingExtension(inputFileName, dir, host);
  return changeToDeclarationExtensionForSource(path, inputFileName, host);
}

namespace {

// Go changeToDeclarationExtensionForSource, for a host without content mappers (the content-mapper extension of
// source is always empty).
tspath::RootedFilePath changeToDeclarationExtensionForSource(const tspath::RootedFilePath& path,
                                                             const tspath::RootedFilePath& /*source*/,
                                                             OutputPathsHost& /*host*/) {
  return changeToDeclarationExtension(path);
}

tspath::RootedFilePath changeToDeclarationExtension(const tspath::RootedFilePath& path) {
  tspath::FileNameStem pathWithoutExtension = path.removeFileExtension();
  if (pathWithoutExtension.asString() == path.asString()) {
    if (std::string_view extension = path.anyExtension(); !extension.empty()) {
      pathWithoutExtension = path.removeExtension(extension);
    }
  }
  return pathWithoutExtension.appendSuffix(path.declarationEmitExtension());
}

tspath::RootedFilePath getOutputFileNameWithoutChangingExtension(const tspath::RootedFilePath& inputFileName,
                                                                 const tspath::RootedDirectoryPath& outputDirectory,
                                                                 OutputPathsHost& host) {
  if (!outputDirectory.empty()) {
    tspath::RelativePath relativePath;
    if (!host.caseSensitivity().relativePathFromDirectory(host.commonSourceDirectory(), inputFileName, relativePath)) {
      return inputFileName;
    }
    return outputDirectory.resolveRelativeFile(relativePath);
  }
  return inputFileName;
}

}  // namespace

}  // namespace tspp::outputpaths

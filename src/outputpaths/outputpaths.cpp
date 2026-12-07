// Port of tsc/internal/outputpaths/outputpaths.go, for a host without content mappers: tspp runs none, so no source
// file has a content mapper and no file name has a content-mapper extension.

#include "outputpaths/outputpaths.hpp"

#include <array>

#include "ast/ast.hpp"
#include "core/compileroptions.hpp"
#include "core/tristate.hpp"

namespace tspp::outputpaths {

namespace {

tspath::RootedFilePath getOwnEmitOutputFilePathForFileName(const tspath::RootedFilePath& fileName,
                                                           const core::CompilerOptions& options, OutputPathsHost& host,
                                                           std::string_view extension);
tspath::RootedFilePath getDeclarationEmitOutputFilePathForFileName(const tspath::RootedFilePath& file,
                                                                   const core::CompilerOptions& options,
                                                                   OutputPathsHost& host);
tspath::RootedFilePath changeToDeclarationExtensionForSource(const tspath::RootedFilePath& path,
                                                             const tspath::RootedFilePath& source,
                                                             OutputPathsHost& host);
tspath::RootedFilePath changeToDeclarationExtension(const tspath::RootedFilePath& path);
tspath::RootedFilePath getOutputFileNameWithoutChangingExtension(const tspath::RootedFilePath& inputFileName,
                                                                 const tspath::RootedDirectoryPath& outputDirectory,
                                                                 OutputPathsHost& host);

}  // namespace

OutputPaths getOutputPathsFor(const ast::SourceFile& sourceFile, const core::CompilerOptions& options,
                              OutputPathsHost& host, ForceEmitPaths force) {
  const tspath::RootedFilePath& fileName = sourceFile.fileName();
  tspath::RootedFilePath ownOutputFilePath = getOwnEmitOutputFilePathForFileName(
      fileName, options, host, getOutputExtensionForFileName(fileName, options.jsx));
  bool isJsonFile = ast::isJsonSourceFile(&sourceFile);
  // If json file emits to the same location skip writing it, if emitDeclarationOnly skip writing it
  bool isJsonEmittedToSameLocation =
      isJsonFile && host.caseSensitivity().compareFilePaths(fileName, ownOutputFilePath) == 0;
  OutputPaths paths;
  if ((force.js || options.emitDeclarationOnly != core::Tristate::True) && !isJsonEmittedToSameLocation) {
    paths.jsFilePath = ownOutputFilePath;
    if (!ast::isJsonSourceFile(&sourceFile)) {
      paths.sourceMapFilePath = getSourceMapFilePath(paths.jsFilePath, options);
    }
  }
  if (force.dts || (core::getEmitDeclarations(options) && !isJsonFile)) {
    paths.declarationFilePath = getDeclarationEmitOutputFilePathForFileName(fileName, options, host);
    if (core::getAreDeclarationMapsEnabled(options) || (force.declarationMap && core::isTrue(options.declarationMap))) {
      paths.declarationMapPath = paths.declarationFilePath.appendSuffix(".map");
    }
  }
  return paths;
}

bool forEachEmittedFile(OutputPathsHost& host, const core::CompilerOptions& options,
                        const std::function<bool(const OutputPaths&, const ast::SourceFile&)>& action,
                        std::span<ast::SourceFile* const> sourceFiles, bool forceDtsEmit) {
  // Go also visits the external outputs of content-mapped files, which tspp never has.
  for (ast::SourceFile* sourceFile : sourceFiles) {
    if (action(getOutputPathsFor(*sourceFile, options, host, ForceEmitPaths{.dts = forceDtsEmit}), *sourceFile)) {
      return true;
    }
  }
  return false;
}

tspath::RootedFilePath getOutputJSFileNameWorker(const tspath::RootedFilePath& inputFileName,
                                                 const core::CompilerOptions& options, OutputPathsHost& host) {
  return getOutputFileNameWithoutChangingExtension(inputFileName, options.outDir, host)
      .changeExtension(getOutputExtensionForFileName(inputFileName, options.jsx));
}
tspath::RootedFilePath getOutputDeclarationFileNameWorker(const tspath::RootedFilePath& inputFileName,
                                                          const core::CompilerOptions& options, OutputPathsHost& host) {
  tspath::RootedDirectoryPath dir = options.declarationDir;
  if (dir.empty()) {
    dir = options.outDir;
  }
  tspath::RootedFilePath path = getOutputFileNameWithoutChangingExtension(inputFileName, dir, host);
  return changeToDeclarationExtensionForSource(path, inputFileName, host);
}

std::string_view getOutputExtension(std::string_view fileName, core::JsxEmit jsx) {
  static constexpr std::array<std::string_view, 2> jsxExtensions{tspath::extensionJsx, tspath::extensionTsx};
  static constexpr std::array<std::string_view, 2> esmExtensions{tspath::extensionMts, tspath::extensionMjs};
  static constexpr std::array<std::string_view, 2> cjsExtensions{tspath::extensionCts, tspath::extensionCjs};
  if (tspath::fileExtensionIs(fileName, tspath::extensionJson)) {
    return tspath::extensionJson;
  }
  if (jsx == core::JsxEmit::Preserve && tspath::fileExtensionIsOneOf(fileName, jsxExtensions)) {
    return tspath::extensionJsx;
  }
  if (tspath::fileExtensionIsOneOf(fileName, esmExtensions)) {
    return tspath::extensionMjs;
  }
  if (tspath::fileExtensionIsOneOf(fileName, cjsExtensions)) {
    return tspath::extensionCjs;
  }
  return tspath::extensionJs;
}

std::string_view getOutputExtensionForFileName(const tspath::RootedFilePath& fileName, core::JsxEmit jsx) {
  return getOutputExtension(fileName.asString(), jsx);
}

namespace {

tspath::RootedFilePath getDeclarationEmitOutputFilePathForFileName(const tspath::RootedFilePath& file,
                                                                   const core::CompilerOptions& options,
                                                                   OutputPathsHost& host) {
  tspath::RootedDirectoryPath outputDir;
  if (!options.declarationDir.empty()) {
    outputDir = options.declarationDir;
  } else if (!options.outDir.empty()) {
    outputDir = options.outDir;
  }
  if (!outputDir.empty()) {
    return changeToDeclarationExtensionForSource(
        getSourceFileNameInNewDir(file, outputDir, host.commonSourceDirectory(), host.caseSensitivity()), file, host);
  }
  return changeToDeclarationExtension(file);
}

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

tspath::RootedFilePath getSourceFileNameInNewDir(const tspath::RootedFilePath& fileName,
                                                 const tspath::RootedDirectoryPath& newDirPath,
                                                 const tspath::RootedDirectoryPath& commonSourceDirectory,
                                                 tspath::CaseSensitivity caseSensitivity) {
  if (fileName.asString() == commonSourceDirectory.asString()) {
    return fileName;
  }
  if (tspath::RelativePath relativePath;
      caseSensitivity.relativeFilePathFromDirectory(commonSourceDirectory, fileName, relativePath)) {
    return newDirPath.resolveRelativeFile(relativePath);
  }
  return fileName;
}

namespace {

tspath::RootedFilePath getOwnEmitOutputFilePathForFileName(const tspath::RootedFilePath& fileName,
                                                           const core::CompilerOptions& options, OutputPathsHost& host,
                                                           std::string_view extension) {
  tspath::RootedFilePath emitOutputFilePath;
  if (!options.outDir.empty()) {
    emitOutputFilePath =
        getSourceFileNameInNewDir(fileName, options.outDir, host.commonSourceDirectory(), host.caseSensitivity());
  } else {
    emitOutputFilePath = fileName;
  }
  return emitOutputFilePath.removeFileExtension().appendSuffix(extension);
}

}  // namespace

tspath::RootedFilePath getSourceMapFilePath(const tspath::RootedFilePath& jsFilePath,
                                            const core::CompilerOptions& options) {
  if (core::isTrue(options.sourceMap) && !core::isTrue(options.inlineSourceMap)) {
    return jsFilePath.appendSuffix(".map");
  }
  return {};
}

tspath::RootedFilePath getBuildInfoFileName(const core::CompilerOptions& options,
                                            tspath::CaseSensitivity caseSensitivity) {
  if (!core::isIncremental(options) && !core::isTrue(options.build)) {
    return {};
  }
  if (!options.tsBuildInfoFile.empty()) {
    return options.tsBuildInfoFile;
  }
  if (options.configFilePath.empty()) {
    return {};
  }
  const tspath::RootedFilePath& configFileName = options.configFilePath;
  tspath::RootedFilePath buildInfoFileName;
  if (!options.outDir.empty()) {
    if (!options.rootDir.empty()) {
      if (tspath::RelativePath relativePath;
          caseSensitivity.relativePathFromDirectory(options.rootDir, configFileName, relativePath)) {
        buildInfoFileName = options.outDir.resolveRelativeFile(relativePath);
      } else {
        buildInfoFileName = configFileName;
      }
    } else {
      buildInfoFileName = options.outDir.resolveFile(configFileName.baseName());
    }
  } else {
    buildInfoFileName = configFileName;
  }
  return buildInfoFileName.removeFileExtension().appendSuffix(tspath::extensionTsBuildInfo);
}

}  // namespace tspp::outputpaths

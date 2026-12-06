// Port of tsc/internal/tsoptions/parsedcommandline.go (the functions ported so far).

#include "core/tristate.hpp"
#include "tsoptions/tsoptions.hpp"
#include "vfs/vfsmatch/vfsmatch.hpp"

namespace tspp::tsoptions {

ParsedCommandLinePtr newParsedCommandLine(std::shared_ptr<core::CompilerOptions> compilerOptions,
                                          std::vector<tspath::RootedFilePath> rootFileNames,
                                          core::Slice<std::shared_ptr<core::ProjectReference>> projectReferences,
                                          tspath::RootedDirectoryPath baseDirectory,
                                          tspath::CaseSensitivity caseSensitivity) {
  auto result = std::make_shared<ParsedCommandLine>();
  result->parsedConfig = std::make_shared<ParsedOptions>();
  result->parsedConfig->compilerOptions = std::move(compilerOptions);
  result->parsedConfig->fileNames = std::move(rootFileNames);
  result->parsedConfig->projectReferences = std::move(projectReferences);
  result->baseDirectory_ = std::move(baseDirectory);
  result->caseSensitivity_ = caseSensitivity;
  return result;
}

const ConfigFileSpecs* ParsedCommandLine::getConfigFileSpecs() const {
  if (configFileSpecs_ != nullptr) {
    return configFileSpecs_.get();
  }
  if (configFile != nullptr) {
    return configFile->configFileSpecs.get();
  }
  return nullptr;
}

tspath::RootedFilePath ParsedCommandLine::configName() const {
  if (configFile == nullptr) {
    return {};
  }
  return configFile->sourceFile->fileName();
}

void ParsedCommandLine::parseInputOutputNames() {
  std::call_once(sourceAndOutputMapsOnce_, [this] {
    SourceOutputAndProjectReferenceMap sourceToOutput;
    SourceOutputAndProjectReferenceMap outputDtsToSource;
    // Go getOutputDeclarationAndSourceFileNames, inlined.
    for (const tspath::RootedFilePath& fileName : parsedConfig->fileNames) {
      tspath::RootedFilePath outputDts;
      if (!fileName.isDeclarationFile() && !fileName.extensionIs(tspath::extensionJson)) {
        outputDts = outputpaths::getOutputDeclarationFileNameWorker(fileName, *compilerOptions(), *this);
      }
      auto projectReference = std::make_shared<SourceOutputAndProjectReference>();
      projectReference->source = fileName;
      projectReference->sourcePath = caseSensitivity_.pathKey(fileName.asPath());
      projectReference->outputDts = outputDts;
      projectReference->resolved = this;
      if (!outputDts.empty()) {
        projectReference->outputDtsPath = caseSensitivity_.pathKey(outputDts.asPath());
        outputDtsToSource[projectReference->outputDtsPath] = projectReference;
      }
      sourceToOutput[projectReference->sourcePath] = projectReference;
    }
    outputDtsToProjectReference_ = std::move(outputDtsToSource);
    sourceToProjectReference_ = std::move(sourceToOutput);
  });
}

tspath::RootedDirectoryPath ParsedCommandLine::commonSourceDirectory() {
  std::call_once(commonSourceDirectoryOnce_, [this] {
    auto files = [this] {
      std::vector<tspath::RootedFilePath> result;
      for (const tspath::RootedFilePath& file : parsedConfig->fileNames) {
        if (!(core::isTrue(parsedConfig->compilerOptions->noEmitForJsFiles) && file.hasJSFileExtension()) &&
            !file.isDeclarationFile()) {
          result.push_back(file);
        }
      }
      return result;
    };
    commonSourceDirectory_ =
        outputpaths::getCommonSourceDirectory(*parsedConfig->compilerOptions, files, baseDirectory_, caseSensitivity_);
  });
  return commonSourceDirectory_;
}

std::string ParsedCommandLine::rootFileNameForDiagnostic(size_t index) const {
  if (index < rootFileNamesForDiagnostics_.size()) {
    return rootFileNamesForDiagnostics_[index];
  }
  return parsedConfig->fileNames[index].asString();
}

const std::vector<tspath::RootedFilePath>& ParsedCommandLine::resolvedProjectReferencePaths() {
  std::call_once(resolvedProjectReferencePathsOnce_, [this] {
    for (const std::shared_ptr<core::ProjectReference>& ref : parsedConfig->projectReferences) {
      resolvedProjectReferencePaths_.push_back(core::resolveProjectReferencePath(*ref));
    }
  });
  return resolvedProjectReferencePaths_;
}

tspath::RootedFilePath ParsedCommandLine::getBuildInfoFileName() const {
  return outputpaths::getBuildInfoFileName(*compilerOptions(), caseSensitivity_);
}

std::string ParsedCommandLine::getMatchedFileSpec(const tspath::RootedFilePath& fileName) const {
  const ConfigFileSpecs* specs = getConfigFileSpecs();
  auto it = specs->fileSpecByPath.find(caseSensitivity_.pathKey(fileName.asPath()));
  return it == specs->fileSpecByPath.end() ? std::string() : it->second.asString();
}

std::pair<std::string, bool> ParsedCommandLine::getMatchedIncludeSpec(const tspath::RootedFilePath& fileName) const {
  const ConfigFileSpecs* specs = getConfigFileSpecs();
  if (specs->validatedIncludeSpecs.empty()) {
    return {"", false};
  }
  if (specs->isDefaultIncludeSpec) {
    return {specs->validatedIncludeSpecs[0].asString(), true};
  }
  // Go configFileSpecs.getMatchedIncludeSpec.
  for (size_t index = 0; index < specs->validatedIncludeSpecs.size(); ++index) {
    std::vector<std::string> spec = {specs->validatedIncludeSpecs[index].asString()};
    std::unique_ptr<vfs::vfsmatch::SpecMatcher> includeMatcher =
        vfs::vfsmatch::newSpecMatcher(spec, baseDirectory_, vfs::vfsmatch::Usage::Files, caseSensitivity_);
    if (includeMatcher != nullptr && includeMatcher->matchFileName(fileName)) {
      return {specs->validatedIncludeSpecsBeforeSubstitution[index].asString(), false};
    }
  }
  return {"", false};
}

}  // namespace tspp::tsoptions

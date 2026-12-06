// Port of tsc/internal/tsoptions/parsedcommandline.go (the functions ported so far).

#include "tsoptions/tsoptions.hpp"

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

}  // namespace tspp::tsoptions

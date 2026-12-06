// Port of tsc/internal/compiler/projectreferencefilemapper.go, without the language service's use of project
// reference sources (useSourceOfProjectReference) and the range helpers the program's diagnostics use.

#include "compiler/loader.hpp"
#include "core/assert.hpp"
#include "core/tristate.hpp"

namespace tspp::compiler {

tspath::PathKey ProjectReferenceFileMapper::rootConfigPath() const {
  if (config->configFile == nullptr) {
    return {};
  }
  return config->configFile->sourceFile->parseOptions.pathKey;
}

std::pair<tspath::RootedFilePath, tspath::PathKey> ProjectReferenceFileMapper::getParseFileRedirect(
    const tspath::RootedFilePath& /*fileName*/, const tspath::PathKey& path) const {
  TSPP_ASSERT(!useSourceOfProjectReference, "tspp: project reference sources are not supported");
  // Map to dts file from project reference
  if (tsoptions::SourceOutputAndProjectReference* output = getProjectReferenceFromSource(path);
      output != nullptr && !output->outputDts.empty()) {
    return {output->outputDts, output->outputDtsPath};
  }
  return {};
}

std::vector<tsoptions::ParsedCommandLine*> ProjectReferenceFileMapper::getResolvedProjectReferences() const {
  std::vector<tsoptions::ParsedCommandLine*> result;
  if (auto it = referencesInConfigFile.find(rootConfigPath()); it != referencesInConfigFile.end()) {
    for (const tspath::PathKey& refPath : it->second) {
      auto ref = configToProjectReference.find(refPath);
      result.push_back(ref == configToProjectReference.end() ? nullptr : ref->second.get());
    }
  }
  return result;
}

tsoptions::SourceOutputAndProjectReference* ProjectReferenceFileMapper::getProjectReferenceFromSource(
    const tspath::PathKey& path) const {
  auto it = sourceToProjectReference.find(path);
  return it == sourceToProjectReference.end() ? nullptr : it->second.get();
}

tsoptions::SourceOutputAndProjectReference* ProjectReferenceFileMapper::getProjectReferenceFromOutputDts(
    const tspath::PathKey& path) const {
  auto it = outputDtsToProjectReference.find(path);
  return it == outputDtsToProjectReference.end() ? nullptr : it->second.get();
}

bool ProjectReferenceFileMapper::isSourceFromProjectReference(const tspath::PathKey& path) const {
  return useSourceOfProjectReference && getProjectReferenceFromSource(path) != nullptr;
}

std::pair<tsoptions::ParsedCommandLine*, tspath::RootedFilePath> ProjectReferenceFileMapper::getRedirectForResolution(
    const tspath::RootedFilePath& fileName, const tspath::PathKey& path) const {
  // Check if outputdts of source file from project reference
  if (tsoptions::SourceOutputAndProjectReference* output = getProjectReferenceFromSource(path); output != nullptr) {
    return {output->resolved, output->source};
  }
  // Source file from project reference
  if (tsoptions::SourceOutputAndProjectReference* resultFromDts = getProjectReferenceFromOutputDts(path);
      resultFromDts != nullptr) {
    return {resultFromDts->resolved, resultFromDts->source};
  }
  if (std::optional<std::shared_ptr<tsoptions::SourceOutputAndProjectReference>> realpathDts =
          realpathDtsToSource.load(path);
      realpathDts.has_value() && *realpathDts != nullptr) {
    return {(*realpathDts)->resolved, (*realpathDts)->source};
  }
  return {nullptr, fileName};
}

const std::shared_ptr<core::CompilerOptions>& ProjectReferenceFileMapper::getCompilerOptionsForFile(
    const tspath::RootedFilePath& fileName, const tspath::PathKey& path) const {
  return module::getCompilerOptionsWithRedirect(config->compilerOptions(),
                                                getRedirectForResolution(fileName, path).first);
}

bool ProjectReferenceFileMapper::rangeResolvedProjectReference(const RangeCallback& f) const {
  if (config->projectReferences().empty()) {
    return false;
  }
  std::unordered_set<tspath::PathKey> seenRef;
  tspath::PathKey root = rootConfigPath();
  seenRef.insert(root);
  auto it = referencesInConfigFile.find(root);
  std::span<const tspath::PathKey> refs;
  if (it != referencesInConfigFile.end()) {
    refs = it->second;
  }
  return rangeResolvedReferenceWorker(refs, f, config.get(), seenRef);
}

bool ProjectReferenceFileMapper::rangeResolvedReferenceWorker(std::span<const tspath::PathKey> references,
                                                              const RangeCallback& f,
                                                              tsoptions::ParsedCommandLine* parent,
                                                              std::unordered_set<tspath::PathKey>& seenRef) const {
  for (size_t index = 0; index < references.size(); ++index) {
    const tspath::PathKey& path = references[index];
    if (!seenRef.insert(path).second) {
      continue;
    }
    auto configIt = configToProjectReference.find(path);
    tsoptions::ParsedCommandLine* refConfig =
        configIt == configToProjectReference.end() ? nullptr : configIt->second.get();
    if (!f(path, refConfig, parent, index)) {
      return false;
    }
    auto refs = referencesInConfigFile.find(path);
    std::span<const tspath::PathKey> childRefs;
    if (refs != referencesInConfigFile.end()) {
      childRefs = refs->second;
    }
    if (!rangeResolvedReferenceWorker(childRefs, f, refConfig, seenRef)) {
      return false;
    }
  }
  return true;
}

std::pair<tspath::RootedFilePath, tspath::PathKey> ProjectReferenceFileMapperBuilder::getParseFileRedirect(
    const tspath::RootedFilePath& fileName, const tspath::PathKey& path) {
  return mapper->getParseFileRedirect(fileName, path);
}

std::pair<tsoptions::ParsedCommandLine*, tspath::RootedFilePath>
ProjectReferenceFileMapperBuilder::getRedirectForResolution(const tspath::RootedFilePath& fileName,
                                                            const tspath::PathKey& path) {
  if (mapper->getProjectReferenceFromSource(path) == nullptr &&
      mapper->getProjectReferenceFromOutputDts(path) == nullptr) {
    resolveSymlink(fileName, path);
  }
  return mapper->getRedirectForResolution(fileName, path);
}

const std::shared_ptr<core::CompilerOptions>& ProjectReferenceFileMapperBuilder::getCompilerOptionsForFile(
    const tspath::RootedFilePath& fileName, const tspath::PathKey& path) {
  auto [redirect, unused] = getRedirectForResolution(fileName, path);
  return module::getCompilerOptionsWithRedirect(mapper->config->compilerOptions(), redirect);
}

tsoptions::ParsedCommandLine* ProjectReferenceFileMapperBuilder::getRedirectParsedCommandLineForResolution(
    const tspath::RootedFilePath& fileName, const tspath::PathKey& path) {
  return getRedirectForResolution(fileName, path).first;
}

void ProjectReferenceFileMapperBuilder::resolveSymlink(const tspath::RootedFilePath& fileName,
                                                       const tspath::PathKey& path) {
  // If preserveSymlinks is true, module resolution wont jump the symlink
  // but the resolved real path may be the .d.ts from project reference
  // Note:: Currently we try the real path only if the
  // file is from node_modules to avoid having to run real path on all file paths
  if (mapper->realpathDtsToSource.load(path).has_value()) {
    return;
  }
  if (!mapper->config->resolvedProjectReferencePaths().empty() &&
      mapper->config->compilerOptions()->preserveSymlinks == core::Tristate::True) {
    if (!fileName.containsLowercaseDirectorySequence("/node_modules/")) {
      mapper->realpathDtsToSource.store(path, nullptr);
    } else {
      tspath::PathKey realDeclarationPath =
          host->fs().caseSensitivity().pathKey(host->fs().realpath(fileName.asPath()));
      if (realDeclarationPath == path) {
        mapper->realpathDtsToSource.store(path, nullptr);
      } else {
        auto it = mapper->outputDtsToProjectReference.find(realDeclarationPath);
        mapper->realpathDtsToSource.store(path, it == mapper->outputDtsToProjectReference.end() ? nullptr : it->second);
      }
    }
  }
}

}  // namespace tspp::compiler

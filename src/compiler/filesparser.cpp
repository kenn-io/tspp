// Port of tsc/internal/compiler/filesparser.go, without content mappers. Parse tasks run as TBB tasks; the program's
// file order comes from a deterministic depth-first walk of the task tree afterwards, as in Go.

#include <algorithm>

#include "binder/binder.hpp"
#include "compiler/loader.hpp"
#include "core/assert.hpp"
#include "core/compileroptions.hpp"
#include "core/tristate.hpp"
#include "diagnostics/messages.gen.hpp"

namespace tspp::compiler {

void ParseTask::load(FileLoader& loader) {
  loaded = true;
  if (result == nullptr) {
    result = std::make_unique<ParseTaskResult>();
  }
  if (isForAutomaticTypeDirective) {
    loadAutomaticTypeDirectives(loader);
    return;
  }
  if (failedLookup) {
    // The root file name did not resolve to a supported extension; the task
    // exists only to carry its processing diagnostic, so nothing is parsed.
    return;
  }
  if (auto [redirectName, redirectPath] = loader.projectReferences.getParseFileRedirect(normalizedFilePath, path);
      !redirectName.empty()) {
    redirect(redirectName, redirectPath);
    return;
  }
  if (normalizedFilePath.hasExtension()) {
    // Go first reports files with a content mapper extension outside every mapper's include; tspp runs no content
    // mappers, so there are none.
    const core::CompilerOptions& compilerOptions = *loader.opts.config->compilerOptions();
    bool allowNonTsExtensions = core::isTrue(compilerOptions.allowNonTsExtensions);
    if (!allowNonTsExtensions) {
      const tspath::PathKey& canonicalFileName = path;
      if (!loader.isSupportedExtension(canonicalFileName)) {
        auto explanation = std::make_shared<IncludeExplainingDiagnostic>();
        explanation->diagnosticReason = includeReason;
        if (canonicalFileName.hasJSFileExtension()) {
          explanation->message = &diagnostics::File_0_is_a_JavaScript_file_Did_you_mean_to_enable_the_allowJs_option;
          explanation->args = {normalizedFilePath.asString()};
        } else {
          explanation->message = &diagnostics::File_0_has_an_unsupported_extension_The_only_supported_extensions_are_1;
          explanation->args = {normalizedFilePath.asString(), joinSupportedExtensions(loader.supportedExtensions)};
        }
        auto d = std::make_shared<ProcessingDiagnostic>();
        d->kind = ProcessingDiagnosticKind::ExplainingFileInclude;
        d->explanation = std::move(explanation);
        result->processingDiagnostics.push_back(std::move(d));
        return;
      }
    }
  }

  loader.totalFileCount.fetch_add(1);
  if (libFile != nullptr) {
    loader.libFileCount.fetch_add(1);
    // Default lib files are all scripts; we can safely skip looking up their package.json
    // to avoid adding spurious lookups to file watcher tracking.
    result->metadata = ast::SourceFileMetaData{.impliedNodeFormat = core::resolutionModeCommonJS};
  } else {
    result->metadata = loader.loadSourceFileMetaData(normalizedFilePath);
  }

  if (file == nullptr) {
    file = loader.parseSourceFile(*this);
  }
  if (file == nullptr) {
    return;
  }

  subTasks.reserve(file->referencedFiles.size() + file->imports.size() + file->moduleAugmentations.size());

  const core::CompilerOptions& compilerOptions = *loader.opts.config->compilerOptions();
  if (!core::isTrue(compilerOptions.noResolve) && !loader.opts.skipModuleResolution) {
    for (size_t index = 0; index < file->referencedFiles.size(); ++index) {
      ResolvedRef resolvedRef;
      if (ProcessingDiagnosticPtr processingDiagnostic = loader.resolveTripleslashPathReference(
              file->referencedFiles[index].fileName, file->fileName(), static_cast<int>(index), resolvedRef)) {
        result->processingDiagnostics.push_back(std::move(processingDiagnostic));
        continue;
      }
      addSubTask(std::move(resolvedRef), nullptr);
    }
    loader.resolveTypeReferenceDirectives(*this);
  }

  if (compilerOptions.noLib != core::Tristate::True && !loader.opts.skipModuleResolution) {
    for (size_t index = 0; index < file->libReferenceDirectives.size(); ++index) {
      FileIncludeReasonPtr reason = newReferencedFileIncludeReason(FileIncludeKind::LibReferenceDirective, path,
                                                                   static_cast<int>(index), SyntheticImportKind::None);
      if (std::optional<std::string> name = tsoptions::getLibFileName(file->libReferenceDirectives[index].fileName)) {
        LibFilePtr lib = loader.pathForLibFile(*name);
        addSubTask(ResolvedRef{.fileName = lib->path, .path = lib->pathKey, .includeReason = reason}, lib);
      } else {
        auto d = std::make_shared<ProcessingDiagnostic>();
        d->kind = ProcessingDiagnosticKind::UnknownReference;
        d->reason = reason;
        result->processingDiagnostics.push_back(std::move(d));
      }
    }
  }

  loader.resolveImportsAndModuleAugmentations(*this);
}

void ParseTask::redirect(const tspath::RootedFilePath& fileName, const tspath::PathKey& redirectPath) {
  auto redirected = std::make_unique<ParseTask>();
  redirected->normalizedFilePath = fileName;
  redirected->path = redirectPath;
  redirected->libFile = libFile;
  redirected->includeReason = includeReason;
  redirectedParseTask = redirected.get();
  // increaseDepth and elideOnDepth are not copied to redirects, otherwise their depth would be double counted.
  subTasks.clear();
  subTasks.push_back(std::move(redirected));
}

void ParseTask::loadAutomaticTypeDirectives(FileLoader& loader) {
  loader.resolveAutomaticTypeDirectives(normalizedFilePath, *this);
}

void ParseTask::addSubTask(ResolvedRef ref, LibFilePtr lib) {
  auto subTask = std::make_unique<ParseTask>();
  subTask->normalizedFilePath = std::move(ref.fileName);
  subTask->path = std::move(ref.path);
  subTask->libFile = std::move(lib);
  subTask->increaseDepth = ref.increaseDepth;
  subTask->elideOnDepth = ref.elideOnDepth;
  subTask->includeReason = std::move(ref.includeReason);
  subTask->packageId = std::move(ref.packageId);
  subTasks.push_back(std::move(subTask));
}

void FilesParser::parse(FileLoader& loader, std::vector<std::unique_ptr<ParseTask>>& tasks) {
  start(loader, tasks, 0);
  wg_.runAndWait();
}

void FilesParser::start(FileLoader& loader, std::vector<std::unique_ptr<ParseTask>>& tasks, int64_t depth) {
  for (std::unique_ptr<ParseTask>& taskOwner : tasks) {
    ParseTask* task = taskOwner.get();
    TSPP_ASSERT(!task->path.empty(), "parse task must have a path key");
    auto [data, loaded] = taskDataByPath_.loadOrEmplace(task->path, [task] {
      auto candidate = std::make_shared<ParseTaskData>();
      candidate->tasks[task->normalizedFilePath] = task;
      return candidate;
    });
    wg_.queue([this, &loader, task, data, loaded, depth] {
      std::lock_guard lock(data->mu);
      bool startSubtasks = false;
      if (loaded) {
        if (auto it = data->tasks.find(task->normalizedFilePath); it != data->tasks.end()) {
          task->loadedTask = it->second;
        } else {
          data->tasks[task->normalizedFilePath] = task;
          // This is new task for file name - so load subtasks if there was loading for any other casing
          startSubtasks = data->startedSubTasks;
        }
      }

      // Propagate packageId to data if we have one and data doesn't yet
      if (data->packageId.name.empty() && task->packageId.has_value()) {
        data->packageId = *task->packageId;
      }

      int64_t currentDepth = task->increaseDepth ? depth + 1 : depth;
      bool lowered = currentDepth < data->lowestDepth;
      if (lowered) {
        // If we're seeing this task at a lower depth than before,
        // reprocess its subtasks to ensure they are loaded.
        data->lowestDepth = currentDepth;
        startSubtasks = true;
        data->startedSubTasks = true;
      }

      if (task->elideOnDepth && currentDepth > maxDepth_) {
        return;
      }

      for (auto& [fileName, taskByFileName] : data->tasks) {
        bool loadSubTasks = startSubtasks;
        bool loadedHere = false;
        if (!taskByFileName->loaded) {
          taskByFileName->load(loader);
          loadedHere = true;
          if (taskByFileName->redirectedParseTask != nullptr) {
            // Always load redirected task
            loadSubTasks = true;
            data->startedSubTasks = true;
          }
        }
        if (loadSubTasks && (lowered || !taskByFileName->startedSubTasks)) {
          taskByFileName->startedSubTasks = true;
          start(loader, taskByFileName->subTasks, data->lowestDepth);
        }
        // Not in tsgo, which binds every file in a later pass. Binding here, on the thread that just parsed the file
        // and after its imports are queued, walks a tree that is still in cache without delaying the files it
        // imports. The binder reads only the file, so the result is the same.
        if (loadedHere && taskByFileName->file != nullptr) {
          binder::bindSourceFile(taskByFileName->file);
        }
      }
    });
  }
}

ProcessedFiles FilesParser::getProcessedFiles(FileLoader& loader) {
  auto totalFileCount = static_cast<size_t>(loader.totalFileCount.load());
  auto libFileCount = static_cast<size_t>(loader.libFileCount.load());

  ProcessedFiles result;
  std::vector<ast::SourceFile*> files;
  files.reserve(totalFileCount - libFileCount);
  std::vector<ast::SourceFile*> libFiles;
  libFiles.reserve(totalFileCount);
  result.filesByPath.reserve(totalFileCount);
  result.resolvedModules.reserve(totalFileCount);
  result.sourceFileMetaDatas.reserve(totalFileCount);
  result.fileIncludeData.fileIncludeReasons.reserve(totalFileCount);
  // stores 'filename -> file association' ignoring case
  // used to track cases when two file names differ only in casing
  std::optional<ankerl::unordered_dense::map<tspath::PathKey, ParseTask*>> tasksSeenByNameIgnoreCase;
  if (loader.caseSensitivity.isCaseSensitive()) {
    tasksSeenByNameIgnoreCase.emplace();
    tasksSeenByNameIgnoreCase->reserve(totalFileCount);
  }
  FileIncludeData& includeData = result.fileIncludeData;
  const core::CompilerOptions& compilerOptions = *loader.opts.config->compilerOptions();
  bool canUseProjectReferenceSource = loader.opts.canUseProjectReferenceSource();
  // Go keeps these maps nil unless deduplicatePackages is on.
  bool deduplicatePackages = !core::isFalse(compilerOptions.deduplicatePackages);
  ankerl::unordered_dense::map<std::string, ast::SourceFile*> packageIdToSourceFile;  // keyed by Go's PackageId struct
  auto packageIdKey = [](const module::PackageId& id) {
    return id.name + '\0' + id.subModuleName + '\0' + id.version + '\0' + id.peerDependencies;
  };

  using SeenMap = ankerl::unordered_dense::map<ParseTaskData*, tspath::RootedFilePath>;
  std::function<void(std::vector<std::unique_ptr<ParseTask>>&, SeenMap&)> collectFiles =
      [&](std::vector<std::unique_ptr<ParseTask>>& tasks, SeenMap& seen) {
        for (std::unique_ptr<ParseTask>& taskOwner : tasks) {
          ParseTask* task = taskOwner.get();
          FileIncludeReasonPtr includeReason = task->includeReason;
          // Exclude automatic type directive tasks from include reason processing,
          // as these are internal implementation details and should not contribute
          // to the reasons for including files.
          if (task->redirectedParseTask == nullptr && !task->isForAutomaticTypeDirective) {
            if (task->loadedTask != nullptr) {
              task = task->loadedTask;
            }
            addIncludeReason(includeData, task, includeReason);
          }
          std::shared_ptr<ParseTaskData> data = taskDataByPath_.load(task->path).value_or(nullptr);
          if (!task->loaded) {
            continue;
          }

          // ensure we only walk each task once
          if (auto it = seen.find(data.get()); it != seen.end()) {
            const tspath::RootedFilePath& checkedName = it->second;
            // Go records a dropped casing in duplicateSourceFiles; the loader owns every parsed file here.
            if (!core::isFalse(compilerOptions.forceConsistentCasingInFileNames)) {
              // Check if it differs only in drive letters its ok to ignore that error:
              std::string checkedAbsolutePath = checkedName.withoutRoot();
              std::string inputAbsolutePath = task->normalizedFilePath.withoutRoot();
              if (checkedAbsolutePath != inputAbsolutePath) {
                includeData.addProcessingDiagnosticsForFileCasing(task->path, checkedName.asString(),
                                                                  task->normalizedFilePath.asString(), includeReason);
              }
            }
            continue;
          }
          seen[data.get()] = task->normalizedFilePath;

          if (tasksSeenByNameIgnoreCase.has_value()) {
            tspath::PathKey pathLowerCase = task->path.caseInsensitiveKey();
            if (auto existing = tasksSeenByNameIgnoreCase->find(pathLowerCase);
                existing != tasksSeenByNameIgnoreCase->end()) {
              includeData.addProcessingDiagnosticsForFileCasing(existing->second->path,
                                                                existing->second->normalizedFilePath.asString(),
                                                                task->normalizedFilePath.asString(), includeReason);
            } else {
              (*tasksSeenByNameIgnoreCase)[pathLowerCase] = task;
            }
          }

          for (const module::DiagAndArgs& trace : task->result->typeResolutionsTrace) {
            loader.host.trace(*trace.message, trace.args);
          }
          for (const module::DiagAndArgs& trace : task->result->resolutionsTrace) {
            loader.host.trace(*trace.message, trace.args);
          }

          ast::SourceFile* file = task->file;
          if (deduplicatePackages && !data->packageId.name.empty()) {
            std::string key = packageIdKey(data->packageId);
            if (auto packageIdFile = packageIdToSourceFile.find(key); packageIdFile != packageIdToSourceFile.end()) {
              const tspath::PathKey& target = packageIdFile->second->parseOptions.pathKey;
              result.redirectTargetsMap[target].push_back(task->normalizedFilePath);
              auto redirectsFile = std::make_shared<RedirectsFile>();
              redirectsFile->index = files.size() + result.redirectFilesByPath.size();
              redirectsFile->fileName = task->normalizedFilePath;
              redirectsFile->path = task->path;
              redirectsFile->target = target;
              result.redirectFilesByPath[task->path] = std::move(redirectsFile);
              result.filesByPath[task->path] = packageIdFile->second;
              if (data->lowestDepth > 0) {
                result.sourceFilesFoundSearchingNodeModules.insert(task->path);
              }
              continue;
            }
            if (file != nullptr) {
              packageIdToSourceFile[key] = file;
            }
          }

          if (!task->subTasks.empty()) {
            collectFiles(task->subTasks, seen);
          }

          // Exclude automatic type directive tasks from include reason processing,
          // as these are internal implementation details and should not contribute
          // to the reasons for including files.
          if (task->redirectedParseTask != nullptr) {
            if (!canUseProjectReferenceSource) {
              result.outputFileToProjectReferenceSource[task->redirectedParseTask->path] = task->normalizedFilePath;
            }
            continue;
          }

          if (task->isForAutomaticTypeDirective) {
            result.typeResolutionsInFile[task->path] = std::move(task->result->typeResolutionsInFile);
            includeData.processingDiagnostics.insert(includeData.processingDiagnostics.end(),
                                                     task->result->processingDiagnostics.begin(),
                                                     task->result->processingDiagnostics.end());
            continue;
          }
          const tspath::PathKey& path = task->path;

          includeData.processingDiagnostics.insert(includeData.processingDiagnostics.end(),
                                                   task->result->processingDiagnostics.begin(),
                                                   task->result->processingDiagnostics.end());

          if (file == nullptr) {
            result.missingFiles.insert(path);
            continue;
          }

          if (task->libFile != nullptr) {
            libFiles.push_back(file);
            result.libFiles[path] = task->libFile;
          } else {
            files.push_back(file);
          }
          result.filesByPath[path] = file;
          result.resolvedModules[path] = std::move(task->result->resolutionsInFile);
          if (!task->result->typeResolutionsInFile.empty()) {
            result.typeResolutionsInFile[path] = std::move(task->result->typeResolutionsInFile);
          }
          result.sourceFileMetaDatas[path] = std::move(task->result->metadata);

          if (task->result->jsxRuntimeImportSpecifier != nullptr) {
            result.jsxRuntimeImportSpecifiers[path] = task->result->jsxRuntimeImportSpecifier;
          }
          if (task->result->importHelpersImportSpecifier != nullptr) {
            result.importHelpersImportSpecifiers[path] = task->result->importHelpersImportSpecifier;
          }
          if (data->lowestDepth > 0) {
            result.sourceFilesFoundSearchingNodeModules.insert(path);
          }
        }
      };

  SeenMap seen;
  seen.reserve(totalFileCount);
  collectFiles(loader.rootTasks, seen);

  loader.sortLibs(libFiles);

  size_t libCount = libFiles.size();
  result.files = std::move(libFiles);
  result.files.insert(result.files.end(), files.begin(), files.end());
  for (auto& [path, redirectFile] : result.redirectFilesByPath) {
    redirectFile->index += libCount;
  }

  std::vector<tspath::PathKey> keys = loader.pathForLibFileResolutions.keys();
  std::sort(keys.begin(), keys.end());
  for (const tspath::PathKey& key : keys) {
    std::shared_ptr<LibResolution> value = *loader.pathForLibFileResolutions.load(key);
    module::ModeAwareCache<module::ResolvedModulePtr> cache;
    cache[module::ModeAwareCacheKey{.name = value->libraryName, .mode = core::ModuleKind::CommonJS}] =
        value->resolution;
    result.resolvedModules[key] = std::move(cache);
    for (const module::DiagAndArgs& trace : value->trace) {
      loader.host.trace(*trace.message, trace.args);
    }
  }

  result.finishedProcessing = true;
  result.projectReferenceFileMapper = loader.projectReferences.mapper;
  {
    std::lock_guard lock(loader.ownedFilesMu);
    result.ownedFiles = std::move(loader.ownedFiles);
  }
  result.syntheticImportFactory = std::move(loader.factory);
  return result;
}

void FilesParser::addIncludeReason(FileIncludeData& includeProcessor, ParseTask* task,
                                   const FileIncludeReasonPtr& reason) {
  if (task->redirectedParseTask != nullptr) {
    addIncludeReason(includeProcessor, task->redirectedParseTask, reason);
  } else if (task->loaded) {
    includeProcessor.fileIncludeReasons[task->path].push_back(reason);
  }
}

}  // namespace tspp::compiler

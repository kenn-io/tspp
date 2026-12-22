#pragma once

// The program loader's internal types: fileloader.go, filesparser.go, projectreferencefilemapper.go and
// projectreferenceparser.go. Go's garbage-collected parse task graph becomes tasks owned by their parent's subTasks
// (or the loader's rootTasks), with loadedTask and redirectedParseTask as non-owning pointers into that tree.

#include <atomic>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "compiler/compiler.hpp"
#include "core/workgroup.hpp"

namespace tspp::compiler {

// projectreferencefilemapper.go

class ProjectReferenceFileMapper {
 public:
  tsoptions::ParsedCommandLinePtr config;
  bool useSourceOfProjectReference = false;
  std::unordered_set<tspath::PathKey> dtsDirectories;
  // All the resolved references needed
  std::unordered_map<tspath::PathKey, tsoptions::ParsedCommandLinePtr> configToProjectReference;
  // Map of config file to its references
  std::unordered_map<tspath::PathKey, std::vector<tspath::PathKey>> referencesInConfigFile;
  tsoptions::SourceOutputAndProjectReferenceMap sourceToProjectReference;
  tsoptions::SourceOutputAndProjectReferenceMap outputDtsToProjectReference;
  // Store all the realpath from dts in node_modules to source file from project reference needed during parsing so
  // it can be used later. A stored null means the path was checked and maps to nothing.
  collections::SyncMap<tspath::PathKey, std::shared_ptr<tsoptions::SourceOutputAndProjectReference>>
      realpathDtsToSource;

  tspath::PathKey rootConfigPath() const;
  // The redirected file name and path, or empty ones.
  std::pair<tspath::RootedFilePath, tspath::PathKey> getParseFileRedirect(const tspath::RootedFilePath& fileName,
                                                                          const tspath::PathKey& path) const;
  std::vector<tsoptions::ParsedCommandLine*> getResolvedProjectReferences() const;
  tsoptions::SourceOutputAndProjectReference* getProjectReferenceFromSource(const tspath::PathKey& path) const;
  tsoptions::SourceOutputAndProjectReference* getProjectReferenceFromOutputDts(const tspath::PathKey& path) const;
  bool isSourceFromProjectReference(const tspath::PathKey& path) const;
  // The redirect's command line (or null) and the file name to resolve from.
  std::pair<tsoptions::ParsedCommandLine*, tspath::RootedFilePath> getRedirectForResolution(
      const tspath::RootedFilePath& fileName, const tspath::PathKey& path) const;
  const std::shared_ptr<core::CompilerOptions>& getCompilerOptionsForFile(const tspath::RootedFilePath& fileName,
                                                                          const tspath::PathKey& path) const;
  using RangeCallback = std::function<bool(const tspath::PathKey& path, tsoptions::ParsedCommandLine* config,
                                           tsoptions::ParsedCommandLine* parent, size_t index)>;
  bool rangeResolvedProjectReference(const RangeCallback& f) const;

 private:
  bool rangeResolvedReferenceWorker(std::span<const tspath::PathKey> references, const RangeCallback& f,
                                    tsoptions::ParsedCommandLine* parent,
                                    std::unordered_set<tspath::PathKey>& seenRef) const;
};

// The resolution host of the program: the compiler host's file system, resolving from the config's directory.
class CompilerResolutionHost final : public module::ResolutionHost {
 public:
  CompilerResolutionHost(CompilerHost& host, tspath::RootedDirectoryPath baseDirectory)
      : host_(host), baseDirectory_(std::move(baseDirectory)) {}
  vfs::FS& fs() override { return host_.fs(); }
  tspath::RootedDirectoryPath getCurrentDirectory() override { return baseDirectory_; }

 private:
  CompilerHost& host_;
  tspath::RootedDirectoryPath baseDirectory_;
};

class ProjectReferenceFileMapperBuilder {
 public:
  std::shared_ptr<ProjectReferenceFileMapper> mapper;
  std::unique_ptr<CompilerResolutionHost> ownedHost;
  module::ResolutionHost* host = nullptr;

  std::pair<tspath::RootedFilePath, tspath::PathKey> getParseFileRedirect(const tspath::RootedFilePath& fileName,
                                                                          const tspath::PathKey& path);
  std::pair<tsoptions::ParsedCommandLine*, tspath::RootedFilePath> getRedirectForResolution(
      const tspath::RootedFilePath& fileName, const tspath::PathKey& path);
  const std::shared_ptr<core::CompilerOptions>& getCompilerOptionsForFile(const tspath::RootedFilePath& fileName,
                                                                          const tspath::PathKey& path);
  tsoptions::ParsedCommandLine* getRedirectParsedCommandLineForResolution(const tspath::RootedFilePath& fileName,
                                                                          const tspath::PathKey& path);

 private:
  void resolveSymlink(const tspath::RootedFilePath& fileName, const tspath::PathKey& path);
};

// filesparser.go

struct ParseTaskResult {
  ast::SourceFileMetaData metadata;
  module::ModeAwareCache<module::ResolvedModulePtr> resolutionsInFile;
  std::vector<module::DiagAndArgs> resolutionsTrace;
  module::ModeAwareCache<module::ResolvedTypeReferenceDirectivePtr> typeResolutionsInFile;
  std::vector<module::DiagAndArgs> typeResolutionsTrace;
  std::vector<ProcessingDiagnosticPtr> processingDiagnostics;
  ast::Node* importHelpersImportSpecifier = nullptr;
  std::shared_ptr<JsxRuntimeImportSpecifier> jsxRuntimeImportSpecifier;
  // The task's path ignoring case, on a case-sensitive file system. Computed here because tasks load in parallel.
  tspath::PathKey pathLowerCase;
};

class FileLoader;
struct ParseTaskData;

struct ResolvedRef {
  tspath::RootedFilePath fileName;
  tspath::PathKey path;
  bool increaseDepth = false;
  bool elideOnDepth = false;
  FileIncludeReasonPtr includeReason;
  std::optional<module::PackageId> packageId;
};

struct ParseTask {
  tspath::RootedFilePath normalizedFilePath;
  tspath::PathKey path;
  ast::SourceFile* file = nullptr;
  LibFilePtr libFile;
  ParseTask* redirectedParseTask = nullptr;
  std::vector<std::unique_ptr<ParseTask>> subTasks;
  bool loaded = false;
  bool startedSubTasks = false;
  bool isForAutomaticTypeDirective = false;
  bool failedLookup = false;
  FileIncludeReasonPtr includeReason;
  std::optional<module::PackageId> packageId;
  bool increaseDepth = false;
  bool elideOnDepth = false;
  ParseTask* loadedTask = nullptr;
  ParseTaskData* data = nullptr;  // the record shared by every task for this path, once the task is started
  // Most tasks are duplicate references to an already-loaded file, so state produced by loading lives in a separately
  // allocated record that is only created when the task is loaded.
  std::unique_ptr<ParseTaskResult> result;

  void load(FileLoader& loader);
  void redirect(const tspath::RootedFilePath& fileName, const tspath::PathKey& path);
  void loadAutomaticTypeDirectives(FileLoader& loader);
  void addSubTask(ResolvedRef ref, LibFilePtr libFile);
};

struct ParseTaskData {
  // map of tasks by file casing
  std::map<tspath::RootedFilePath, ParseTask*> tasks;
  std::mutex mu;
  int64_t lowestDepth = std::numeric_limits<int64_t>::max();  // Go int
  bool startedSubTasks = false;
  module::PackageId packageId;
  // For getProcessedFiles: why the file is included, in the order of the walk, and whether the walk has reached it.
  std::vector<FileIncludeReasonPtr> includeReasons;
  const tspath::RootedFilePath* seenName = nullptr;
};

class FilesParser {
 public:
  FilesParser(bool singleThreaded, int64_t maxDepth) : wg_(singleThreaded), maxDepth_(maxDepth) {}

  void parse(FileLoader& loader, std::vector<std::unique_ptr<ParseTask>>& tasks);
  ProcessedFiles getProcessedFiles(FileLoader& loader);

 private:
  void start(FileLoader& loader, std::vector<std::unique_ptr<ParseTask>>& tasks, int64_t depth);
  // Go adds to the include data's map by path; the reasons gather in the task data until the walk is done.
  void addIncludeReason(ParseTask* task, const FileIncludeReasonPtr& reason);

  core::WorkGroup wg_;
  collections::SyncMap<tspath::PathKey, std::shared_ptr<ParseTaskData>> taskDataByPath_;
  std::vector<std::pair<const tspath::PathKey*, ParseTaskData*>> includedData_;  // in the order of their first reason
  int64_t maxDepth_;
};

// fileloader.go

struct LibResolution {
  std::string libraryName;
  module::ResolvedModulePtr resolution;
  std::vector<module::DiagAndArgs> trace;
};

struct SourceFileFromReferenceDiagnostic {
  const diagnostics::Message* message = nullptr;
  std::vector<std::string> args;
};

class FileLoader {
 public:
  FileLoader(const ProgramOptions& opts, bool singleThreaded);

  const ProgramOptions& opts;
  CompilerHost& host;
  std::shared_ptr<module::DefaultResolver> resolver;
  tspath::RootedDirectoryPath defaultLibraryPath;
  tspath::CaseSensitivity caseSensitivity;
  const tspath::ExtensionGroups& supportedExtensions;
  const tspath::ExtensionGroups& supportedExtensionsWithJsonIfResolveJsonModule;

  FilesParser filesParser;
  std::vector<std::unique_ptr<ParseTask>> rootTasks;

  std::atomic<int> totalFileCount = 0;
  std::atomic<int> libFileCount = 0;

  std::mutex factoryMu;
  std::unique_ptr<ast::NodeFactory> factory;

  ProjectReferenceFileMapperBuilder projectReferences;

  collections::SyncMap<std::string, LibFilePtr> pathForLibFileCache;
  collections::SyncMap<tspath::PathKey, std::shared_ptr<LibResolution>> pathForLibFileResolutions;

  // Every file parsed, including those the program later drops.
  std::mutex ownedFilesMu;
  std::vector<std::shared_ptr<ast::SourceFile>> ownedFiles;

  tspath::PathKey toPath(const tspath::RootedPath& file) const { return caseSensitivity.pathKey(file); }
  void addRootTask(const tspath::RootedFilePath& fileName, LibFilePtr libFile, FileIncludeReasonPtr includeReason);
  // Go addRootFileTask, returning the task instead of adding it.
  std::unique_ptr<ParseTask> newRootFileTask(const tspath::RootedFilePath& fileName, const std::string& referenceText,
                                             LibFilePtr libFile, FileIncludeReasonPtr includeReason);
  void addAutomaticTypeDirectiveTasks();
  void resolveAutomaticTypeDirectives(const tspath::RootedFilePath& containingFileName, ParseTask& task);
  void addProjectReferenceTasks(bool singleThreaded);
  void sortLibs(std::vector<ast::SourceFile*>& libFiles) const;
  int getDefaultLibFilePriority(const ast::SourceFile* a) const;
  ast::SourceFileMetaData loadSourceFileMetaData(const tspath::RootedFilePath& fileName);
  ast::SourceFile* parseSourceFile(ParseTask& t);
  bool isSupportedExtension(const tspath::PathKey& canonicalFileName) const;
  std::optional<SourceFileFromReferenceDiagnostic> getSourceFileFromReference(const tspath::RootedFilePath& fileName,
                                                                              const std::string& referenceText,
                                                                              tspath::RootedFilePath& resolvedFile,
                                                                              tspath::PathKey& resolvedPath);
  ProcessingDiagnosticPtr resolveTripleslashPathReference(const std::string& moduleName,
                                                          const tspath::RootedFilePath& containingFile, int index,
                                                          ResolvedRef& result);
  void resolveTypeReferenceDirectives(ParseTask& t);
  void resolveImportsAndModuleAugmentations(ParseTask& t);
  ast::Node* createSyntheticImport(std::string_view text, ast::SourceFile* file);
  LibFilePtr pathForLibFile(const std::string& name);
  std::pair<module::ResolvedModulePtr, std::vector<module::DiagAndArgs>> resolveLibrary(
      const std::string& libraryName, const tspath::RootedFilePath& resolveFrom);
};

std::string joinSupportedExtensions(const tspath::ExtensionGroups& extensions);

core::ModuleKind getModeForUsageLocation(const tspath::RootedFilePath& fileName, const ast::SourceFileMetaData& meta,
                                         ast::Node* usage, const core::CompilerOptions* options);
core::ModuleKind getDefaultResolutionModeForFile(const tspath::RootedFilePath& fileName,
                                                 const ast::SourceFileMetaData& meta,
                                                 const core::CompilerOptions& options);
core::ModuleKind getEmitSyntaxForUsageLocationWorker(const tspath::RootedFilePath& fileName,
                                                     const ast::SourceFileMetaData& meta, ast::Node* usage,
                                                     const core::CompilerOptions& options);

// Unless singleThreaded, cleanup frees the loader in the background: a large program's tasks take tens of milliseconds
// to free, with nothing else to run meanwhile.
ProcessedFiles processAllProgramFiles(const ProgramOptions& opts, bool singleThreaded,
                                      std::shared_ptr<module::ResolutionData>& resolutionData,
                                      core::BackgroundWork& cleanup);

// projectreferenceparser.go

struct ProjectReferenceParseTask {
  tspath::RootedFilePath configName;
  tsoptions::ParsedCommandLinePtr resolved;
  std::vector<std::shared_ptr<ProjectReferenceParseTask>> subTasks;

  void parse(FileLoader& loader);
};

// Go's projectReferenceParser: parses the project references (and theirs) in parallel and fills the loader's mapper.
void parseProjectReferences(FileLoader& loader, bool singleThreaded,
                            std::span<const tspath::RootedFilePath> projectReferences);

}  // namespace tspp::compiler

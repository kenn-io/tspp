#pragma once

// Port of tsc/internal/compiler (the program loader): host.go, fileInclude.go, processingDiagnostic.go,
// includeprocessor.go, fileloader.go, filesparser.go, projectreferencefilemapper.go, projectreferenceparser.go and
// program.go, plus emitter.go's emit filter. Ported so far: building a program's file list and resolutions, and its
// config file, syntactic and program (option and file inclusion) diagnostics. The checker pool, emit, content
// mappers and the language service's use of project reference sources are not ported.

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <ankerl/unordered_dense.h>

#include "ast/ast.hpp"
#include "checker/checker.hpp"
#include "checker/emitresolver.hpp"
#include "collections/syncmap.hpp"
#include "core/function_ref.hpp"
#include "core/options.gen.hpp"
#include "core/tristate.gen.hpp"
#include "core/workgroup.hpp"
#include "module/module.hpp"
#include "modulespecifiers/types.hpp"
#include "tsoptions/tsoptions.hpp"
#include "tspath/path.hpp"
#include "vfs/vfs.hpp"

namespace tspp::compiler {

// host.go

class CompilerHost {
 public:
  virtual ~CompilerHost() = default;
  virtual vfs::FS& fs() = 0;
  virtual tspath::RootedDirectoryPath defaultLibraryPath() = 0;
  virtual void trace(const diagnostics::Message& message, std::span<const std::string> args) = 0;
  // The parsed file, or null if it cannot be read. Thread-safe.
  virtual std::shared_ptr<ast::SourceFile> getSourceFile(const ast::SourceFileParseOptions& opts) = 0;
  virtual tsoptions::ParsedCommandLinePtr getResolvedProjectReference(const tspath::RootedFilePath& fileName,
                                                                      const tspath::PathKey& path) = 0;
};

using TraceFunc = std::function<void(const diagnostics::Message&, std::span<const std::string>)>;

// Go NewCachedFSCompilerHost: a host over fs wrapped in a caching file system.
std::unique_ptr<CompilerHost> newCachedFSCompilerHost(vfs::FS& fs, tspath::RootedDirectoryPath defaultLibraryPath,
                                                      tsoptions::ExtendedConfigCache* extendedConfigCache,
                                                      TraceFunc trace);
std::unique_ptr<CompilerHost> newCompilerHost(vfs::FS& fs, tspath::RootedDirectoryPath defaultLibraryPath,
                                              tsoptions::ExtendedConfigCache* extendedConfigCache, TraceFunc trace);

// fileInclude.go

enum class FileIncludeKind : uint8_t {
  // References from file
  Import,
  ReferenceFile,
  TypeReferenceDirective,
  LibReferenceDirective,

  RootFile,
  LibFile,
  AutomaticTypeDirectiveFile,
  ContentMapperSupplemental,
};

// Identifies a synthetic import by kind rather than by node.
enum class SyntheticImportKind : uint8_t { None, Helpers, JSXRuntime };

struct ReferencedFileData {
  tspath::PathKey file;
  int index = 0;
  SyntheticImportKind synthetic = SyntheticImportKind::None;
};

struct AutomaticTypeDirectiveFileData {
  std::string typeReference;
  module::PackageId packageId;
};

struct FileIncludeReason {
  FileIncludeKind kind = FileIncludeKind::Import;
  bool isDefaultLib = false;
  int index = 0;
  std::optional<ReferencedFileData> referencedFile;
  std::optional<AutomaticTypeDirectiveFileData> automaticTypeDirective;
  tspath::PathKey canonicalSourceFile;

  bool isReferencedFile() const { return kind <= FileIncludeKind::LibReferenceDirective; }
};
using FileIncludeReasonPtr = std::shared_ptr<const FileIncludeReason>;

FileIncludeReasonPtr newReferencedFileIncludeReason(FileIncludeKind kind, const tspath::PathKey& file, int index,
                                                    SyntheticImportKind synthetic);

// processingDiagnostic.go

enum class ProcessingDiagnosticKind { UnknownReference, ExplainingFileInclude };

struct IncludeExplainingDiagnostic {
  tspath::PathKey file;
  FileIncludeReasonPtr diagnosticReason;
  const diagnostics::Message* message = nullptr;
  std::vector<std::string> args;
};

struct ProcessingDiagnostic {
  ProcessingDiagnosticKind kind = ProcessingDiagnosticKind::UnknownReference;
  FileIncludeReasonPtr reason;
  std::shared_ptr<IncludeExplainingDiagnostic> explanation;
};
using ProcessingDiagnosticPtr = std::shared_ptr<const ProcessingDiagnostic>;

// includeprocessor.go

struct FileIncludeData {
  ankerl::unordered_dense::map<tspath::PathKey, std::vector<FileIncludeReasonPtr>> fileIncludeReasons;
  std::vector<ProcessingDiagnosticPtr> processingDiagnostics;

  void addProcessingDiagnostic(ProcessingDiagnosticPtr d) { processingDiagnostics.push_back(std::move(d)); }
  // reasonsSoFar: why file is included, as far as the walk that found the difference has come.
  void addProcessingDiagnosticsForFileCasing(const tspath::PathKey& file,
                                             std::span<const FileIncludeReasonPtr> reasonsSoFar,
                                             const std::string& existingCasing, const std::string& currentCasing,
                                             const FileIncludeReasonPtr& reason);
};

// fileloader.go

struct LibFile {
  std::string name;
  tspath::RootedFilePath path;
  tspath::PathKey pathKey;
  bool replaced = false;
};
using LibFilePtr = std::shared_ptr<const LibFile>;

struct JsxRuntimeImportSpecifier {
  std::string moduleReference;
  ast::Node* specifier = nullptr;
};

struct RedirectsFile {
  // Index of file at which this redirect file needs to be iterated
  size_t index = 0;
  tspath::RootedFilePath fileName;
  tspath::PathKey path;
  tspath::PathKey target;
};

class ProjectReferenceFileMapper;

// Go processedFiles: the program's files and what loading them found. Holds the source files (which a host may share
// between programs), including those parsed
// and then dropped (Go's duplicateSourceFiles), and the nodes of synthetic imports.
struct ProcessedFiles {
  std::vector<ast::SourceFile*> files;
  ankerl::unordered_dense::map<tspath::PathKey, ast::SourceFile*> filesByPath;
  std::shared_ptr<ProjectReferenceFileMapper> projectReferenceFileMapper;
  ankerl::unordered_dense::set<tspath::PathKey> missingFiles;
  ankerl::unordered_dense::map<tspath::PathKey, module::ModeAwareCache<module::ResolvedModulePtr>> resolvedModules;
  ankerl::unordered_dense::map<tspath::PathKey, module::ModeAwareCache<module::ResolvedTypeReferenceDirectivePtr>>
      typeResolutionsInFile;
  ankerl::unordered_dense::map<tspath::PathKey, ast::SourceFileMetaData> sourceFileMetaDatas;
  ankerl::unordered_dense::map<tspath::PathKey, std::shared_ptr<JsxRuntimeImportSpecifier>> jsxRuntimeImportSpecifiers;
  ankerl::unordered_dense::map<tspath::PathKey, ast::Node*> importHelpersImportSpecifiers;
  ankerl::unordered_dense::map<tspath::PathKey, LibFilePtr> libFiles;
  ankerl::unordered_dense::set<tspath::PathKey> sourceFilesFoundSearchingNodeModules;
  FileIncludeData fileIncludeData;
  // if file was included using source file and its output is actually part of program
  // this contains mapping from output to source file
  ankerl::unordered_dense::map<tspath::PathKey, tspath::RootedFilePath> outputFileToProjectReferenceSource;
  // Key is a file path. Value is the list of files that redirect to it (same package, different install location)
  ankerl::unordered_dense::map<tspath::PathKey, std::vector<tspath::RootedFilePath>> redirectTargetsMap;
  // filesByPath for redirect files
  ankerl::unordered_dense::map<tspath::PathKey, std::shared_ptr<RedirectsFile>> redirectFilesByPath;
  bool finishedProcessing = false;

  std::vector<std::shared_ptr<ast::SourceFile>> ownedFiles;
  std::unique_ptr<ast::NodeFactory> syntheticImportFactory;
};

// program.go

// Go newCheckerPoolWithAssignment's literals: the checkers without --checkers, and the most it accepts.
inline constexpr int64_t defaultCheckerCount = 4;
inline constexpr int64_t maxCheckerCount = 256;

struct ProgramOptions {
  tsoptions::ParsedCommandLinePtr config;
  bool useSourceOfProjectReference = false;
  core::Tristate singleThreaded = core::Tristate::Unknown;
  tspath::RootedDirectoryPath typingsLocation;
  std::string projectName;
  // SkipModuleResolution avoids all module and type reference resolution while
  // still collecting import metadata needed for emit.
  bool skipModuleResolution = false;
  // Checkers share what they compute through one store (--store), and one task checks that a discarded pass leaves the
  // store empty (--store-recheck).
  bool useStore = false;
  bool storeDiscardAndRecheck = false;
  // With useStore, how many checkers (tasks) check the files; 0 and 1 are the pool's one checker. Output must equal one
  // task's.
  int storeTasks = 0;
  // With storeTasks, each task checks on a thread of its own, as --store does. Without it, tests run the tasks on one
  // thread, where they take the files in turn.
  bool storeTaskThreads = false;
  CompilerHost* host = nullptr;

  bool canUseProjectReferenceSource() const;
};

class Program;
class CheckerPool;

// fileInclude.go: where a referenced file's reason points in its source file.
struct ReferenceFileLocation {
  ast::SourceFile* file = nullptr;
  ast::Node* node = nullptr;
  const ast::FileReference* ref = nullptr;
  module::PackageId packageId;
  bool isSynthetic = false;

  std::string text() const;
  ast::DiagnosticPtr diagnosticAt(const diagnostics::Message& message, std::vector<std::string> args = {}) const;
};

std::shared_ptr<const ReferenceFileLocation> getReferencedLocation(const FileIncludeReason& r, Program& program);
ast::DiagnosticPtr toDiagnostic(const FileIncludeReasonPtr& r, Program& program, bool relativeFileName,
                                const tspath::RootedDirectoryPath& relativeTo);
ast::DiagnosticPtr toRelatedInfo(const FileIncludeReasonPtr& r, Program& program);

// processingDiagnostic.go
ast::DiagnosticPtr toDiagnostic(const ProcessingDiagnostic& d, Program& program);

// includeprocessor.go: turns the loader's processing diagnostics into program diagnostics, once, caching what the
// explanations look up. Its caches are keyed by FileIncludeReason address, so callers pass only reasons the program
// holds (in its file include data or processing diagnostics), which live as long as it does.
class IncludeProcessor {
 public:
  ast::DiagnosticsCollection& getDiagnostics(Program& p);
  std::shared_ptr<const ReferenceFileLocation> getReferenceLocation(const FileIncludeReasonPtr& r, Program& program);
  ast::Node* getCompilerOptionsObjectLiteralSyntax(Program& program);
  ast::DiagnosticPtr getRelatedInfo(const FileIncludeReasonPtr& r, Program& program);
  std::vector<ast::DiagnosticPtr> explainRedirectAndImpliedFormat(
      Program& program, const tspath::PathKey& filePath,
      const std::function<std::string(const tspath::RootedFilePath&)>& toFileName);

  struct ReasonDiagnosticKey {
    const FileIncludeReason* reason;
    bool relativeFileName;
    tspath::RootedDirectoryPath relativeTo;
    friend bool operator==(const ReasonDiagnosticKey&, const ReasonDiagnosticKey&) = default;
  };
  struct ReasonDiagnosticKeyHash {
    size_t operator()(const ReasonDiagnosticKey& key) const noexcept;
  };
  collections::SyncMap<ReasonDiagnosticKey, ast::DiagnosticPtr, ReasonDiagnosticKeyHash> reasonDiagnostics;

 private:
  collections::SyncMap<const FileIncludeReason*, std::shared_ptr<const ReferenceFileLocation>>
      reasonToReferenceLocation_;
  collections::SyncMap<const FileIncludeReason*, ast::DiagnosticPtr> includeReasonToRelatedInfo_;
  collections::SyncMap<tspath::PathKey, std::vector<ast::DiagnosticPtr>> redirectAndFileFormat_;
  std::unique_ptr<ast::DiagnosticsCollection> computedDiagnostics_;
  std::once_flag computedDiagnosticsOnce_;
  ast::Node* compilerOptionsSyntax_ = nullptr;
  std::once_flag compilerOptionsSyntaxOnce_;
};

// The source files, diagnostics and nodes a Program returns point into data the Program owns (as Go's garbage
// collector would keep them alive); they are valid while it lives.
// Go EmitResult, without the written files: tspp runs the part of emit that queries the checker and prints nothing.
struct EmitResult {
  bool emitSkipped = false;
  std::vector<ast::DiagnosticPtr> diagnostics;
};

class Program final : public modulespecifiers::ModuleSpecifierGenerationHost {
 public:
  // Go NewProgram. Parses on TBB worker threads; the caller provides their stack size (see core/stack.hpp).
  static std::unique_ptr<Program> newProgram(const ProgramOptions& opts);
  ~Program();

  std::span<ast::SourceFile* const> getSourceFiles() const { return processed_.files; }
  const core::CompilerOptions& options() const { return *opts_.config->compilerOptions(); }
  const tsoptions::ParsedCommandLine& commandLine() const { return *opts_.config; }
  const ProcessedFiles& processedFiles() const { return processed_; }
  bool singleThreaded() const;
  bool useStore() const { return opts_.useStore || opts_.storeDiscardAndRecheck; }
  // See ProgramOptions::storeTasks.
  int storeTasks() const { return opts_.useStore && !opts_.storeDiscardAndRecheck ? opts_.storeTasks : 0; }
  // Whether the store's threaded tasks met a result that depends on the order of the files, so one task checked them
  // again.
  bool recheckedWithOneTask() const { return recheckedWithOneTask_; }
  bool storeDiscardAndRecheck() const { return opts_.storeDiscardAndRecheck; }
  checker::CheckerStore* checkerStore();
  std::vector<ast::DiagnosticPtr> getConfigFileParsingDiagnostics() const;
  // Of one file, or of every file when sourceFile is null.
  std::vector<ast::DiagnosticPtr> getSyntacticDiagnostics(ast::SourceFile* sourceFile) const;
  // Of one file, or of every file when sourceFile is null: the bind diagnostics, the checker's diagnostics, the
  // file-located inclusion diagnostics, and the unused @ts-expect-error directives, less those a comment directive
  // suppresses.
  std::vector<ast::DiagnosticPtr> getSemanticDiagnostics(ast::SourceFile* sourceFile);
  std::vector<ast::DiagnosticPtr> getSuggestionDiagnostics(ast::SourceFile* sourceFile);
  // Of one file, or of every file when sourceFile is null: the diagnostics declaration emit reports.
  std::vector<ast::DiagnosticPtr> getDeclarationDiagnostics(ast::SourceFile* sourceFile);
  // Checker global diagnostics (for example missing global types under --noLib).
  std::vector<ast::DiagnosticPtr> getGlobalDiagnostics();
  // Binds every source file in the program once.
  void bindSourceFiles();
  // Immutable per-file dense page layout built once after binding and shared across all checkers in the pool.
  const checker::DenseLayout& denseLayout();
  // Immutable per-program checker prelude (built-in types, globals, merges) built once and shared across pool checkers,
  // or nullptr when startup created non-shareable inference state.
  const checker::CheckerPrelude* checkerPrelude();
  // Go GetTypeChecker: the pool's first checker, without locking.
  checker::Checker& getTypeChecker();
  // Go GetTypeCheckerForFile: the checker the pool assigned the file to, without locking.
  checker::Checker& getTypeCheckerForFile(ast::SourceFile* file);
  // Go GetTypeCheckerForFileExclusive: the file's checker, locked until the returned lock is released.
  std::pair<checker::Checker*, std::unique_lock<std::mutex>> getTypeCheckerForFileExclusive(ast::SourceFile* file);
  // The program's checkers (checkerpool.go), created on first use.
  CheckerPool& checkerPool();
  // Unported checker functions hit so far, by any created checker.
  std::vector<std::string_view> checkerUnportedFunctions();
  // The option and file-inclusion diagnostics, sorted and deduplicated.
  std::vector<ast::DiagnosticPtr> getProgramDiagnostics();
  std::vector<ast::DiagnosticPtr> getIncludeProcessorDiagnostics(ast::SourceFile* sourceFile);
  bool skipTypeChecking(const ast::SourceFile* sourceFile, bool ignoreNoCheck) const;
  // The counts --diagnostics and --extendedDiagnostics report.
  int64_t lineCount() const;
  int64_t identifierCount() const;
  int64_t symbolCount();
  int64_t typeCount();
  int64_t instantiationCount();
  // Go ExplainFiles (--explainFiles): each file, relative to currentDirectory, with why it is in the program.
  void explainFiles(const std::function<void(std::string_view)>& write,
                    const tspath::RootedDirectoryPath& currentDirectory);

  const symlinks::KnownSymlinks& getSymlinkCache() override;
  tspath::RootedDirectoryPath getGlobalTypingsCacheLocation() const override { return opts_.typingsLocation; }
  std::span<const tspath::RootedFilePath> getRedirectTargets(const tspath::PathKey& path) const override;
  bool fileExists(const tspath::RootedFilePath& file) const override { return host().fs().fileExists(file); }
  tspath::RootedDirectoryPath getNearestAncestorDirectoryWithPackageJson(
      const tspath::RootedDirectoryPath& directory) const override;
  packagejson::InfoCacheEntryPtr getPackageJsonInfo(const tspath::RootedFilePath& file) const override;
  tspath::RootedDirectoryPath baseDirectory() const override { return opts_.config->baseDirectory(); }
  tspath::CaseSensitivity caseSensitivity() const override { return caseSensitivity_; }
  tspath::RootedDirectoryPath commonSourceDirectory() override;
  CompilerHost& host() const { return *opts_.host; }
  tspath::PathKey pathKeyForFileName(const tspath::RootedFilePath& fileName) const {
    return caseSensitivity_.pathKey(fileName.asPath());
  }
  ast::SourceFile* getSourceFileByPath(const tspath::PathKey& path) const;
  const ast::SourceFileMetaData& getSourceFileMetaData(const tspath::PathKey& path) const;
  core::ModuleKind getImpliedNodeFormatForEmit(const tspath::RootedFilePath& fileName,
                                               const tspath::PathKey& path) const;
  core::ModuleKind getModeForUsageLocation(ast::SourceFile* sourceFile, ast::Node* location) const override;
  core::ModuleKind getDefaultResolutionModeForFile(ast::SourceFile* sourceFile) const override;
  core::ModuleKind getEmitSyntaxForUsageLocation(ast::SourceFile* sourceFile, ast::Node* location) const;
  module::ResolvedModulePtr getResolvedModule(const tspath::PathKey& file, std::string_view moduleReference,
                                              core::ModuleKind mode) const;
  module::ResolvedModulePtr getResolvedModuleFromModuleSpecifier(ast::SourceFile* file,
                                                                 ast::Node* moduleSpecifier) const override;
  ast::SourceFile* getSourceFileForResolvedModule(const module::ResolvedModule& resolved) const;
  tspath::RootedFilePath getSourceOfProjectReferenceIfOutputIncluded(const tspath::RootedFilePath& fileName,
                                                                     const tspath::PathKey& path) const override;
  tsoptions::SourceOutputAndProjectReference* getProjectReferenceFromSource(const tspath::PathKey& path) const override;
  tsoptions::SourceOutputAndProjectReference* getProjectReferenceFromOutputDts(const tspath::PathKey& path) const;
  tsoptions::ParsedCommandLine* getRedirectForResolution(const ast::SourceFile* file) const;
  const ankerl::unordered_dense::map<std::string, bool>& getPackagesMap();
  bool isSourceFileDefaultLibrary(const tspath::PathKey& path) const { return processed_.libFiles.contains(path); }
  bool isSourceFromProjectReference(const tspath::PathKey& path) const;
  bool isSourceFileFromExternalLibrary(const ast::SourceFile* file) const;
  bool isEmitBlocked(const tspath::RootedFilePath& emitFileName) const;
  IncludeProcessor& includeProcessor() { return includeProcessor_; }
  // Go Emit, for every file to emit or for targetSourceFiles when given: runs each file's script and declaration
  // transforms as far as they query the checker (emitter.go's transform), in file order, after Go's noEmit and
  // noEmitOnError handling.
  EmitResult emit(const std::vector<ast::SourceFile*>* targetSourceFiles);

 private:
  Program() = default;
  void verifyCompilerOptions();
  void blockEmittingOfFile(const tspath::RootedFilePath& emitFileName, ast::DiagnosticPtr diag);
  void verifyProjectReferences();
  bool checkSourceFilesBelongToPath(std::span<const tspath::RootedFilePath> sourceFiles,
                                    const tspath::RootedDirectoryPath& rootDirectory);
  void addProcessingDiagnostic(ProcessingDiagnosticPtr d) {
    processed_.fileIncludeData.addProcessingDiagnostic(std::move(d));
  }
  std::vector<ast::DiagnosticPtr> collectDiagnostics(
      ast::SourceFile* sourceFile,
      const std::function<std::vector<ast::DiagnosticPtr>(ast::SourceFile*)>& collect) const;
  // Go collectCheckerDiagnostics: one file on its checker, or every file grouped by checker, one task per checker.
  std::vector<ast::DiagnosticPtr> collectCheckerDiagnostics(
      ast::SourceFile* sourceFile,
      const std::function<std::vector<ast::DiagnosticPtr>(checker::Checker&, ast::SourceFile*)>& collect);
  bool canIncludeBindAndCheckDiagnostics(const ast::SourceFile* sourceFile) const;
  std::vector<ast::DiagnosticPtr> getSemanticDiagnosticsWithChecker(checker::Checker& c, ast::SourceFile* sourceFile);
  std::vector<ast::DiagnosticPtr> getSuggestionDiagnosticsWithChecker(checker::Checker& c, ast::SourceFile* sourceFile);
  std::vector<ast::DiagnosticPtr> getDeclarationDiagnosticsWithChecker(checker::Checker& c,
                                                                       ast::SourceFile* sourceFile);
  // Creates the store tasks once; false if the program has to run as one task.
  bool createStoreTaskCheckers(int tasks);
  std::vector<ast::DiagnosticPtr> getSemanticDiagnosticsWithStoreTasks(ast::SourceFile* firstFile);
  void forEachChecker(core::FunctionRef<void(checker::Checker& c)> cb);
  std::vector<ast::DiagnosticPtr> recheckWithOneStoreTask(ast::SourceFile* firstFile);
  // The task that checked file, once the store tasks have run.
  checker::Checker* storeTaskOwner(ast::SourceFile* file) const;
  checker::Checker* storeTaskForQueries() const;
  std::vector<ast::DiagnosticPtr> getBindAndCheckDiagnosticsWithChecker(checker::Checker& c,
                                                                        ast::SourceFile* sourceFile);
  // The diagnostics no comment directive suppresses, and the directives by line, with the used ones turned into
  // @ts-ignore.
  std::pair<std::vector<ast::DiagnosticPtr>, std::map<int32_t, ast::CommentDirective>>
  getDiagnosticsWithPrecedingDirectives(ast::SourceFile* sourceFile, std::vector<ast::DiagnosticPtr> diags);

  ProgramOptions opts_;
  std::shared_ptr<module::DefaultResolver> newResolver() const;
  std::once_flag knownSymlinksOnce_;
  std::optional<symlinks::KnownSymlinks> knownSymlinks_;
  std::shared_ptr<module::ResolutionData> resolutionData_;
  tspath::CaseSensitivity caseSensitivity_;
  ProcessedFiles processed_;
  IncludeProcessor includeProcessor_;
  std::vector<ast::DiagnosticPtr> programDiagnostics_;
  std::unordered_set<tspath::PathKey> hasEmitBlockingDiagnostics_;
  tspath::RootedDirectoryPath commonSourceDirectory_;
  std::once_flag commonSourceDirectoryOnce_;
  ankerl::unordered_dense::map<std::string, bool> packagesMap_;
  std::once_flag packagesMapOnce_;
  std::once_flag bindOnce_;
  // Whether bindSourceFiles has run, for symbolCount.
  std::atomic<bool> bound_ = false;
  std::once_flag denseLayoutOnce_;
  checker::DenseLayout denseLayout_;
  std::once_flag checkerPoolOnce_;
  std::unique_ptr<checker::CheckerHost> checkerHost_;
  // What this program's checkers share, each built on first use. recheckWithOneStoreTask replaces it.
  struct SharedCheckerState {
    std::once_flag preludeOnce;
    std::unique_ptr<checker::CheckerPrelude> prelude;
    std::once_flag storeOnce;
    std::unique_ptr<checker::CheckerStore> store;
  };
  std::unique_ptr<SharedCheckerState> sharedCheckerState_ = std::make_unique<SharedCheckerState>();
  std::vector<std::unique_ptr<checker::Checker>> storeTaskCheckers_;  // see storeTasks()
  std::vector<std::unique_ptr<checker::Checker>> discardedCheckers_;  // --store-recheck: see getSemanticDiagnostics
  std::vector<checker::Checker*> storeTaskOwners_;                    // the task that checked each file
  bool storeTasksDeclined_ = false;
  bool recheckedWithOneTask_ = false;  // see recheckWithOneStoreTask
  std::unique_ptr<CheckerPool> checkerPool_;
  core::BackgroundWork cleanup_;  // frees what loading the files left behind
};

// emitter.go
bool sourceFileMayBeEmitted(const ast::SourceFile& sourceFile, const Program& host, bool forceDtsEmit,
                            bool forceJsEmit);
std::vector<ast::SourceFile*> getSourceFilesToEmit(const Program& host, bool forceDtsEmit, bool forceJsEmit);
// emitter.go's transform, for the part that queries the checker; returns whether an output's emit was skipped.
bool emitTransform(Program& program, checker::EmitResolver& resolver, ast::SourceFile* sourceFile);

// program.go
// Go HandleNoEmitOptions: a result when noEmit, or noEmitOnError with errors, stops emit; nullopt to proceed.
std::optional<EmitResult> handleNoEmitOptions(Program& program, const std::vector<ast::SourceFile*>* files);
// Go GetDiagnosticsOfAnyProgram with the program's own bind and semantic diagnostics.
std::vector<ast::DiagnosticPtr> getDiagnosticsOfAnyProgram(Program& program, const std::vector<ast::SourceFile*>* files,
                                                           bool skipNoEmitCheckForDtsDiagnostics);

std::vector<ast::DiagnosticPtr> sortAndDeduplicateDiagnostics(std::vector<ast::DiagnosticPtr> diagnostics);

}  // namespace tspp::compiler

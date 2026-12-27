#pragma once

// Port of tsc/internal/testutil/harnessutil/harnessutil.go: compiling a compiler test's files on an in-memory file
// system with the test's options. tspp has no checker or emitter yet, so a compilation builds one program and reports
// its config, program, syntactic and semantic diagnostics (the semantic ones without the checker's); Go's pre-emit
// program, emit outputs and checker query orders are not ported. Go's t.Fatalf becomes an error string on the result.

#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "ast/ast.hpp"
#include "compiler/compiler.hpp"
#include "core/compileroptions.hpp"
#include "tsoptions/tsoptions.hpp"
#include "tspath/path.hpp"
#include "vfs/vfs.hpp"

namespace tspp::testutil::harnessutil {

struct TestFile {
  std::string unitName;
  std::string content;
};

// This maps a compiler setting to its string value, after splitting by commas, handling inclusions and exclusions,
// and deduplicating. For example, if a test file contains
//
//   // @target: esnext, es2015
//
// then one configuration maps "target" to "esnext", and another maps "target" to "es2015".
using TestConfiguration = std::map<std::string, std::string>;

struct NamedTestConfiguration {
  std::string name;
  TestConfiguration config;
};

struct HarnessOptions {
  tspath::CaseSensitivity caseSensitivity = tspath::caseSensitive;
  std::string baselineFile;
  std::string includeBuiltFile;
  std::string fileName;
  std::vector<std::string> libFiles;
  bool noImplicitReferences = false;
  tspath::RootedDirectoryPath currentDirectory;
  std::string symlink;
  std::string link;
  bool noTypesAndSymbols = false;
  bool fullEmitPaths = false;
  bool reportDiagnostics = false;
  bool captureSuggestions = false;
  std::string typescriptVersion;
  std::string checkOrder;
};

// The members are declared in the order they must be destroyed in reverse: the program reads the host, which reads
// the file systems.
struct CompilationResult {
  std::shared_ptr<core::CompilerOptions> options;
  HarnessOptions harnessOptions;
  std::unique_ptr<vfs::FS> testFS;
  std::unique_ptr<vfs::FS> fs;
  std::unique_ptr<compiler::CompilerHost> host;
  // The program checked before it is emitted; its diagnostics are reported when they are the shorter list.
  std::unique_ptr<compiler::Program> preProgram;
  // The program emitted before it is checked, as Go's harness reports.
  std::unique_ptr<compiler::Program> program;
  // Under checkOrder isolated, the program of each file checked or emitted on its own; it owns that file's
  // diagnostics.
  std::vector<std::unique_ptr<compiler::Program>> isolatedPrograms;
  std::vector<ast::DiagnosticPtr> diagnostics;
  // Unported checker functions reached during checking (D4: any non-empty entry fails the test).
  std::vector<std::string> unported;
  // Why the compilation could not run (Go's t.Fatalf), or empty.
  std::string error;
};

// Go testutil.TestProgramIsSingleThreaded: whether test programs check on one checker (TS_TEST_PROGRAM_SINGLE_THREADED,
// true by default).
bool testProgramIsSingleThreaded();
// TS_TEST_USE_STORE and TS_TEST_STORE_RECHECK select the store. TS_TEST_STORE_TASKS sets the task count.
bool testProgramUsesStore();
bool testProgramStoreRecheck();
int testProgramStoreTasks();
// TS_TEST_STORE_THREADS runs tasks on the worker pool. Otherwise they take turns on one thread.
bool testProgramStoreTaskThreads();

std::unique_ptr<CompilationResult> compileFiles(const std::vector<TestFile>& inputFiles,
                                                const std::vector<TestFile>& otherFiles,
                                                const TestConfiguration* testConfig,
                                                const tsoptions::ParsedCommandLinePtr& tsconfig,
                                                const tspath::RootedDirectoryPath& currentDirectory,
                                                const std::map<std::string, std::string>& symlinks);
std::unique_ptr<CompilationResult> compileFilesEx(const std::vector<TestFile>& inputFiles,
                                                  const std::vector<TestFile>& otherFiles,
                                                  const HarnessOptions& harnessOptions,
                                                  std::shared_ptr<core::CompilerOptions> compilerOptions,
                                                  const tspath::RootedDirectoryPath& currentDirectory,
                                                  const std::map<std::string, std::string>& symlinks,
                                                  const tsoptions::ParsedCommandLinePtr& tsconfig);
// Returns false with error set when an option is unknown or has an invalid value.
bool setOptionsFromTestConfig(const TestConfiguration& testConfig, core::CompilerOptions& compilerOptions,
                              HarnessOptions& harnessOptions, const tspath::RootedDirectoryPath& currentDirectory,
                              bool allowUnknownOptions, std::string& error);

// Go EnumerateFiles with testRegex `\.tsx?$`: the test files under folder (relative to the test data directory), in
// directory order.
std::vector<std::string> enumerateTestFiles(std::string_view folder, bool recursive);
// Returns no configurations and sets error when the options cannot vary as asked.
std::vector<NamedTestConfiguration> getFileBasedTestConfigurations(
    const std::map<std::string, std::string>& settings, const std::set<std::string, std::less<>>& varyByOptions,
    std::string& error);
std::string getConfigNameFromFileName(std::string_view filename);
// The reason the harness skips a test with these options (Go t.Skipf), or empty. Sets error for the options Go fails
// the test on.
std::string skipUnsupportedCompilerOptions(const core::CompilerOptions& options, std::string& error);

}  // namespace tspp::testutil::harnessutil

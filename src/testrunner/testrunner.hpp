#pragma once

// Port of tsc/internal/testrunner (test_case_parser.go and compiler_runner.go): reading tsgo's compiler and
// conformance tests and producing their error baselines. The type, symbol, emit and source map baselines are not
// ported.

#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "tsoptions/tsoptions.hpp"

namespace tspp::testrunner {

// test_case_parser.go

// A compiler setting and its value as written in the test file, keyed by the lowercase setting name.
using RawCompilerSettings = std::map<std::string, std::string>;

// All the necessary information to turn a multi file test into useful units for later compilation
struct TestUnit {
  std::string content;
  std::string name;
};

struct TestCaseContent {
  std::vector<TestUnit> testUnitData;
  tsoptions::ParsedCommandLinePtr tsConfig;
  std::optional<TestUnit> tsConfigFileUnitData;
  std::map<std::string, std::string> symlinks;
  // Go panics on content before the first @Filename directive; that is reported here.
  std::string error;
};

struct ParsedTestFiles {
  std::vector<TestUnit> units;
  std::map<std::string, std::string> symlinks;
  std::string currentDirectory;
  std::map<std::string, std::string> globalOptions;
  // Go panics on content before the first @Filename directive; that is reported here.
  std::string error;
};

// Go ParseTestFilesAndSymlinks with ParseTestFilesOptions{} (compiler tests, not fourslash).
ParsedTestFiles parseTestFilesAndSymlinks(std::string_view code, std::string_view fileName);
// Given a test file containing // @FileName directives, return an array of named units of code to be added to an
// existing compiler instance.
TestCaseContent makeUnitsFromTest(std::string_view code, std::string_view fileName);
RawCompilerSettings extractCompilerSettings(std::string_view content);

// compiler_runner.go

// The /.src directory tests compile in.
const tspath::RootedDirectoryPath& srcFolder();

enum class CompilerTestType : uint8_t { Conformance, Regression };

// Go CompilerTestType.String: the suite name, "conformance" or "compiler".
std::string_view suiteName(CompilerTestType testType);

// Go EnumerateTestFiles minus the skipped tests: the paths of the suite's test files.
std::vector<std::string> enumerateTestFiles(CompilerTestType testType);

// The outcome of one configuration of a test.
struct CompilerTestResult {
  // Go's subtest name: the test file's base name, then its configuration's name, e.g. "file.ts target=es5".
  std::string testName;
  // Why the harness skipped the test (Go t.Skip), or empty.
  std::string skipped;
  // Why the test failed, or empty when it passed.
  std::string failure;
};

// Go runTest with only the error baseline verified: runs every configuration of the test at filename and compares
// its error baseline with the reference baseline in the suite's folder.
std::vector<CompilerTestResult> runTest(CompilerTestType testType, const std::string& filename,
                                        const std::string& localRoot);

// options.gen.cpp: the compiler options whose values a test may vary by, lowercase.
const std::set<std::string, std::less<>>& compilerVaryBy();

}  // namespace tspp::testrunner

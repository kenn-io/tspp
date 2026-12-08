// Port of tsc/internal/testrunner/compiler_runner.go, verifying only the error baselines. The content mapper, JS,
// source map, type and symbol, module resolution, union ordering and parent pointer checks are not ported.

#include <algorithm>

#include "gostd/strings.hpp"
#include "testrunner/testrunner.hpp"
#include "testutil/harnessutil/harnessutil.hpp"
#include "testutil/tsbaseline/tsbaseline.hpp"
#include "vfs/osvfs/os.hpp"

namespace tspp::testrunner {

namespace {

constexpr std::string_view requireStr = "require(";

// referencesRegex `reference\spath`.
bool matchesReferencesRegex(std::string_view content) {
  for (size_t i = content.find("reference"); i != std::string_view::npos; i = content.find("reference", i + 1)) {
    std::string_view rest = content.substr(i + 9);
    if (rest.size() >= 5 &&
        (rest[0] == '\t' || rest[0] == '\n' || rest[0] == '\f' || rest[0] == '\r' || rest[0] == ' ') &&
        rest.substr(1).starts_with("path")) {
      return true;
    }
  }
  return false;
}

constexpr std::string_view skippedTests[] = {
    // Tests that depended on typescript.d.ts in built.
    "APILibCheck.ts",
    "APISample_Watch.ts",
    "APISample_WatchWithDefaults.ts",
    "APISample_WatchWithOwnWatchHost.ts",
    "APISample_compile.ts",
    "APISample_jsdoc.ts",
    "APISample_linter.ts",
    "APISample_parseConfig.ts",
    "APISample_transform.ts",
    "APISample_watcher.ts",

    // These tests contain options that have been completely removed, so fail to parse.
    "preserveUnusedImports.ts",
    "noCrashWithVerbatimModuleSyntaxAndImportsNotUsedAsValues.ts",
    "verbatimModuleSyntaxCompat.ts",
    "verbatimModuleSyntaxCompat2.ts",
    "verbatimModuleSyntaxCompat3.ts",
    "verbatimModuleSyntaxCompat4.ts",
    "preserveValueImports.ts",
    "preserveValueImports_importsNotUsedAsValues.ts",
    "preserveValueImports_errors.ts",
    "preserveValueImports_mixedImports.ts",
    "preserveValueImports_module.ts",
    "importsNotUsedAsValues_error.ts",
    "alwaysStrictNoImplicitUseStrict.ts",
    "nonPrimitiveIndexingWithForInSupressError.ts",
    "parameterInitializerBeforeDestructuringEmit.ts",
    "mappedTypeUnionConstraintInferences.ts",
    "lateBoundConstraintTypeChecksCorrectly.ts",
    "keyofDoesntContainSymbols.ts",
    "noStrictGenericChecks.ts",
    "noImplicitUseStrict_umd.ts",
    "noImplicitUseStrict_system.ts",
    "noImplicitUseStrict_es6.ts",
    "noImplicitUseStrict_commonjs.ts",
    "noImplicitAnyIndexingSuppressed.ts",
    "excessPropertyErrorsSuppressed.ts",
    "moduleNoneDynamicImport.ts",
    "moduleNoneErrors.ts",
    "noErrorUsingImportExportModuleAugmentationInDeclarationFile1.ts",
    "noErrorUsingImportExportModuleAugmentationInDeclarationFile2.ts",
    "noErrorUsingImportExportModuleAugmentationInDeclarationFile3.ts",
    "requireOfJsonFileWithModuleEmitNone.ts",
    "requireOfJsonFileWithModuleNodeResolutionEmitNone.ts",
};

// When a program checks its files on several checkers, these tests can see different results depending on which
// checker answers a query first. Go skips them unless the test program is single-threaded, which it is not by
// default.
constexpr std::pair<std::string_view, std::string_view> concurrentSkippedTests[] = {
    {"checkOrderCircularDefaults.ts", "Circular default results depend on which checker resolves the cycle first."},
    {"checkOrderSpreadCycle.ts", "Spread cycle results depend on which checker resolves the cycle first."},
    {"checkOrderStableInstantiationErrors.ts",
     "Instantiation limit errors depend on which checker instantiates first."},
};

// compilerTestVaryBy adds harness options that may vary to the compiler options that may vary.
const std::set<std::string, std::less<>>& compilerTestVaryBy() {
  static const std::set<std::string, std::less<>> set = [] {
    std::set<std::string, std::less<>> s = compilerVaryBy();
    s.insert("checkorder");
    return s;
  }();
  return set;
}

struct CompilerFileBasedTest {
  std::string filename;
  std::string content;
  std::vector<testutil::harnessutil::NamedTestConfiguration> configurations;
};

bool getCompilerFileBasedTest(const std::string& filename, CompilerFileBasedTest& test, std::string& error) {
  // The OS file system decodes the file as Go's does (a byte order mark is dropped).
  std::optional<std::string> content = vfs::osvfs::fs().readFile(tspath::rootedFilePathFromNormalized(filename));
  if (!content.has_value()) {
    error = "Could not read test file: " + filename;
    return false;
  }
  test.filename = filename;
  test.content = std::move(*content);
  RawCompilerSettings settings = extractCompilerSettings(test.content);
  test.configurations = testutil::harnessutil::getFileBasedTestConfigurations(settings, compilerTestVaryBy(), error);
  return error.empty();
}

testutil::harnessutil::TestFile createHarnessTestFile(const TestUnit& unit,
                                                      const tspath::RootedDirectoryPath& currentDirectory) {
  return testutil::harnessutil::TestFile{.unitName = tspath::toRootedFilePath(unit.name, currentDirectory).asString(),
                                         .content = unit.content};
}

struct CompilerTest {
  std::string configuredName;  // name with configuration description, e.g. `file`
  std::unique_ptr<testutil::harnessutil::CompilationResult> result;
  std::vector<testutil::harnessutil::TestFile> tsConfigFiles;
  // equivalent to the files that will be passed on the command line
  std::vector<testutil::harnessutil::TestFile> toBeCompiled;
  // equivalent to other files on the file system not directly passed to the compiler (ie things that are
  // referenced by other files)
  std::vector<testutil::harnessutil::TestFile> otherFiles;
};

CompilerTest newCompilerTest(const std::string& filename, TestCaseContent& testContent,
                             const testutil::harnessutil::NamedTestConfiguration* namedConfiguration) {
  CompilerTest test;
  std::string basename = tspath::getBaseFileName(filename);
  test.configuredName = basename;
  if (namedConfiguration != nullptr && !namedConfiguration->name.empty()) {
    std::string extname = tspath::getAnyExtensionFromPath(basename, {}, tspath::caseSensitive);
    std::string extensionlessBasename = basename.substr(0, basename.size() - extname.size());
    test.configuredName = extensionlessBasename + "(" + namedConfiguration->name + ")" + extname;
  }

  std::optional<testutil::harnessutil::TestConfiguration> harnessConfig;
  if (namedConfiguration != nullptr) {
    harnessConfig = namedConfiguration->config;
  }
  tspath::RootedDirectoryPath currentDirectory = srcFolder();
  if (harnessConfig.has_value()) {
    if (auto it = harnessConfig->find("currentdirectory"); it != harnessConfig->end() && !it->second.empty()) {
      currentDirectory = tspath::toRootedDirectoryPath(it->second, srcFolder());
    }
  }

  const std::vector<TestUnit>& units = testContent.testUnitData;
  tsoptions::ParsedCommandLinePtr tsConfig;
  if (testContent.tsConfig != nullptr) {
    tsConfig = testContent.tsConfig;
    test.tsConfigFiles.push_back(createHarnessTestFile(*testContent.tsConfigFileUnitData, currentDirectory));
    for (const TestUnit& unit : units) {
      if (std::ranges::find(tsConfig->fileNames(), tspath::toRootedFilePath(unit.name, currentDirectory)) !=
          tsConfig->fileNames().end()) {
        test.toBeCompiled.push_back(createHarnessTestFile(unit, currentDirectory));
      } else {
        test.otherFiles.push_back(createHarnessTestFile(unit, currentDirectory));
      }
    }
  } else {
    if (harnessConfig.has_value()) {
      if (auto it = harnessConfig->find("baseurl");
          it != harnessConfig->end() && !tspath::isRootedDiskPath(it->second)) {
        it->second = tspath::toRootedDirectoryPath(it->second, currentDirectory).asString();
      }
    }

    const TestUnit& lastUnit = units.back();
    // We need to assemble the list of input files for the compiler and other related files on the 'filesystem' (ie
    // in a multi-file test) If the last file in a test uses require or a triple slash reference we'll assume all
    // other files will be brought in via references, otherwise, assume all files are just meant to be in the same
    // compilation session without explicit references to one another.
    bool noImplicitReferences = false;
    if (harnessConfig.has_value()) {
      auto it = harnessConfig->find("noimplicitreferences");
      noImplicitReferences = it != harnessConfig->end() && !it->second.empty();
    }
    if (noImplicitReferences || lastUnit.content.find(requireStr) != std::string::npos ||
        matchesReferencesRegex(lastUnit.content)) {
      test.toBeCompiled.push_back(createHarnessTestFile(lastUnit, currentDirectory));
      for (size_t i = 0; i + 1 < units.size(); ++i) {
        test.otherFiles.push_back(createHarnessTestFile(units[i], currentDirectory));
      }
    } else {
      for (const TestUnit& unit : units) {
        test.toBeCompiled.push_back(createHarnessTestFile(unit, currentDirectory));
      }
    }
  }

  test.result = testutil::harnessutil::compileFiles(test.toBeCompiled, test.otherFiles,
                                                    harnessConfig.has_value() ? &*harnessConfig : nullptr, tsConfig,
                                                    currentDirectory, testContent.symlinks);
  return test;
}

std::string verifyDiagnostics(const CompilerTest& test, std::string_view suite, const std::string& localRoot) {
  std::vector<testutil::harnessutil::TestFile> files = test.tsConfigFiles;
  files.insert(files.end(), test.toBeCompiled.begin(), test.toBeCompiled.end());
  files.insert(files.end(), test.otherFiles.begin(), test.otherFiles.end());
  return testutil::tsbaseline::doErrorBaseline(
      test.configuredName, files, test.result->diagnostics, test.result->options->pretty == core::Tristate::True,
      testutil::baseline::Options{.subfolder = std::string(suite), .localRoot = localRoot});
}

CompilerTestResult runSingleConfigTest(std::string testName, std::string_view suite, const CompilerFileBasedTest& test,
                                       const testutil::harnessutil::NamedTestConfiguration* config,
                                       const std::string& localRoot) {
  CompilerTestResult result{.testName = std::move(testName)};
  std::string basename = tspath::getBaseFileName(test.filename);
  if (!testutil::harnessutil::testProgramIsSingleThreaded()) {
    for (const auto& [name, message] : concurrentSkippedTests) {
      if (basename == name) {
        result.skipped = "Skipping in concurrent mode: " + std::string(message);
        return result;
      }
    }
  }

  // tspp does not run content mappers, and stops when a config with --runExternalCode names one.
  if (config != nullptr) {
    if (auto it = config->config.find("runexternalcode");
        it != config->config.end() && gostd::strings::equalFold(it->second, "true")) {
      result.skipped = "tspp does not run content mappers (--runExternalCode)";
      return result;
    }
  }
  TestCaseContent payload = makeUnitsFromTest(test.content, test.filename);
  if (!payload.error.empty()) {
    result.failure = "Panic on compiler test " + test.filename + ": " + payload.error;
    return result;
  }
  CompilerTest compilerTest = newCompilerTest(test.filename, payload, config);
  if (!compilerTest.result->error.empty()) {
    result.failure = compilerTest.result->error;
    return result;
  }

  std::string error;
  result.skipped = testutil::harnessutil::skipUnsupportedCompilerOptions(*compilerTest.result->options, error);
  if (!error.empty()) {
    result.failure = std::move(error);
    result.skipped.clear();
    return result;
  }
  if (!result.skipped.empty()) {
    return result;
  }

  if (!compilerTest.result->unported.empty()) {
    result.failure = "UNPORTED:";
    for (size_t i = 0; i < compilerTest.result->unported.size(); ++i) {
      result.failure += (i == 0 ? " " : ", ");
      result.failure += compilerTest.result->unported[i];
    }
    return result;
  }

  result.failure = verifyDiagnostics(compilerTest, suite, localRoot);
  return result;
}

}  // namespace

const tspath::RootedDirectoryPath& srcFolder() {
  // Posix-style path to sources under test
  static const tspath::RootedDirectoryPath folder = tspath::rootedDirectoryPathFromNormalized("/.src");
  return folder;
}

std::string_view suiteName(CompilerTestType testType) {
  return testType == CompilerTestType::Regression ? "compiler" : "conformance";
}

std::vector<std::string> enumerateTestFiles(CompilerTestType testType) {
  std::vector<std::string> files =
      testutil::harnessutil::enumerateTestFiles("tests/cases/" + std::string(suiteName(testType)), true /*recursive*/);
  std::erase_if(files, [](const std::string& filename) {
    return std::ranges::find(skippedTests, tspath::getBaseFileName(filename)) != std::end(skippedTests);
  });
  return files;
}

std::vector<CompilerTestResult> runTest(CompilerTestType testType, const std::string& filename,
                                        const std::string& localRoot) {
  std::string_view suite = suiteName(testType);
  std::string basename = tspath::getBaseFileName(filename);
  CompilerFileBasedTest test;
  std::string error;
  if (!getCompilerFileBasedTest(filename, test, error)) {
    return {CompilerTestResult{.testName = basename, .failure = error}};
  }
  std::vector<CompilerTestResult> results;
  if (!test.configurations.empty()) {
    for (const testutil::harnessutil::NamedTestConfiguration& config : test.configurations) {
      std::string testName = basename;
      if (!config.name.empty()) {
        testName += " " + config.name;
      }
      results.push_back(runSingleConfigTest(std::move(testName), suite, test, &config, localRoot));
    }
  } else {
    results.push_back(runSingleConfigTest(basename, suite, test, nullptr, localRoot));
  }
  return results;
}

}  // namespace tspp::testrunner

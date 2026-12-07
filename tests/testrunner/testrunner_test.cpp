#include <gtest/gtest.h>

#include "testrunner/testrunner.hpp"
#include "testutil/harnessutil/harnessutil.hpp"
#include "testutil/tsbaseline/tsbaseline.hpp"

namespace tspp::testrunner {
namespace {

// Port of TestMakeUnitsFromTest (test_case_parser_test.go).
TEST(TestRunner, MakeUnitsFromTest) {
  std::string code = R"(// @strict: true
// @noEmit: true
// @filename: firstFile.ts
function foo() { return "a"; }
// normal comment
// @filename: secondFile.ts
// some other comment
function bar() { return "b"; })";
  TestCaseContent content = makeUnitsFromTest(code, "simpleTest.ts");
  ASSERT_EQ(content.testUnitData.size(), 2U);
  EXPECT_EQ(content.testUnitData[0].name, "firstFile.ts");
  EXPECT_EQ(content.testUnitData[0].content, "function foo() { return \"a\"; }\n// normal comment");
  EXPECT_EQ(content.testUnitData[1].name, "secondFile.ts");
  EXPECT_EQ(content.testUnitData[1].content, "// some other comment\nfunction bar() { return \"b\"; }");
  EXPECT_EQ(content.tsConfig, nullptr);
  EXPECT_FALSE(content.tsConfigFileUnitData.has_value());
  EXPECT_TRUE(content.symlinks.empty());
  EXPECT_TRUE(content.error.empty());
}

TEST(TestRunner, ContentBeforeTheFirstFilenameIsAnError) {
  TestCaseContent content = makeUnitsFromTest("let x;\n// @filename: a.ts\nlet y;", "test.ts");
  EXPECT_EQ(content.error, "Non-comment test content appears before the first '// @Filename' directive");
}

TEST(TestRunner, SymlinksAndTsconfig) {
  std::string code = R"(// @link: /packages/a -> /node_modules/a
// @filename: /packages/a/index.ts
// @symlink: /node_modules/b/index.ts, /node_modules/c/index.ts
export const a = 1;
// @filename: /tsconfig.json
{ "compilerOptions": { "strict": true }, "files": ["/packages/a/index.ts"] })";
  TestCaseContent content = makeUnitsFromTest(code, "test.ts");
  EXPECT_EQ(content.symlinks,
            (std::map<std::string, std::string>{{"/node_modules/a", "/packages/a"},
                                                {"/node_modules/b/index.ts", "/packages/a/index.ts"},
                                                {"/node_modules/c/index.ts", "/packages/a/index.ts"}}));
  ASSERT_NE(content.tsConfig, nullptr);
  EXPECT_EQ(content.tsConfigFileUnitData->name, "/tsconfig.json");
  ASSERT_EQ(content.testUnitData.size(), 1U);
  ASSERT_EQ(content.tsConfig->fileNames().size(), 1U);
  EXPECT_EQ(content.tsConfig->fileNames()[0].asString(), "/packages/a/index.ts");
}

TEST(TestRunner, ExtractCompilerSettingsDropsATrailingSemicolon) {
  RawCompilerSettings settings = extractCompilerSettings("// @Target: es2015;\n//@strict:true\n  // @noLib: true\n");
  EXPECT_EQ(settings, (RawCompilerSettings{{"target", "es2015"}, {"strict", "true"}}));
}

// Go matches optionRegex over the whole content, where \s crosses line ends.
TEST(TestRunner, ExtractCompilerSettingsMatchesAcrossLines) {
  EXPECT_EQ(extractCompilerSettings("// @target:\n// @strict: true\n"),
            (RawCompilerSettings{{"target", "// @strict: true"}}));
  EXPECT_EQ(extractCompilerSettings("//\n@strict: true\n"), (RawCompilerSettings{{"strict", "true"}}));
}

// Go's linkRegex lets the spaces before "->" include a bare '\r'.
TEST(TestRunner, LinkDirectivesWithCarriageReturns) {
  EXPECT_EQ(parseTestFilesAndSymlinks("// @link: /a\r-> /b\nlet x;", "test.ts").symlinks,
            (std::map<std::string, std::string>{{"/b", "/a"}}));
  EXPECT_EQ(parseTestFilesAndSymlinks("// @link: /a -> /b\r-> /c\nlet x;", "test.ts").symlinks,
            (std::map<std::string, std::string>{{"/c", "/a -> /b"}}));
}

}  // namespace
}  // namespace tspp::testrunner

namespace tspp::testutil::harnessutil {
namespace {

std::vector<std::string> names(const std::vector<NamedTestConfiguration>& configurations) {
  std::vector<std::string> result;
  for (const NamedTestConfiguration& configuration : configurations) {
    result.push_back(configuration.name);
  }
  std::ranges::sort(result);
  return result;
}

TEST(HarnessUtil, ConfigurationsVaryByEachValue) {
  std::string error;
  auto configurations = getFileBasedTestConfigurations(
      {{"target", "esnext, es2015"}, {"strict", "*"}, {"nolib", "true"}}, testrunner::compilerVaryBy(), error);
  EXPECT_EQ(error, "");
  EXPECT_EQ(names(configurations),
            (std::vector<std::string>{"strict=false,target=es2015", "strict=false,target=esnext",
                                      "strict=true,target=es2015", "strict=true,target=esnext"}));
  for (const NamedTestConfiguration& configuration : configurations) {
    EXPECT_EQ(configuration.config.at("nolib"), "true");
  }
}

TEST(HarnessUtil, ConfigurationsDedupeAndExclude) {
  std::string error;
  // es6 and es2015 are the same target; the first spelling names the configuration.
  auto configurations = getFileBasedTestConfigurations({{"target", "es6, ES2015"}, {"strict", "*, -true"}},
                                                       testrunner::compilerVaryBy(), error);
  EXPECT_EQ(error, "");
  ASSERT_EQ(configurations.size(), 1U);
  EXPECT_EQ(configurations[0].name, "");
  EXPECT_EQ(configurations[0].config, (TestConfiguration{{"strict", "false"}, {"target", "es6"}}));
}

TEST(HarnessUtil, ConfigurationErrors) {
  std::string error;
  getFileBasedTestConfigurations({{"target", "es2015, es9999"}}, testrunner::compilerVaryBy(), error);
  EXPECT_EQ(error, "Unknown value 'es9999' for option 'target'");
  error.clear();
  getFileBasedTestConfigurations({{"strict", "*, -true, -false"}}, testrunner::compilerVaryBy(), error);
  EXPECT_EQ(error, "Variations in test option '@strict' resulted in an empty set.");
  error.clear();
  getFileBasedTestConfigurations({{"target", "es2015, es2016, es2017"},
                                  {"module", "commonjs, esnext, es2015"},
                                  {"jsx", "preserve, react, react-jsx"}},
                                 testrunner::compilerVaryBy(), error);
  EXPECT_EQ(error, "Provided test options exceeded the maximum number of variations");
}

// An empty typeRoots directive is an empty list, which turns off the automatic @types lookup.
TEST(HarnessUtil, EmptyTypeRootsIsAnEmptyList) {
  core::CompilerOptions options;
  HarnessOptions harness{.currentDirectory = tspath::rootedDirectoryPathFromNormalized("/.src")};
  std::string error;
  ASSERT_TRUE(setOptionsFromTestConfig({{"typeroots", ","}}, options, harness, harness.currentDirectory, false, error))
      << error;
  EXPECT_FALSE(options.typeRoots.isNil());
  EXPECT_TRUE(options.typeRoots.empty());
}

TEST(HarnessUtil, SetOptionsFromTestConfig) {
  core::CompilerOptions options;
  HarnessOptions harness{.currentDirectory = tspath::rootedDirectoryPathFromNormalized("/.src")};
  std::string error;
  ASSERT_TRUE(setOptionsFromTestConfig({{"outdir", "out"},
                                        {"maxnodemodulejsdepth", "2"},
                                        {"usecasesensitivefilenames", "false"},
                                        {"filename", "a.ts"},
                                        {"typescriptversion", "5.0"}},
                                       options, harness, harness.currentDirectory, false, error))
      << error;
  EXPECT_EQ(options.outDir.asString(), "/.src/out");
  EXPECT_EQ(options.maxNodeModuleJsDepth, 2);
  EXPECT_FALSE(harness.caseSensitivity.isCaseSensitive());
  EXPECT_EQ(harness.fileName, "a.ts");

  EXPECT_FALSE(setOptionsFromTestConfig({{"bogus", "1"}}, options, harness, harness.currentDirectory, false, error));
  EXPECT_EQ(error, "Unknown compiler option 'bogus'.");
  EXPECT_FALSE(setOptionsFromTestConfig({{"strict", "yes"}}, options, harness, harness.currentDirectory, false, error));
  EXPECT_EQ(error, "Value for option 'strict' must be a boolean, got: yes");
}

}  // namespace
}  // namespace tspp::testutil::harnessutil

namespace tspp::testutil::tsbaseline {
namespace {

TEST(TsBaseline, RemoveTestPathPrefixes) {
  EXPECT_EQ(removeTestPathPrefixes("/.src/a.ts and bundled:///libs/lib.d.ts and file:///./src/b.ts", false),
            "a.ts and lib.d.ts and file:///b.ts");
  EXPECT_EQ(removeTestPathPrefixes("/.src/a.ts", true), "/a.ts");
}

// Shaped after compiler/missingCloseBraceInObjectLiteral.ts: an error at the end of the file with a related
// location, plus an error in a file named like a default library, whose location is masked in the summary lines.
TEST(TsBaseline, ErrorBaselineOfACompilation) {
  std::vector<harnessutil::TestFile> files = {{"/.src/a.ts", "var foo = {\n    a: 'a',\n    c: 'c'\n"},
                                              {"/.src/lib.extra.d.ts", "declare var x: ;"}};
  auto result =
      harnessutil::compileFiles(files, {}, nullptr, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  std::string failures;
  std::string text = getErrorBaseline(files, result->diagnostics, false, failures);
  EXPECT_EQ(failures, "");
  EXPECT_EQ(text,
            "a.ts(4,1): error TS1005: '}' expected.\r\n"
            "lib.extra.d.ts(--,--): error TS1110: Type expected.\r\n"
            "\r\n"
            "\r\n"
            "==== a.ts (1 errors) ====\r\n"
            "    var foo = {\r\n"
            "        a: 'a',\r\n"
            "        c: 'c'\r\n"
            "    \r\n"
            "    \r\n"
            "!!! error TS1005: '}' expected.\r\n"
            "!!! related TS1007 a.ts:1:11: The parser expected to find a '}' to match the '{' token here.\r\n"
            "==== lib.extra.d.ts (1 errors) ====\r\n"
            "    declare var x: ;\r\n"
            "                   ~\r\n"
            "!!! error TS1110: Type expected.");
}

}  // namespace
}  // namespace tspp::testutil::tsbaseline

namespace tspp::testutil::harnessutil {
namespace {

std::vector<std::string> messages(const CompilationResult& result) {
  std::vector<std::string> out;
  for (const ast::DiagnosticPtr& d : result.diagnostics) {
    out.push_back(std::to_string(d->code()) + "@" + std::to_string(d->pos()));
  }
  return out;
}

// Bind diagnostics reach the test's diagnostics through the semantic path, which drops those a comment directive
// suppresses and reports @ts-expect-error directives nothing used.
TEST(HarnessUtil, SemanticDiagnosticsHonorCommentDirectives) {
  std::string text =
      "export {};\n"
      "declare var x: any;\n"
      "delete x;\n"  // TS1102 and TS2703 at 38
      "// @ts-ignore\n"
      "delete x;\n"  // suppressed
      "// @ts-expect-error\n"
      "\n"
      "delete x;\n"            // suppressed through a blank line
      "// @ts-expect-error\n"  // unused: TS2578 at 96
      "x;\n";
  auto result = compileFiles({{"/.src/a.ts", text}}, {}, nullptr, nullptr,
                             tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(messages(*result), (std::vector<std::string>{"1102@38", "2703@38", "2578@96"}));
}

// A plain JS file reports only the bind errors on tsgo's list for plain JS: the strict mode error, not the duplicate
// declarations that a TypeScript file reports.
TEST(HarnessUtil, PlainJSKeepsOnlyItsErrors) {
  std::string text = "\"use strict\";\nvar eval = 1;\nclass A {}\nclass A {}\n";
  TestConfiguration config = {{"allowjs", "true"}, {"noemit", "true"}};
  auto js = compileFiles({{"/.src/a.js", text}}, {}, &config, nullptr,
                         tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(js->error, "");
  EXPECT_EQ(messages(*js), (std::vector<std::string>{"1100@18"}));
  auto ts = compileFiles({{"/.src/a.ts", text}}, {}, nullptr, nullptr,
                         tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  // With the checker active, global merging also catches `var eval` conflicting with lib.es5.d.ts's `eval` (TS2300@18).
  EXPECT_EQ(messages(*ts), (std::vector<std::string>{"1100@18", "2300@18", "2300@34", "2300@45"}));
}

}  // namespace
}  // namespace tspp::testutil::harnessutil

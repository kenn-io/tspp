#include "ls/languageservice.hpp"

#include <gtest/gtest.h>

#include <string>
#include <string_view>
#include <vector>

#include "compiler/compiler.hpp"
#include "testutil/harnessutil/harnessutil.hpp"

namespace tspp::ls {
namespace {

using testutil::harnessutil::compileFiles;
using testutil::harnessutil::TestConfiguration;

// Compiles one file and returns its program, keeping the compilation alive.
struct Compiled {
  std::unique_ptr<testutil::harnessutil::CompilationResult> result;
  ast::SourceFile* file = nullptr;
};

Compiled compile(std::string_view text) {
  TestConfiguration config{{"strict", "true"}, {"target", "es2022"}};
  Compiled compiled;
  compiled.result = compileFiles({{"/.src/a.ts", std::string(text)}}, {}, &config, nullptr,
                                 tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  EXPECT_EQ(compiled.result->error, "");
  compiled.file = compiled.result->program->getSourceFileByPath(tspath::PathKey("/.src/a.ts"));
  EXPECT_NE(compiled.file, nullptr);
  return compiled;
}

int32_t positionOf(ast::SourceFile* file, std::string_view marker) {
  size_t pos = file->text.find(marker);
  EXPECT_NE(pos, std::string_view::npos) << marker;
  return static_cast<int32_t>(pos);
}

LanguageService service(Compiled& compiled) {
  lsutil::UserPreferences preferences;
  preferences.inlayHintsPreferences.includeInlayParameterNameHints = lsutil::IncludeInlayParameterNameHints::All;
  preferences.inlayHintsPreferences.includeInlayVariableTypeHints = core::Tristate::True;
  preferences.inlayHintsPreferences.includeInlayFunctionLikeReturnTypeHints = core::Tristate::True;
  return LanguageService(compiled.result->program.get(), preferences);
}

TEST(LanguageService, HoverShowsTheDeclarationAndItsDocumentation) {
  Compiled compiled =
      compile("/** Adds one. */\nfunction inc(x: number): number { return x + 1; }\nconst y = inc(1);\n");
  LanguageService lang = service(compiled);
  std::optional<Hover> atDeclaration = lang.provideHover(compiled.file, positionOf(compiled.file, "inc("));
  ASSERT_TRUE(atDeclaration.has_value());
  EXPECT_EQ(atDeclaration->contents, "function inc(x: number): numberAdds one.");
  std::optional<Hover> atVariable = lang.provideHover(compiled.file, positionOf(compiled.file, "y ="));
  ASSERT_TRUE(atVariable.has_value());
  EXPECT_EQ(atVariable->contents, "const y: number");
}

TEST(LanguageService, SignatureHelpMarksTheArgumentBeingEdited) {
  Compiled compiled = compile("declare function f(a: number, b: string): void;\nf(1, \"x\");\n");
  LanguageService lang = service(compiled);
  std::optional<SignatureHelp> help = lang.provideSignatureHelp(compiled.file, positionOf(compiled.file, "\"x\""));
  ASSERT_TRUE(help.has_value());
  ASSERT_EQ(help->signatures.size(), 1U);
  EXPECT_EQ(help->signatures[0].label, "f(a: number, b: string): void");
  ASSERT_EQ(help->signatures[0].parameters.size(), 2U);
  EXPECT_EQ(help->signatures[0].parameters[1].label, "b: string");
  EXPECT_EQ(help->activeParameter, std::optional<uint32_t>(1));
  EXPECT_FALSE(lang.provideSignatureHelp(compiled.file, 0).has_value());
}

TEST(LanguageService, InlayHintsNameParametersAndInferredTypes) {
  Compiled compiled = compile("function g(count: number) { return [count]; }\nconst v = g(5);\n");
  LanguageService lang = service(compiled);
  std::vector<InlayHint> hints = lang.provideInlayHint(compiled.file);
  std::vector<std::pair<std::string, int32_t>> labels;
  for (const InlayHint& hint : hints) {
    labels.emplace_back(hint.label, hint.position);
  }
  int32_t afterParameters = positionOf(compiled.file, ") {") + 1;
  int32_t afterV = positionOf(compiled.file, "v =") + 1;
  int32_t atArgument = positionOf(compiled.file, "5)");
  EXPECT_EQ(labels, (std::vector<std::pair<std::string, int32_t>>{
                        {": number[]", afterParameters}, {": number[]", afterV}, {"count:", atArgument}}));
}

}  // namespace
}  // namespace tspp::ls

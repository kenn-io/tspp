#include "checker/checker.hpp"

#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "ast/ast.hpp"
#include "checker/links.hpp"
#include "core/arena.hpp"
#include "core/linkstore.hpp"
#include "testutil/harnessutil/harnessutil.hpp"

namespace tspp::checker {
namespace {

using testutil::harnessutil::CompilationResult;
using testutil::harnessutil::compileFiles;
using testutil::harnessutil::TestConfiguration;

std::vector<std::string> formatDiagnostics(const CompilationResult& result) {
  std::vector<std::string> out;
  for (const ast::DiagnosticPtr& d : result.diagnostics) {
    std::string prefix = d->file() == nullptr ? "<global>" : d->file()->fileName().asString();
    out.push_back(prefix + ":" + std::to_string(d->code()) + ":" + d->toString());
  }
  return out;
}

TEST(LinkStore, TrivialAndNonTrivialLinksPreserveIdentityAndCleanup) {
  core::Arena arena;
  struct TrivialLink {
    int32_t value = 0;
  };
  struct OwningLink {
    std::string label;
    std::vector<int32_t> items;
  };

  core::LinkStore<uint64_t, TrivialLink> trivialStore(arena);
  EXPECT_EQ(trivialStore.tryGet(42), nullptr);
  EXPECT_FALSE(trivialStore.has(42));
  TrivialLink* first = trivialStore.get(42);
  first->value = 7;
  EXPECT_TRUE(trivialStore.has(42));
  EXPECT_EQ(trivialStore.tryGet(42), first);
  EXPECT_EQ(trivialStore.get(42)->value, 7);

  // Pointer stability across many inserts into an owning (non-trivially-destructible) LinkStore.
  core::LinkStore<uint64_t, OwningLink> owningStore(arena);
  OwningLink* pinned = owningStore.get(1);
  pinned->label = "stable";
  pinned->items = {1, 2, 3};
  for (uint64_t k = 2; k < 200; ++k) {
    owningStore.get(k)->label = "entry-" + std::to_string(k);
  }
  EXPECT_EQ(owningStore.tryGet(1), pinned);
  EXPECT_EQ(pinned->label, "stable");
  EXPECT_EQ(pinned->items.size(), 3U);
}

TEST(PagedLinkStore, HandlesSparseHighKeysAcrossRadixLevels) {
  core::Arena arena;
  struct Slot {
    uint64_t tag = 0;
  };
  core::PagedLinkStore<Slot> pages(arena);
  EXPECT_EQ(pages.tryGet(0), nullptr);
  EXPECT_EQ(pages.tryGet(10'000'000), nullptr);

  Slot* low = pages.get(0);
  Slot* mid = pages.get(257);
  Slot* high = pages.get(10'000'000);
  low->tag = 11;
  mid->tag = 22;
  high->tag = 33;

  EXPECT_EQ(pages.tryGet(0), low);
  EXPECT_EQ(pages.tryGet(257), mid);
  EXPECT_EQ(pages.tryGet(10'000'000), high);
  EXPECT_EQ(pages.tryGet(1), nullptr);
  EXPECT_EQ(pages.tryGet(10'000'001), nullptr);
  EXPECT_EQ(pages.tryGet(core::PagedLinkStore<Slot>::maxEntries), nullptr);
}

TEST(NodeIdGenerator, AssignsContiguousBlocksAndPreservesExistingIds) {
  core::Arena arena;
  ast::NodeIdGenerator gen;

  // Pre-assigned id via global getNodeId is preserved.
  ast::Node* preAssigned = arena.make<ast::Node>();
  uint64_t existingId = ast::getNodeId(preAssigned);
  EXPECT_GT(existingId, 0U);
  EXPECT_LT(existingId, ast::blockIdOffset);
  EXPECT_EQ(gen.getNodeId(preAssigned), existingId);

  // Cross a 256-node block boundary and verify all ids are unique and within the block range.
  std::vector<uint64_t> ids;
  constexpr size_t count = ast::blockIdSize + 10;
  ids.reserve(count);
  for (size_t i = 0; i < count; ++i) {
    ast::Node* n = arena.make<ast::Node>();
    uint64_t id = gen.getNodeId(n);
    EXPECT_GE(id, ast::blockIdOffset);
    EXPECT_EQ(gen.getNodeId(n), id);
    ids.push_back(id);
  }
  std::ranges::sort(ids);
  EXPECT_EQ(std::ranges::unique(ids).begin(), ids.end());
}

TEST(Checker, ReportsGlobalThisAndUndefinedRedeclaration) {
  auto result = compileFiles({{"/.src/g.ts", "var globalThis = 1;\nvar undefined = 2;\n"}}, {}, nullptr, nullptr,
                             tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(formatDiagnostics(*result),
            (std::vector<std::string>{
                "/.src/g.ts:2397:Declaration name conflicts with built-in global identifier 'globalThis'.",
                "/.src/g.ts:2397:Declaration name conflicts with built-in global identifier 'undefined'.",
            }));
}

TEST(Checker, ReportsCrossFileBlockScopedRedeclarationWithRelatedInfo) {
  auto result = compileFiles({{"/.src/a.ts", "let x = 1;\n"}, {"/.src/b.ts", "let x = 2;\n"}}, {}, nullptr, nullptr,
                             tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_EQ(formatDiagnostics(*result), (std::vector<std::string>{
                                            "/.src/a.ts:2451:Cannot redeclare block-scoped variable 'x'.",
                                            "/.src/b.ts:2451:Cannot redeclare block-scoped variable 'x'.",
                                        }));
  ASSERT_EQ(result->diagnostics.size(), 2U);
  EXPECT_EQ(result->diagnostics[0]->relatedInformation().size(), 1U);
  EXPECT_EQ(result->diagnostics[1]->relatedInformation().size(), 1U);
}

TEST(Checker, ReportsMissingGlobalTypesUnderNoLib) {
  TestConfiguration strictCfg = {{"nolib", "true"}, {"strict", "true"}};
  auto strictResult = compileFiles({{"/.src/empty.ts", ";\n"}}, {}, &strictCfg, nullptr,
                                   tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(strictResult->error, "");
  EXPECT_TRUE(strictResult->unported.empty());
  EXPECT_EQ(formatDiagnostics(*strictResult), (std::vector<std::string>{
                                                  "<global>:2318:Cannot find global type 'Array'.",
                                                  "<global>:2318:Cannot find global type 'Boolean'.",
                                                  "<global>:2318:Cannot find global type 'CallableFunction'.",
                                                  "<global>:2318:Cannot find global type 'Function'.",
                                                  "<global>:2318:Cannot find global type 'IArguments'.",
                                                  "<global>:2318:Cannot find global type 'NewableFunction'.",
                                                  "<global>:2318:Cannot find global type 'Number'.",
                                                  "<global>:2318:Cannot find global type 'Object'.",
                                                  "<global>:2318:Cannot find global type 'RegExp'.",
                                                  "<global>:2318:Cannot find global type 'String'.",
                                              }));

  TestConfiguration nonStrictCfg = {{"nolib", "true"}, {"strict", "false"}};
  auto nonStrictResult = compileFiles({{"/.src/empty.ts", ";\n"}}, {}, &nonStrictCfg, nullptr,
                                      tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(nonStrictResult->error, "");
  EXPECT_TRUE(nonStrictResult->unported.empty());
  EXPECT_EQ(formatDiagnostics(*nonStrictResult), (std::vector<std::string>{
                                                     "<global>:2318:Cannot find global type 'Array'.",
                                                     "<global>:2318:Cannot find global type 'Boolean'.",
                                                     "<global>:2318:Cannot find global type 'Function'.",
                                                     "<global>:2318:Cannot find global type 'IArguments'.",
                                                     "<global>:2318:Cannot find global type 'Number'.",
                                                     "<global>:2318:Cannot find global type 'Object'.",
                                                     "<global>:2318:Cannot find global type 'RegExp'.",
                                                     "<global>:2318:Cannot find global type 'String'.",
                                                 }));
}

TEST(Checker, ReportsAmbientStatementGrammarErrorAndRecordsUnportedStatements) {
  auto amb = compileFiles({{"/.src/amb.d.ts", "debugger;\n"}}, {}, nullptr, nullptr,
                          tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(amb->error, "");
  EXPECT_TRUE(amb->unported.empty());
  EXPECT_EQ(formatDiagnostics(*amb),
            (std::vector<std::string>{"/.src/amb.d.ts:1036:Statements are not allowed in ambient contexts."}));

  // A file containing an unported statement records it so the conformance runner never treats it as passing.
  auto unported = compileFiles({{"/.src/v.ts", "class C {}\n"}}, {}, nullptr, nullptr,
                               tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(unported->error, "");
  EXPECT_EQ(unported->unported, (std::vector<std::string>{"checkClassDeclaration"}));
}

TEST(Checker, ResolvesNamesWithSpellingSuggestionsLibHintsAndBlockScopeTDZ) {
  auto result = compileFiles({{"/.src/names.ts",
                               "const counter = 1;\n"
                               "const typo = countre;\n"
                               "const missing = completelyUnknownName;\n"
                               "const before = later;\n"
                               "const later = 1;\n"
                               "const val = 1;\n"
                               "let badType: val;\n"}},
                             {}, nullptr, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_TRUE(result->unported.empty());
  EXPECT_EQ(formatDiagnostics(*result),
            (std::vector<std::string>{
                "/.src/names.ts:2552:Cannot find name 'countre'. Did you mean 'counter'?",
                "/.src/names.ts:2304:Cannot find name 'completelyUnknownName'.",
                "/.src/names.ts:2448:Block-scoped variable 'later' used before its declaration.",
                "/.src/names.ts:2454:Variable 'later' is used before being assigned.",
                "/.src/names.ts:2749:'val' refers to a value, but is being used as a type here. Did you mean 'typeof "
                "val'?",
            }));
  ASSERT_EQ(result->diagnostics.size(), 5U);
  EXPECT_EQ(result->diagnostics[0]->relatedInformation().size(), 1U);
  EXPECT_EQ(result->diagnostics[2]->relatedInformation().size(), 1U);

  // Missing ES2015 global suggests updating --lib when lib is ES5.
  TestConfiguration es5LibCfg = {{"lib", "es5"}};
  auto libHint = compileFiles({{"/.src/lib.ts", "const m = Map;\n"}}, {}, &es5LibCfg, nullptr,
                              tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(libHint->error, "");
  EXPECT_TRUE(libHint->unported.empty());
  EXPECT_EQ(formatDiagnostics(*libHint),
            (std::vector<std::string>{
                "/.src/lib.ts:2583:Cannot find name 'Map'. Do you need to change your target library? Try changing "
                "the 'lib' compiler option to 'es2015' or later.",
            }));
}

TEST(Checker, ChecksVariableDeclarationsModifiersAndRedeclaration) {
  auto result = compileFiles({{"/.src/vars.ts",
                               "const uninit;\n"
                               "declare const amb: number = 1;\n"
                               "let n: number = \"bad\";\n"
                               "var r: number = 1;\n"
                               "var r: string = \"a\";\n"
                               "const c = 1;\n"
                               "c = 2;\n"}},
                             {}, nullptr, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_TRUE(result->unported.empty());
  EXPECT_EQ(formatDiagnostics(*result),
            (std::vector<std::string>{
                "/.src/vars.ts:1155:'const' declarations must be initialized.",
                "/.src/vars.ts:7005:Variable 'uninit' implicitly has an 'any' type.",
                "/.src/vars.ts:1039:Initializers are not allowed in ambient contexts.",
                "/.src/vars.ts:2322:Type 'string' is not assignable to type 'number'.",
                "/.src/vars.ts:2403:Subsequent variable declarations must have the same type.  Variable 'r' must be "
                "of type 'number', but here has type 'string'.",
                "/.src/vars.ts:2588:Cannot assign to 'c' because it is a constant.",
            }));
  ASSERT_EQ(result->diagnostics.size(), 6U);
  EXPECT_EQ(result->diagnostics[4]->relatedInformation().size(), 1U);
}

TEST(Checker, ChecksDefiniteAssignmentImplicitAnyAndUnionNarrowing) {
  TestConfiguration strictCfg = {{"strict", "true"}};
  auto result = compileFiles({{"/.src/flow.ts",
                               "let uninit: number;\n"
                               "let readUninit = uninit + 1;\n"
                               "let init: number;\n"
                               "init = 1;\n"
                               "let readInit = init + 1;\n"
                               "let evolving;\n"
                               "evolving = 123;\n"
                               "let badEvolving: string = evolving;\n"
                               "let narrow: string | number;\n"
                               "narrow = 42;\n"
                               "let asNum: number = narrow;\n"}},
                             {}, &strictCfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_TRUE(result->unported.empty());
  EXPECT_EQ(formatDiagnostics(*result), (std::vector<std::string>{
                                            "/.src/flow.ts:2454:Variable 'uninit' is used before being assigned.",
                                            "/.src/flow.ts:2322:Type 'number' is not assignable to type 'string'.",
                                        }));
}

TEST(Checker, ChecksOperatorsLiteralsAndUnionErrorMessages) {
  TestConfiguration strictCfg = {{"strict", "true"}};
  auto result = compileFiles({{"/.src/ops.ts",
                               "declare let u: \"a\" | \"b\" | number;\n"
                               "let plusUnion = u + 100;\n"
                               "let litTypo: \"hello\" | \"world\" = \"helo\";\n"
                               "let num: number = 1;\n"
                               "let badEq = num === \"a\";\n"
                               "let str: string = \"a\";\n"
                               "let badSub = str - 1;\n"
                               "let bitBool = true & false;\n"
                               "let v: void = undefined;\n"
                               "let badVoid = !v;\n"
                               "let nanCmp = num === NaN;\n"
                               "let escaped: \"a\\\"b\\nc\" = \"x\";\n"}},
                             {}, &strictCfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(result->error, "");
  EXPECT_TRUE(result->unported.empty());
  EXPECT_EQ(formatDiagnostics(*result),
            (std::vector<std::string>{
                "/.src/ops.ts:2365:Operator '+' cannot be applied to types 'string | number' and 'number'.",
                "/.src/ops.ts:2820:Type '\"helo\"' is not assignable to type '\"hello\" | \"world\"'. Did you mean "
                "'\"hello\"'?",
                "/.src/ops.ts:2367:This comparison appears to be unintentional because the types 'number' and "
                "'string' have no overlap.",
                "/.src/ops.ts:2362:The left-hand side of an arithmetic operation must be of type 'any', 'number', "
                "'bigint' or an enum type.",
                "/.src/ops.ts:2447:The '&' operator is not allowed for boolean types. Consider using '&&' instead.",
                "/.src/ops.ts:1345:An expression of type 'void' cannot be tested for truthiness.",
                "/.src/ops.ts:2845:This condition will always return 'false'.",
                "/.src/ops.ts:2322:Type '\"x\"' is not assignable to type '\"a\\\"b\\nc\"'.",
            }));
  ASSERT_EQ(result->diagnostics.size(), 8U);
  ASSERT_EQ(result->diagnostics[6]->relatedInformation().size(), 1U);
  EXPECT_EQ(result->diagnostics[6]->relatedInformation()[0]->toString(), "Did you mean 'Number.isNaN(num)'?");
}

TEST(Checker, ReportsBinderUnreachableCodeAndNarrowsLogicalAndFalsyTypes) {
  TestConfiguration unreachableCfg = {{"allowunreachablecode", "false"}};
  auto unreachable = compileFiles({{"/.src/unreach.ts", "throw 0;\nconst x = 1;\nconst y = 2;\n"}}, {}, &unreachableCfg,
                                  nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(unreachable->error, "");
  EXPECT_EQ(formatDiagnostics(*unreachable),
            (std::vector<std::string>{"/.src/unreach.ts:7027:Unreachable code detected."}));

  TestConfiguration strictCfg = {{"strict", "true"}};
  auto logicalAnd = compileFiles({{"/.src/and.ts",
                                   "declare let n: number;\n"
                                   "declare let s: string;\n"
                                   "declare let b: bigint;\n"
                                   "let x: 0 | \"\" = n && \"\";\n"
                                   "let y: \"\" | number = s && 1;\n"
                                   "let z: 0n | boolean = b && true;\n"
                                   "let badBigInt: 1n | true = b && true;\n"}},
                                 {}, &strictCfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(logicalAnd->error, "");
  EXPECT_TRUE(logicalAnd->unported.empty());
  EXPECT_EQ(formatDiagnostics(*logicalAnd),
            (std::vector<std::string>{"/.src/and.ts:2322:Type '0n | true' is not assignable to type '1n | true'."}));

  auto nonNullUnknown = compileFiles({{"/.src/nn.ts",
                                       "declare let x: unknown;\n"
                                       "let y: object = x!;\n"
                                       "let z: string = x!;\n"}},
                                     {}, &strictCfg, nullptr, tspath::rootedDirectoryPathFromNormalized("/.src"), {});
  ASSERT_EQ(nonNullUnknown->error, "");
  EXPECT_TRUE(nonNullUnknown->unported.empty());
  EXPECT_EQ(formatDiagnostics(*nonNullUnknown),
            (std::vector<std::string>{"/.src/nn.ts:2322:Type '{}' is not assignable to type 'string'."}));
}

}  // namespace
}  // namespace tspp::checker

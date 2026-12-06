#include <gtest/gtest.h>

#include <memory>
#include <string_view>

#include "ast/ast.hpp"
#include "binder/binder.hpp"
#include "diagnostics/messages.gen.hpp"
#include "parser/parser.hpp"

namespace tspp::binder {
namespace {

std::unique_ptr<ast::SourceFile> parseAndBind(std::string_view text) {
  ast::SourceFileParseOptions opts;
  opts.fileName = tspath::RootedFilePath("/main.ts");
  auto file = parser::parseSourceFile(opts, text, core::ScriptKind::TS);
  bindSourceFile(file.get());
  return file;
}

TEST(Binder, DeclaresScriptLocalsAndReportsRedeclaration) {
  auto file = parseAndBind("function f() {}\nlet x = 1;\nlet x = 2;\n");
  ast::SymbolTable* locals = file->locals;
  ASSERT_NE(locals, nullptr);
  Symbol* f = locals->get("f");
  ASSERT_NE(f, nullptr);
  EXPECT_TRUE(core::hasFlag(f->flags(), SymbolFlags::Function));
  Symbol* x = locals->get("x");
  ASSERT_NE(x, nullptr);
  EXPECT_TRUE(core::hasFlag(x->flags(), SymbolFlags::BlockScopedVariable));
  // Both declarations of x are reported; the second gets a fresh symbol rather than merging.
  ASSERT_EQ(file->bindDiagnostics.size(), 2u);
  EXPECT_EQ(file->bindDiagnostics[0]->code(), diagnostics::Cannot_redeclare_block_scoped_variable_0.code);
  EXPECT_EQ(file->symbolCount, 3);
}

TEST(Binder, ExportsGoToTheModuleSymbol) {
  auto file = parseAndBind("export const a = 1;\nexport default function () {}\n");
  Symbol* module = file->symbol;
  ASSERT_NE(module, nullptr);
  EXPECT_TRUE(core::hasFlag(module->flags(), SymbolFlags::ValueModule));
  EXPECT_EQ(module->name(), "\"/main\"");
  ASSERT_NE(module->exports(), nullptr);
  EXPECT_NE(module->exports()->get("a"), nullptr);
  EXPECT_NE(module->exports()->get("default"), nullptr);
}

TEST(Binder, BuildsBranchFlowForAnIfStatement) {
  auto file = parseAndBind("declare let c: boolean;\nlet v;\nif (c) { v = 1; } else { v = 2; }\nv;\n");
  // The final `v;` statement's flow node joins the two assignments in a branch label.
  Node* last = file->statements->nodes.back();
  ast::FlowNode* flow = last->flowNodeData()->flowNode;
  ASSERT_NE(flow, nullptr);
  EXPECT_TRUE(core::hasFlag(flow->flags, ast::FlowFlags::BranchLabel));
  int antecedents = 0;
  for (ast::FlowList* list = flow->antecedents; list != nullptr; list = list->next) {
    EXPECT_TRUE(core::hasFlag(list->flow->flags, ast::FlowFlags::Assignment));
    antecedents++;
  }
  EXPECT_EQ(antecedents, 2);
}

}  // namespace
}  // namespace tspp::binder

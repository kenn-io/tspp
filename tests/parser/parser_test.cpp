// Ports of tsc/internal/parser/parser_test.go tests that need no checker, plus a deep-nesting test.

#include <gtest/gtest.h>

#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "ast/ast.hpp"
#include "core/stack.hpp"
#include "diagnostics/messages.gen.hpp"
#include "parser/parser.hpp"

namespace tspp::parser {
namespace {

std::unique_ptr<ast::SourceFile> parse(std::string_view fileName, std::string_view text, core::ScriptKind kind,
                                       bool force = false) {
  ast::SourceFileParseOptions opts;
  opts.fileName = tspath::RootedFilePath(fileName);
  opts.externalModuleIndicatorOptions.force = force;
  return parseSourceFile(opts, text, kind);
}

// parsetestutil.ParseTypeScript
std::unique_ptr<ast::SourceFile> parseTypeScript(std::string_view text) {
  return parse("/main.ts", text, core::ScriptKind::TS);
}

Node* firstHeritageType(Node* declaration, size_t clause) {
  NodeList* clauses = declaration->kind == Kind::InterfaceDeclaration
                          ? declaration->asInterfaceDeclaration()->heritageClauses
                          : declaration->asClassDeclaration()->heritageClauses;
  return clauses->nodes[clause]->asHeritageClause()->types->nodes[0];
}

TEST(Parser, HeritageClauseElementKinds) {
  auto file = parse("/index.ts", R"(
class C extends Base<number> implements Contract<string> {}
interface I extends Parent<boolean> {}
interface Invalid implements Recovery {}
interface MissingExtends extends A. {}
class MissingImplements implements B. {}
)",
                    core::ScriptKind::TS);
  std::span<Node* const> statements = file->statements->nodes;
  EXPECT_EQ(firstHeritageType(statements[0], 0)->kind, Kind::ExpressionWithTypeArguments);
  EXPECT_EQ(firstHeritageType(statements[0], 1)->kind, Kind::TypeReference);
  EXPECT_EQ(firstHeritageType(statements[1], 0)->kind, Kind::TypeReference);
  EXPECT_EQ(firstHeritageType(statements[2], 0)->kind, Kind::ExpressionWithTypeArguments);
  EXPECT_EQ(firstHeritageType(statements[3], 0)->kind, Kind::ExpressionWithTypeArguments);
  EXPECT_EQ(firstHeritageType(statements[4], 0)->kind, Kind::ExpressionWithTypeArguments);
}

struct StaticPhaseCase {
  std::string_view source;
  Kind phaseModifier;
  std::string_view bindingName;
  bool hasAttributes;
};

TEST(Parser, StaticSourcePhaseImport) {
  const StaticPhaseCase cases[] = {
      {R"(import source a from "./a.wasm";)", Kind::SourceKeyword, "a", false},
      {R"(import source a from "./a.wasm" with { type: "webassembly" };)", Kind::SourceKeyword, "a", true},
      {R"(import source from from "./module.js";)", Kind::SourceKeyword, "from", false},
      {R"(import source from "./module.js";)", Kind::Unknown, "source", false},
      {R"(import source, { value } from "./module.js";)", Kind::Unknown, "source", false},
      {R"(import s\u006furce from "./module.js";)", Kind::Unknown, "source", false},
      {R"(import d\u0065fer from "./module.js";)", Kind::Unknown, "defer", false},
  };
  for (const StaticPhaseCase& c : cases) {
    SCOPED_TRACE(c.source);
    auto file = parseTypeScript(c.source);
    EXPECT_TRUE(file->diagnostics.empty());
    ASSERT_EQ(file->statements->nodes.size(), 1u);
    Node* statement = file->statements->nodes[0];
    ASSERT_TRUE(ast::isImportDeclaration(statement));
    ast::ImportDeclaration* declaration = statement->asImportDeclaration();
    ASSERT_NE(declaration->importClause, nullptr);
    ast::ImportClause* clause = declaration->importClause->asImportClause();
    EXPECT_EQ(clause->phaseModifier, c.phaseModifier);
    ASSERT_NE(clause->name(), nullptr);
    EXPECT_EQ(clause->name()->text(), c.bindingName);
    EXPECT_EQ(declaration->attributes != nullptr, c.hasAttributes);
  }
}

TEST(Parser, SourceAsImportEqualsBinding) {
  auto file = parseTypeScript(R"(import source = require("./module.js");)");
  EXPECT_TRUE(file->diagnostics.empty());
  ASSERT_EQ(file->statements->nodes.size(), 1u);
  Node* statement = file->statements->nodes[0];
  ASSERT_TRUE(ast::isImportEqualsDeclaration(statement));
  EXPECT_EQ(statement->name()->text(), "source");
}

TEST(Parser, InvalidStaticSourcePhaseImports) {
  struct Case {
    std::string_view source;
    bool hasName;
    bool hasNamedBindings;
  };
  const Case cases[] = {
      {R"(import source "./a.js";)", false, false},
      {R"(import source * as a from "./a.js";)", false, true},
      {R"(import source { a } from "./a.js";)", false, true},
      {R"(import source a, { b } from "./a.js";)", true, true},
  };
  for (const Case& c : cases) {
    SCOPED_TRACE(c.source);
    auto file = parseTypeScript(c.source);
    EXPECT_TRUE(file->diagnostics.empty());
    ASSERT_EQ(file->statements->nodes.size(), 1u);
    ast::ImportClause* clause = file->statements->nodes[0]->asImportDeclaration()->importClause->asImportClause();
    EXPECT_EQ(clause->phaseModifier, Kind::SourceKeyword);
    EXPECT_EQ(clause->name() != nullptr, c.hasName);
    EXPECT_EQ(clause->namedBindings != nullptr, c.hasNamedBindings);
  }
}

// Go's test also checks SubtreeFacts, which are not ported yet.
TEST(Parser, DynamicSourcePhaseImport) {
  auto file = parseTypeScript(R"(import.source("./a.wasm", { with: { type: "webassembly" } });)");
  EXPECT_TRUE(file->diagnostics.empty());
  ASSERT_EQ(file->statements->nodes.size(), 1u);
  Node* statement = file->statements->nodes[0];
  ASSERT_TRUE(ast::isExpressionStatement(statement));
  Node* call = statement->asExpressionStatement()->expression;
  ASSERT_TRUE(ast::isCallExpression(call));
  EXPECT_TRUE(ast::isImportCall(call));
  Node* metaProperty = call->expression();
  ASSERT_TRUE(ast::isMetaProperty(metaProperty));
  EXPECT_EQ(metaProperty->asMetaProperty()->keywordToken, Kind::ImportKeyword);
  EXPECT_EQ(metaProperty->text(), "source");
  EXPECT_EQ(call->arguments().size(), 2u);
  EXPECT_TRUE(core::hasFlag(file->flags, NodeFlags::PossiblyContainsDynamicImport));
  EXPECT_FALSE(core::hasFlag(file->flags, NodeFlags::PossiblyContainsImportMeta));
  EXPECT_EQ(file->externalModuleIndicator, nullptr);
}

TEST(Parser, EscapedDynamicImportPhase) {
  struct Case {
    std::string_view source;
    std::string_view phaseName;
  };
  const Case cases[] = {
      {R"(import.d\u0065fer("./a.js");)", "defer"},
      {R"(import.s\u006furce("./a.wasm");)", "source"},
  };
  for (const Case& c : cases) {
    SCOPED_TRACE(c.source);
    auto file = parseTypeScript(c.source);
    ASSERT_EQ(file->diagnostics.size(), 1u);
    EXPECT_EQ(file->diagnostics[0]->code(), diagnostics::Keywords_cannot_contain_escape_characters.code);
    Node* call = file->statements->nodes[0]->asExpressionStatement()->expression;
    ASSERT_TRUE(ast::isImportCall(call));
    EXPECT_EQ(call->expression()->text(), c.phaseName);
    EXPECT_TRUE(core::hasFlag(file->flags, NodeFlags::PossiblyContainsDynamicImport));
    EXPECT_FALSE(core::hasFlag(file->flags, NodeFlags::PossiblyContainsImportMeta));
  }
}

TEST(Parser, CommonJSModuleIndicator) {
  struct Case {
    std::string_view fileName;
    std::string_view source;
    bool expected;
  };
  const Case cases[] = {
      {"/a.js", R"(const x = require("x");)", true},
      {"/a.js", R"(module.exports = {};)", true},
      {"/a.js", R"(exports.x = 1;)", true},
      {"/a.js", R"(module.exports.x = 1;)", true},
      {"/a.js", R"(Object.defineProperty(exports, "x", { value: 1 });)", true},
      {"/a.js", R"(function f() { exports.x = 1; })", true},
      {"/a.js", R"(var x = 1; foo(x);)", false},
      {"/a.js", R"(/** @type {{ [require("x")]: number }} */ var x;)", true},
      {"/a.js", R"(/** @param {number} [x=require("x")] */ function f(x) {})", false},
      {"/a.js", "/**\n * @type {{ [require('x')]: () => void }}\n * @type {() => void}\n */\nfunction f() {}", false},
      {"/a.js", "/**\n * @type {{ [require('x')]: number }}\n * @type {number}\n */\nthis.x = 1;", false},
      {"/a.js", "/**\n * @template {{ [require('x')]: number }} T\n * @typedef\n */\nfunction f() {}", false},
      {"/a.js", R"(exports.x = 1; export {};)", false},
      {"/a.js", R"(export const y = require("x");)", false},
      {"/a.js", R"(/** @satisfies {any} */ module.exports = exports;)", true},
      {"/a.js", "await / import.meta / 1;\nawait / require('x') / 1;", false},
      {"/a.js", R"(await / 1 ; export {}; / ; require('x');)", true},
      {"/a.cjs", R"(exports.x = 1;)", true},
      {"/a.cjs", R"(await / 1 ; export {}; / ; require('x');)", true},
      {"/a.mjs", R"(await /require("x")/;)", false},
      {"/a.ts", R"(exports.x = 1; const y = require("x");)", false},
  };
  for (const Case& c : cases) {
    SCOPED_TRACE(std::string(c.fileName) + " " + std::string(c.source));
    bool force = c.fileName.ends_with(".cjs") || c.fileName.ends_with(".mjs");
    core::ScriptKind kind = c.fileName.ends_with(".ts") ? core::ScriptKind::TS : core::ScriptKind::JS;
    auto file = parse(c.fileName, c.source, kind, force);
    EXPECT_EQ(file->commonJSModuleIndicator != nullptr, c.expected);
  }
}

// tsgo's growable stacks parse expressions nested thousands deep; on a Go-sized stack, so does tspp.
TEST(Parser, DeeplyNestedExpressionOnLargeStack) {
  std::string text = "x = ";
  for (int i = 0; i < 20000; i++) {
    text += "(";
  }
  text += "1";
  for (int i = 0; i < 20000; i++) {
    text += ")";
  }
  text += ";";
  size_t statements = 0;
  core::callWithStack(core::goMaxStackSize, [&] {
    auto file = parseTypeScript(text);
    EXPECT_TRUE(file->diagnostics.empty());
    statements = file->statements->nodes.size();
  });
  EXPECT_EQ(statements, 1u);
}

// A TypeScript file's JSDoc is parsed on first use, once, even when several threads ask at once; the eager lookup
// sees it only afterwards.
TEST(Parser, LazyJSDocInTypeScriptFiles) {
  auto file = parseTypeScript("/** Adds. @param x the x */\nfunction f(x: number) {}\n");
  Node* f = file->statements->nodes[0];
  ASSERT_TRUE(core::hasFlag(f->flags, NodeFlags::HasJSDoc));
  EXPECT_TRUE(f->eagerJSDoc(file.get()).empty());
  std::vector<std::span<Node* const>> seen(8);
  std::vector<std::thread> threads;
  for (size_t i = 0; i < seen.size(); ++i) {
    threads.emplace_back([&, i] { seen[i] = f->jsDoc(nullptr); });
  }
  for (std::thread& t : threads) {
    t.join();
  }
  ASSERT_EQ(seen[0].size(), 1u);
  EXPECT_EQ(seen[0][0]->kind, Kind::JSDoc);
  EXPECT_EQ(seen[0][0]->parent, f);
  for (std::span<Node* const> s : seen) {
    EXPECT_EQ(s.data(), seen[0].data());
  }
  EXPECT_EQ(f->eagerJSDoc(file.get()).data(), seen[0].data());
}

}  // namespace
}  // namespace tspp::parser

#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "ast/ast.hpp"

namespace tspp::ast {
namespace {

std::vector<Kind> childKinds(Node* node) {
  std::vector<Kind> kinds;
  node->forEachChild([&kinds](Node* child) {
    kinds.push_back(child->kind);
    return false;
  });
  return kinds;
}

TEST(NodeFactory, BuildsNodesWhoseNodeHeaderSharesTheirAddress) {
  NodeFactory f;
  Node* id = f.newIdentifier("x");
  EXPECT_EQ(id->kind, Kind::Identifier);
  EXPECT_EQ(static_cast<void*>(id), static_cast<void*>(id->asIdentifier()));
  EXPECT_EQ(id->asIdentifier()->text, "x");
  EXPECT_EQ(id->loc, core::undefinedTextRange());
  EXPECT_EQ(f.nodeCount(), 1);
  EXPECT_EQ(f.textCount(), 1);
}

TEST(NodeFactory, ForEachChildVisitsInSchemaOrderAndStops) {
  NodeFactory f;
  Node* left = f.newIdentifier("a");
  Node* op = f.newToken(Kind::PlusToken);
  Node* right = f.newNumericLiteral("1", TokenFlags::None);
  Node* bin = f.newBinaryExpression(nullptr, left, nullptr, op, right);
  EXPECT_EQ(childKinds(bin), (std::vector<Kind>{Kind::Identifier, Kind::PlusToken, Kind::NumericLiteral}));

  int visited = 0;
  bool stopped = bin->forEachChild([&visited](Node*) { return ++visited == 2; });
  EXPECT_TRUE(stopped);
  EXPECT_EQ(visited, 2);
}

TEST(NodeFactory, BitmaskMembersMaskTheirFlags) {
  NodeFactory f;
  Node* lit = f.newStringLiteral("s", TokenFlags::SingleQuote | TokenFlags::PrecedingLineBreak);
  EXPECT_EQ(lit->asStringLiteral()->tokenFlags, TokenFlags::SingleQuote);
}

TEST(NodeFactory, CopiesTextThatIsNotInTheSourceText) {
  NodeFactory f;
  std::string source = "let abc;";
  f.setSourceText(source);
  Node* fromSource = f.newIdentifier(std::string_view(source).substr(4, 3));
  EXPECT_EQ(fromSource->asIdentifier()->text.data(), source.data() + 4);

  std::string temporary = "tmp";
  Node* copied = f.newIdentifier(temporary);
  temporary[0] = 'x';
  EXPECT_EQ(copied->asIdentifier()->text, "tmp");
}

TEST(NodeFactory, AccessorsDispatchOnKind) {
  NodeFactory f;
  Node* name = f.newIdentifier("f");
  NodeList* params = f.newNodeList({});
  Node* fn = f.newFunctionDeclaration(nullptr, nullptr, name, nullptr, params, nullptr, nullptr, nullptr);
  EXPECT_EQ(fn->name(), name);
  EXPECT_NE(fn->functionLikeData(), nullptr);
  EXPECT_NE(fn->bodyData(), nullptr);
  EXPECT_EQ(name->functionLikeData(), nullptr);
  EXPECT_TRUE(isFunctionDeclaration(fn));
  EXPECT_FALSE(isIdentifier(fn));
  EXPECT_TRUE(isKeywordKind(Kind::ClassKeyword));
}

TEST(NodeFactory, ModifierListsComputeModifierFlags) {
  NodeFactory f;
  Node* mods[] = {f.newModifier(Kind::ExportKeyword), f.newModifier(Kind::AsyncKeyword)};
  ModifierList* list = f.newModifierList(mods);
  EXPECT_EQ(list->modifierFlags, ModifierFlags::Export | ModifierFlags::Async);
}

TEST(NodeFactory, CloneIsShallowAndKeepsLocation) {
  NodeFactory f;
  Node* left = f.newIdentifier("a");
  Node* bin = f.newBinaryExpression(nullptr, left, nullptr, f.newToken(Kind::PlusToken), f.newIdentifier("b"));
  bin->loc = core::newTextRange(3, 8);
  Node* copy = bin->clone(f);
  EXPECT_NE(copy, bin);
  EXPECT_EQ(copy->loc, bin->loc);
  EXPECT_EQ(copy->asBinaryExpression()->left, left);
}

}  // namespace
}  // namespace tspp::ast

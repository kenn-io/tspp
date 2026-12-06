#include <gtest/gtest.h>

#include <vector>

#include "ast/ast.hpp"

namespace tspp::ast {
namespace {

// A visitor that rebuilds each child (so updates create new nodes) and records the order it saw children in.
// C++ leaves argument evaluation order unspecified; visitEachChild must still visit children in schema order.
TEST(NodeVisitor, VisitEachChildVisitsChildrenInSchemaOrder) {
  NodeFactory f;
  Node* left = f.newIdentifier("a");
  Node* op = f.newToken(Kind::PlusToken);
  Node* right = f.newIdentifier("b");
  Node* bin = f.newBinaryExpression(nullptr, left, nullptr, op, right);

  std::vector<Node*> order;
  NodeVisitor v(
      [&](Node* node) {
        order.push_back(node);
        return node->clone(f);
      },
      &f, {});
  Node* updated = v.visitEachChild(bin);

  EXPECT_EQ(order, (std::vector<Node*>{left, op, right}));
  ASSERT_NE(updated, bin);
  BinaryExpression* rebuilt = updated->asBinaryExpression();
  EXPECT_EQ(rebuilt->left->asIdentifier()->text, "a");
  EXPECT_EQ(rebuilt->operatorToken->kind, Kind::PlusToken);
  EXPECT_EQ(rebuilt->right->asIdentifier()->text, "b");
}

}  // namespace
}  // namespace tspp::ast

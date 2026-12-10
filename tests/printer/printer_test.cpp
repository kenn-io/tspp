#include <string>

#include <gtest/gtest.h>

#include "ast/casts.gen.hpp"
#include "printer/emitcontext.hpp"
#include "printer/printer.hpp"
#include "printer/singlelinestringwriter.hpp"

namespace tspp::printer {
namespace {

TEST(EmitContext, UpdatedNodesTakeTheEmitFlagsOfTheirOriginal) {
  // Each update records the node it came from and copies its emit flags, while the context's map grows past many
  // rehashes.
  EmitContext context;
  ast::NodeFactory& f = context.factory();
  ast::Node* previous = f.newTypeLiteralNode(f.newNodeList({}));
  context.setEmitFlags(previous, EmitFlags::SingleLine | EmitFlags::NoAsciiEscaping);
  for (int i = 0; i < 1000; ++i) {
    ast::Node* next = f.updateTypeLiteralNode(previous->asTypeLiteralNode(), f.newNodeList({}));
    ASSERT_NE(next, previous);
    EXPECT_EQ(context.original(next), previous);
    ASSERT_EQ(context.emitFlags(next), EmitFlags::SingleLine | EmitFlags::NoAsciiEscaping) << "update " << i;
    previous = next;
  }
}

TEST(Printer, WritesASingleLineTypeLiteralWithDisplayTypeArguments) {
  EmitContext context;
  ast::NodeFactory& f = context.factory();
  ast::Node* name = f.newIdentifier("Box");
  ast::Node* typeArguments[] = {f.newKeywordTypeNode(ast::Kind::StringKeyword)};
  context.setDisplayTypeArguments(name, f.newNodeList(typeArguments));
  ast::Node* member = f.newPropertySignatureDeclaration(
      nullptr, f.newIdentifier("x"), f.newToken(ast::Kind::QuestionToken), f.newTypeQueryNode(name, nullptr), nullptr);
  ast::Node* members[] = {member};
  ast::Node* literal = f.newTypeLiteralNode(f.newNodeList(members));
  context.setEmitFlags(literal, EmitFlags::SingleLine);
  Printer p(PrinterOptions{.removeComments = true}, &context);
  SingleLineStringWriter writer;
  p.write(literal, nullptr, &writer);
  EXPECT_EQ(p.unported(), "");
  EXPECT_EQ(writer.string(), "{ x?: typeof Box<string>; }");
}

TEST(Printer, KeepsSynthesizedCommentsOnlyWhenAsked) {
  EmitContext context;
  ast::NodeFactory& f = context.factory();
  ast::Node* any = context.addSyntheticLeadingComment(f.newKeywordTypeNode(ast::Kind::AnyKeyword),
                                                      ast::Kind::MultiLineCommentTrivia, "unresolved", false);
  SingleLineStringWriter withComments;
  Printer(PrinterOptions{}, &context).write(any, nullptr, &withComments);
  EXPECT_EQ(withComments.string(), "/*unresolved*/ any");
  SingleLineStringWriter withoutComments;
  Printer(PrinterOptions{.removeComments = true}, &context).write(any, nullptr, &withoutComments);
  EXPECT_EQ(withoutComments.string(), "any");
}

}  // namespace
}  // namespace tspp::printer

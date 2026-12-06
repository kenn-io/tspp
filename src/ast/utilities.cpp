#include "ast/utilities.hpp"

#include "ast/ast.hpp"

namespace tspp::ast {

ModifierFlags modifierToFlag(Kind token) {
  switch (token) {
    case Kind::StaticKeyword:
      return ModifierFlags::Static;
    case Kind::PublicKeyword:
      return ModifierFlags::Public;
    case Kind::ProtectedKeyword:
      return ModifierFlags::Protected;
    case Kind::PrivateKeyword:
      return ModifierFlags::Private;
    case Kind::AbstractKeyword:
      return ModifierFlags::Abstract;
    case Kind::AccessorKeyword:
      return ModifierFlags::Accessor;
    case Kind::ExportKeyword:
      return ModifierFlags::Export;
    case Kind::DeclareKeyword:
      return ModifierFlags::Ambient;
    case Kind::ConstKeyword:
      return ModifierFlags::Const;
    case Kind::DefaultKeyword:
      return ModifierFlags::Default;
    case Kind::AsyncKeyword:
      return ModifierFlags::Async;
    case Kind::ReadonlyKeyword:
      return ModifierFlags::Readonly;
    case Kind::OverrideKeyword:
      return ModifierFlags::Override;
    case Kind::InKeyword:
      return ModifierFlags::In;
    case Kind::OutKeyword:
      return ModifierFlags::Out;
    case Kind::Decorator:
      return ModifierFlags::Decorator;
    default:
      return ModifierFlags::None;
  }
}

ModifierFlags modifiersToFlags(std::span<Node* const> modifiers) {
  ModifierFlags flags = ModifierFlags::None;
  for (Node* modifier : modifiers) {
    flags |= modifierToFlag(modifier->kind);
  }
  return flags;
}

}  // namespace tspp::ast

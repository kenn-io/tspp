// Go checker/nodebuilderscopes.go: the scopes the node builder enters for signatures and mapped types.

#include <algorithm>
#include <string>

#include "ast/casts.gen.hpp"
#include "ast/utilities.hpp"
#include "checker/checker.hpp"
#include "checker/nodebuilder.hpp"

namespace tspp::checker {

namespace {

// Type parameters created within a context do not consume their names outside it. Sibling scopes (several generic
// overloads, say) each get fresh names, so `export const x: <T>(x: T) => T` and `export const y: <T>(x: T) => T` are
// written that way rather than with `T_1` in the second. Go enters copy-on-write scopes; these are copied and restored.
std::function<void()> cloneNodeBuilderContext(NodeBuilderContext* context) {
  auto saved = std::make_shared<
      std::tuple<ankerl::unordered_dense::map<TypeId, ast::Node*>, ankerl::unordered_dense::set<std::string>,
                 ankerl::unordered_dense::map<std::string, int>, ankerl::unordered_dense::set<ast::Symbol*>>>(
      context->typeParameterNames, context->typeParameterNamesByText, context->typeParameterNamesByTextNextNameCount,
      context->typeParameterSymbolList);
  return [context, saved] {
    context->typeParameterNames = std::move(std::get<0>(*saved));
    context->typeParameterNamesByText = std::move(std::get<1>(*saved));
    context->typeParameterNamesByTextNextNameCount = std::move(std::get<2>(*saved));
    context->typeParameterSymbolList = std::move(std::get<3>(*saved));
  };
}

}  // namespace

std::function<void()> NodeBuilderImpl::addSymbolTypeToContext(ast::Symbol* symbol, Type* t) {
  auto it = ctx->enclosingSymbolTypes.find(symbol);
  bool oldTypeExists = it != ctx->enclosingSymbolTypes.end();
  Type* oldType = oldTypeExists ? it->second : nullptr;
  ctx->enclosingSymbolTypes[symbol] = t;
  NodeBuilderContext* context = ctx;
  return [context, symbol, oldTypeExists, oldType] {
    if (oldTypeExists) {
      context->enclosingSymbolTypes[symbol] = oldType;
    } else {
      context->enclosingSymbolTypes.erase(symbol);
    }
  };
}

std::function<void()> NodeBuilderImpl::enterSignatureScope(Signature* signature,
                                                           std::vector<ast::Symbol*>* expandedParamsOut) {
  std::vector<ast::Symbol*> expandedParams = ch->getExpandedParameters(signature, true /*skipUnionExpanding*/)[0];
  std::function<void()> cleanup = enterNewScope(signature->declaration, expandedParams, signature->typeParameters(),
                                                signature->parameters, signature->mapper);
  if (expandedParamsOut != nullptr) {
    *expandedParamsOut = std::move(expandedParams);
  }
  return cleanup;
}

std::function<void()> NodeBuilderImpl::enterNewScope(ast::Node* declaration,
                                                     std::span<ast::Symbol* const> expandedParams,
                                                     std::span<Type* const> typeParameters,
                                                     std::span<ast::Symbol* const> originalParameters,
                                                     TypeMapper* mapper) {
  std::function<void()> cleanupContext = cloneNodeBuilderContext(ctx);
  // For a function or method declaration the enclosing declaration is already the signature's declaration. For an
  // arrow function or function expression it is the declaration the function is assigned to, where
  // `typeof globalThis.paramName` would wrongly read as `typeof paramName`. The declaration itself may be in another
  // file, which changes what is accessible, so a fake scope that makes the function's parameters visible is inserted
  // into the enclosing chain instead.
  std::function<void()> cleanupParams;
  std::function<void()> cleanupTypeParams;
  ast::Node* oldEnclosingDecl = ctx->enclosingDeclaration;
  TypeMapper* oldMapper = ctx->mapper;
  if (mapper != nullptr) {
    ctx->mapper = mapper;
  }
  if (ctx->enclosingDeclaration != nullptr && declaration != nullptr) {
    // One fake scope is reused within a chain: isSymbolAccessible finds the closest one, which holds every name
    // introduced so far. Only the two nearest declarations are checked, as this is the only place a fake scope is
    // added.
    auto pushFakeScope =
        [this](const char* kind,
               const std::function<void(const std::function<void(std::string_view, ast::Symbol*)>&)>& addAll)
        -> std::function<void()> {
      ast::Node* existingFakeScope = nullptr;
      auto isFakeScopeOfKind = [&](ast::Node* node) {
        auto it = links_.find(node);
        return it != links_.end() && it->second.fakeScopeForSignatureDeclaration != nullptr &&
               std::string_view(it->second.fakeScopeForSignatureDeclaration) == kind;
      };
      if (isFakeScopeOfKind(ctx->enclosingDeclaration)) {
        existingFakeScope = ctx->enclosingDeclaration;
      } else if (ctx->enclosingDeclaration->parent != nullptr && isFakeScopeOfKind(ctx->enclosingDeclaration->parent)) {
        existingFakeScope = ctx->enclosingDeclaration->parent;
      }
      TSPP_ASSERT(existingFakeScope == nullptr || ast::isBlock(existingFakeScope), "a fake scope is a block");
      ast::SymbolTable* locals =
          existingFakeScope != nullptr ? existingFakeScope->localsContainerData()->locals : nullptr;
      if (locals == nullptr) {
        locals = f->arena().make<ast::SymbolTable>();
      }
      std::vector<std::string_view> newLocals;
      std::vector<std::pair<std::string_view, ast::Symbol*>> oldLocals;
      addAll([&](std::string_view name, ast::Symbol* symbol) {
        // The table keeps the key's view, so the name must outlive the scope.
        name = f->arena().copyString(name);
        // Cleanup is recorded only for a scope this call does not own.
        if (existingFakeScope != nullptr) {
          if (ast::Symbol* oldSymbol = locals->get(name); oldSymbol == nullptr) {
            newLocals.emplace_back(name);
          } else {
            oldLocals.emplace_back(name, oldSymbol);
          }
        }
        locals->set(f->arena(), name, symbol);
      });
      if (existingFakeScope == nullptr) {
        // A block is the cheapest node with locals; its kind does not matter otherwise.
        ast::Node* fakeScope = f->newBlock(f->newNodeList({}), false);
        links_[fakeScope].fakeScopeForSignatureDeclaration = kind;
        fakeScope->localsContainerData()->locals = locals;
        fakeScope->parent = ctx->enclosingDeclaration;
        ctx->enclosingDeclaration = fakeScope;
        return nullptr;
      }
      // The scope belongs to an outer call, so it is restored on exit.
      return [locals, newLocals, oldLocals, this] {
        for (std::string_view s : newLocals) {
          locals->erase(s);
        }
        for (const auto& [name, oldSymbol] : oldLocals) {
          locals->set(f->arena(), name, oldSymbol);
        }
      };
    };

    if (!expandedParams.empty() && std::ranges::any_of(expandedParams, [](ast::Symbol* p) { return p != nullptr; })) {
      cleanupParams = pushFakeScope("params", [&](const std::function<void(std::string_view, ast::Symbol*)>& add) {
        for (size_t pIndex = 0; pIndex < expandedParams.size(); ++pIndex) {
          ast::Symbol* param = expandedParams[pIndex];
          ast::Symbol* originalParam = pIndex < originalParameters.size() ? originalParameters[pIndex] : nullptr;
          if (!originalParameters.empty() && originalParam != param) {
            // Only the original parameter can be referenced, unless the list was expanded.
            if (originalParam != nullptr) {
              add(originalParam->name(), originalParam);
            }
            continue;
          }
          std::function<void(ast::Node*)> bindPattern;
          std::function<void(ast::Node*)> bindElement = [&](ast::Node* e) {
            if (e->name() != nullptr && ast::isBindingPattern(e->name())) {
              bindPattern(e->name());
              return;
            }
            // Omitted expressions parse as nameless binding elements, which have no symbol.
            if (ast::Symbol* symbol = ch->getSymbolOfDeclaration(e); symbol != nullptr) {
              add(symbol->name(), symbol);
            }
          };
          bindPattern = [&](ast::Node* p) {
            for (ast::Node* e : p->elements()) {
              switch (e->kind) {
                case ast::Kind::OmittedExpression:
                  continue;
                case ast::Kind::BindingElement:
                  bindElement(e);
                  continue;
                default:
                  core::fatal("Unhandled binding element kind");
              }
            }
          };
          bool boundPattern = std::ranges::any_of(param->declarations(), [&](ast::Node* d) {
            if (ast::isParameterDeclaration(d) && d->name() != nullptr && ast::isBindingPattern(d->name())) {
              bindPattern(d->name());
              return true;
            }
            return false;
          });
          if (!boundPattern) {
            add(param->name(), param);
          }
        }
      });
    }

    if (core::hasFlag(ctx->flags, nodebuilder::Flags::GenerateNamesForShadowedTypeParams) && !typeParameters.empty() &&
        std::ranges::any_of(typeParameters, [](Type* p) { return p != nullptr; })) {
      cleanupTypeParams =
          pushFakeScope("typeParams", [&](const std::function<void(std::string_view, ast::Symbol*)>& add) {
            for (Type* typeParam : typeParameters) {
              if (typeParam == nullptr) {
                continue;
              }
              std::string typeParamName(typeParameterToName(typeParam)->text());
              add(typeParamName, typeParam->symbol);
            }
          });
    }
  }
  NodeBuilderContext* context = ctx;
  return [cleanupParams, cleanupTypeParams, cleanupContext, context, oldEnclosingDecl, oldMapper] {
    if (cleanupParams) {
      cleanupParams();
    }
    if (cleanupTypeParams) {
      cleanupTypeParams();
    }
    cleanupContext();
    context->enclosingDeclaration = oldEnclosingDecl;
    context->mapper = oldMapper;
  };
}

}  // namespace tspp::checker

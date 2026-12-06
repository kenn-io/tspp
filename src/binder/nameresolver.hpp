#pragma once

// Port of tsc/internal/binder/nameresolver.go.

#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "ast/ast.hpp"
#include "core/arena.hpp"
#include "core/options.gen.hpp"
#include "core/tristate.gen.hpp"
#include "diagnostics/diagnostics.hpp"

namespace tspp::binder {

struct NameResolver {
  const core::CompilerOptions* compilerOptions = nullptr;
  core::Arena* arena = nullptr;
  std::function<ast::Symbol*(ast::Node*)> getSymbolOfDeclarationFn;
  std::function<void(ast::Node*, const diagnostics::Message&, std::vector<std::string>)> errorFn;
  const ast::SymbolTable* globals = nullptr;
  ast::Symbol* argumentsSymbol = nullptr;
  ast::Symbol* requireSymbol = nullptr;
  std::function<ast::Symbol*(const ast::SymbolTable*, std::string_view, ast::SymbolFlags)> lookupFn;
  std::function<void(ast::Symbol*, ast::SymbolFlags)> symbolReferencedFn;
  std::function<void(ast::Node*, core::Tristate)> setRequiresScopeChangeCacheFn;
  std::function<core::Tristate(ast::Node*)> getRequiresScopeChangeCacheFn;
  std::function<bool(ast::Node*, std::string_view, ast::Node*, ast::Symbol*)> onPropertyWithInvalidInitializerFn;
  std::function<void(ast::Node*, std::string_view, ast::SymbolFlags, const diagnostics::Message*)>
      onFailedToResolveSymbolFn;
  std::function<void(ast::Node*, ast::Symbol*, ast::SymbolFlags, ast::Node*, ast::Node*, bool)>
      onSuccessfullyResolvedSymbolFn;

  ast::Symbol* resolve(ast::Node* location, std::string_view name, ast::SymbolFlags meaning,
                       const diagnostics::Message* nameNotFoundMessage, bool isUse, bool excludeGlobals);

 private:
  bool useOuterVariableScopeInParameter(ast::Symbol* result, ast::Node* location, ast::Node* lastLocation);
  bool requiresScopeChange(ast::Node* node);
  bool requiresScopeChangeWorker(ast::Node* node);
  void error(ast::Node* location, const diagnostics::Message& message, std::vector<std::string> args = {});
  ast::Symbol* getSymbolOfDeclaration(ast::Node* node);
  ast::Symbol* lookup(const ast::SymbolTable* symbols, std::string_view name, ast::SymbolFlags meaning);
  ast::Symbol* getArgumentsSymbol();
};

ast::Symbol* getLocalSymbolForExportDefault(ast::Symbol* symbol);

}  // namespace tspp::binder

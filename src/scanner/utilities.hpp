#pragma once

// Port of tsc/internal/scanner/utilities.go (the functions ported so far).

#include <string>
#include <string_view>

#include "ast/kind.gen.hpp"
#include "ast/node.hpp"
#include "core/languagevariant.hpp"

namespace tspp::scanner {

constexpr bool tokenIsIdentifierOrKeyword(ast::Kind token) { return token >= ast::Kind::Identifier; }

bool isJSDocTypeExpressionOrChild(ast::Node* node);
std::string normalizeJSDocTypeSourceText(std::string_view text);
std::string_view stripLeadingJSDocComment(std::string_view line);
std::string getTextOfNodeFromSourceText(std::string_view sourceText, ast::Node* node, bool includeTrivia);
bool isIdentifierText(std::string_view name, core::LanguageVariant languageVariant);
bool isIntrinsicJsxName(std::string_view name);

}  // namespace tspp::scanner

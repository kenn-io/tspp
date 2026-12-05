#pragma once

// Port of tsc/internal/scanner/utilities.go (the functions that take no AST node).

#include <string>
#include <string_view>

#include "ast/kind.gen.hpp"
#include "core/languagevariant.hpp"

namespace tspp::scanner {

constexpr bool tokenIsIdentifierOrKeyword(ast::Kind token) { return token >= ast::Kind::Identifier; }

std::string normalizeJSDocTypeSourceText(std::string_view text);
std::string_view stripLeadingJSDocComment(std::string_view line);
bool isIdentifierText(std::string_view name, core::LanguageVariant languageVariant);
bool isIntrinsicJsxName(std::string_view name);

}  // namespace tspp::scanner

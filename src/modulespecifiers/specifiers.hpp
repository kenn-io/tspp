#pragma once

#include "modulespecifiers/types.hpp"

namespace tspp::modulespecifiers {

ModuleSpecifiersResult getModuleSpecifiers(ast::Symbol* moduleSymbol, const CheckerShape& checker,
                                           const core::CompilerOptions& options, ast::SourceFile* importingSourceFile,
                                           ModuleSpecifierGenerationHost& host, UserPreferences preferences = {},
                                           ModuleSpecifierOptions specifierOptions = {});
ModuleSpecifiersResult getModuleSpecifiersForFileWithInfo(ast::SourceFile* importingSourceFile,
                                                          const tspath::RootedFilePath& moduleFileName,
                                                          const core::CompilerOptions& options,
                                                          ModuleSpecifierGenerationHost& host,
                                                          UserPreferences preferences = {},
                                                          ModuleSpecifierOptions specifierOptions = {});
bool moduleSpecifierContainsNodeModules(const tspath::ModuleSpecifier& specifier);
}  // namespace tspp::modulespecifiers

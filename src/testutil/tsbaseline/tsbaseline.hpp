#pragma once

// Port of tsc/internal/testutil/tsbaseline (error_baseline.go and util.go): the .errors.txt baselines of compiler
// tests. The type, symbol, JS, source map and module resolution baselines are not ported. Go's assert.Check failures
// are collected in a test's failure text instead.

#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "ast/ast.hpp"
#include "testutil/baseline/baseline.hpp"
#include "testutil/harnessutil/harnessutil.hpp"

namespace tspp::testutil::tsbaseline {

// error_baseline.go

// Go DoErrorBaseline: compares the error baseline of the diagnostics with the reference baseline named after
// baselinePath. Returns the test's failures, or empty.
std::string doErrorBaseline(std::string_view baselinePath, std::span<const harnessutil::TestFile> inputFiles,
                            std::span<const ast::DiagnosticPtr> errors, bool pretty, const baseline::Options& opts);
// The baseline text, with the checks Go asserts along the way appended to failures.
std::string getErrorBaseline(std::span<const harnessutil::TestFile> inputFiles,
                             std::span<const ast::DiagnosticPtr> diagnostics, bool pretty, std::string& failures);

// util.go

std::string removeTestPathPrefixes(std::string_view text, bool retainTrailingDirectorySeparator);
bool isDefaultLibraryFile(std::string_view filePath);
bool isBuiltFile(std::string_view filePath);
bool isTsConfigFile(std::string_view path);

}  // namespace tspp::testutil::tsbaseline

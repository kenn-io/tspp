// Port of the parts of tsc/internal/ls/languageservice.go that the ported requests use.

#include "ls/languageservice.hpp"

#include <utility>

namespace tspp::ls {

LanguageService::LanguageService(compiler::Program* program, lsutil::UserPreferences preferences)
    : program_(program), preferences_(std::move(preferences)) {}

}  // namespace tspp::ls

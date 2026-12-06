#pragma once

// Port of tsc/internal/core/languagevariant.go.

#include <cstdint>

namespace tspp::core {

enum class LanguageVariant : int32_t {
  Standard,
  JSX,
};

}  // namespace tspp::core

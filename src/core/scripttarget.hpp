#pragma once

// ScriptTarget from tsc/internal/core/options_generated.go. The rest of the options file comes with tsoptions.

#include <cstdint>

namespace tspp::core {

enum class ScriptTarget : int32_t {
  None = 0,
  ES5 = 1,  // Deprecated: do not use outside of options parsing and validation.
  ES2015 = 2,
  ES2016 = 3,
  ES2017 = 4,
  ES2018 = 5,
  ES2019 = 6,
  ES2020 = 7,
  ES2021 = 8,
  ES2022 = 9,
  ES2023 = 10,
  ES2024 = 11,
  ES2025 = 12,
  ES2026 = 13,
  ESNext = 99,
  JSON = 100,
  Latest = ESNext,
  LatestStandard = ES2026,
};

}  // namespace tspp::core

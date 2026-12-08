#pragma once

// Port of the parts of tsc/internal/ls/lsutil/userpreferences.go that hover and inlay hints read.
//
// Not ported: the rest of UserPreferences, its generated parsing and its defaults table. tspp's only language service
// client is the test runner's editorfirst check order, which sets the inlay hint preferences below and leaves the
// others at Go's defaults.

#include "core/tristate.hpp"

namespace tspp::lsutil {

enum class IncludeInlayParameterNameHints { None, All, Literals };

struct InlayHintsPreferences {
  IncludeInlayParameterNameHints includeInlayParameterNameHints = IncludeInlayParameterNameHints::None;
  core::Tristate includeInlayParameterNameHintsWhenArgumentMatchesName = core::Tristate::Unknown;
  core::Tristate includeInlayFunctionParameterTypeHints = core::Tristate::Unknown;
  core::Tristate includeInlayVariableTypeHints = core::Tristate::Unknown;
  core::Tristate includeInlayVariableTypeHintsWhenTypeMatchesName = core::Tristate::Unknown;
  core::Tristate includeInlayPropertyDeclarationTypeHints = core::Tristate::Unknown;
  core::Tristate includeInlayFunctionLikeReturnTypeHints = core::Tristate::Unknown;
  core::Tristate includeInlayEnumMemberValueHints = core::Tristate::Unknown;
};

struct UserPreferences {
  // Go's MaximumHoverLength: 0 means hover's default of 500.
  int maximumHoverLength = 0;
  InlayHintsPreferences inlayHintsPreferences;
};

}  // namespace tspp::lsutil

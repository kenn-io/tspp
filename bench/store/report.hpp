#pragma once

// The report is a function of the program, not of what an execution did: for each statement, in source order, the
// results it requested (as stable keys and contents, never record ids), then the diagnostics in program order.

#include <cstdint>
#include <string>
#include <vector>

#include "store/commit.hpp"

namespace tspp::store::workload {

struct Report {
  std::vector<std::string> lines;

  // Hex of a 64-bit FNV-1a over the lines; it only needs to tell reports apart.
  std::string digest() const;
  friend bool operator==(const Report&, const Report&) = default;
};

// Builds the report from each file's statement lines, in program order, and the sorted diagnostics.
Report makeReport(const std::vector<std::vector<std::string>>& fileLines, std::vector<Diagnostic> diagnostics);

}  // namespace tspp::store::workload

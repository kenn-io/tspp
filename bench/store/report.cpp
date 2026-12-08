#include "report.hpp"

#include <algorithm>
#include <cstdio>

namespace tspp::store::workload {

std::string Report::digest() const {
  uint64_t h = 0xcbf29ce484222325ull;
  for (const std::string& line : lines) {
    for (unsigned char c : line) {
      h = (h ^ c) * 0x100000001b3ull;
    }
    h = (h ^ '\n') * 0x100000001b3ull;
  }
  char buf[17];
  std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(h));
  return buf;
}

Report makeReport(const std::vector<std::vector<std::string>>& fileLines, std::vector<Diagnostic> diagnostics) {
  Report report;
  for (const auto& lines : fileLines) {
    report.lines.insert(report.lines.end(), lines.begin(), lines.end());
  }
  // Identical diagnostics count once, as tsgo's sortAndDeduplicateDiagnostics counts them, whichever checker or
  // result produced them.
  std::ranges::sort(diagnostics);
  diagnostics.erase(std::unique(diagnostics.begin(), diagnostics.end()), diagnostics.end());
  for (const Diagnostic& d : diagnostics) {
    char buf[96];
    std::snprintf(buf, sizeof buf, "diagnostic %u.%u code=%u payload=%llu", d.file, d.statement, d.code,
                  static_cast<unsigned long long>(d.payload));
    report.lines.emplace_back(buf);
  }
  return report;
}

}  // namespace tspp::store::workload

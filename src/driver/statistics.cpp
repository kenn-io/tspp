// Port of tsc/internal/execute/tsc/statistics.go. The parts ported so far report one program.

#include "driver/statistics.hpp"

#include <sys/resource.h>

#include <algorithm>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

namespace tspp::driver {

namespace {

struct Table {
  std::vector<std::pair<std::string, std::string>> rows;

  void add(std::string name, std::string value) { rows.emplace_back(std::move(name), std::move(value)); }

  void add(std::string name, std::chrono::steady_clock::duration d) {
    char buf[32];
    std::snprintf(buf, sizeof buf, "%.3fs", std::chrono::duration<double>(d).count());
    add(std::move(name), std::string(buf));
  }

  void print(const std::function<void(std::string_view)>& write) const {
    size_t nameWidth = 0;
    size_t valueWidth = 0;
    for (const auto& [name, value] : rows) {
      nameWidth = std::max(nameWidth, name.size());
      valueWidth = std::max(valueWidth, value.size());
    }
    for (const auto& [name, value] : rows) {
      // Go "%-*s %*s\n" with the name followed by a colon.
      std::string line = name + ":";
      line.append(nameWidth + 1 - line.size(), ' ');
      line.push_back(' ');
      line.append(valueWidth - value.size(), ' ');
      line.append(value);
      line.push_back('\n');
      write(line);
    }
  }
};

int64_t peakResidentSetKiB() {
  struct rusage usage{};
  if (getrusage(RUSAGE_SELF, &usage) != 0) {
    return 0;
  }
#ifdef __APPLE__
  return usage.ru_maxrss / 1024;  // bytes on macOS
#else
  return usage.ru_maxrss;  // KiB on Linux
#endif
}

}  // namespace

Statistics statisticsFromProgram(compiler::Program& program, const CompileTimes& compileTimes) {
  return Statistics{
      .files = static_cast<int64_t>(program.getSourceFiles().size()),
      .lines = program.lineCount(),
      .identifiers = program.identifierCount(),
      .symbols = program.symbolCount(),
      .types = program.typeCount(),
      .instantiations = program.instantiationCount(),
      .memoryUsedKiB = peakResidentSetKiB(),
      .memoryAllocs = 0,
      .compileTimes = &compileTimes,
  };
}

void Statistics::report(const std::function<void(std::string_view)>& write) const {
  Table table;
  table.add("Files", std::to_string(files));
  table.add("Lines", std::to_string(lines));
  table.add("Identifiers", std::to_string(identifiers));
  table.add("Symbols", std::to_string(symbols));
  table.add("Types", std::to_string(types));
  table.add("Instantiations", std::to_string(instantiations));
  table.add("Memory used", std::to_string(memoryUsedKiB) + "K");
  table.add("Memory allocs", std::to_string(memoryAllocs));
  if (compileTimes->configTime != std::chrono::steady_clock::duration::zero()) {
    table.add("Config time", compileTimes->configTime);
  }
  table.add("Parse time", compileTimes->parseTime);
  if (compileTimes->bindTime != std::chrono::steady_clock::duration::zero()) {
    table.add("Bind time", compileTimes->bindTime);
  }
  if (compileTimes->checkTime != std::chrono::steady_clock::duration::zero()) {
    table.add("Check time", compileTimes->checkTime);
  }
  table.add("Total time", compileTimes->totalTime);
  table.print(write);
}

}  // namespace tspp::driver

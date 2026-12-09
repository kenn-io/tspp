#include "checker/census.hpp"

#ifdef TSPP_CENSUS

#include <array>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>
#include <string>

#include "ast/sourcefile.hpp"

namespace tspp::checker::census {

namespace {

struct FileCounts {
  int64_t checkMicroseconds = 0;
  std::array<int64_t, static_cast<size_t>(Event::Count)> events{};
};

std::mutex mu;

std::map<std::string, FileCounts>& counts() {
  static auto* m = new std::map<std::string, FileCounts>();
  return *m;
}

std::string nameOf(const ast::SourceFile* file) {
  return file != nullptr ? std::string(file->fileName().asString()) : std::string("<none>");
}

}  // namespace

void record(Event event, const ast::SourceFile* file) {
  std::lock_guard lock(mu);
  counts()[nameOf(file)].events[static_cast<size_t>(event)]++;
}

void recordCheckTime(const ast::SourceFile* file, int64_t microseconds) {
  std::lock_guard lock(mu);
  counts()[nameOf(file)].checkMicroseconds += microseconds;
}

bool reverseIdTies() {
  static const bool reversed = std::getenv("TSPP_REVERSE_ID_TIES") != nullptr;
  return reversed;
}

void writeReport() {
  const char* path = std::getenv("TSPP_CENSUS_OUT");
  if (path == nullptr || *path == '\0') {
    return;
  }
  std::FILE* out = std::fopen(path, "w");
  if (out == nullptr) {
    return;
  }
  std::lock_guard lock(mu);
  std::fputs(
      "file\tcheck_us\ttype_id_tie\tsymbol_id_tie\tnesting_id_test\tinstantiation_limit\tconditional_depth\tunion_too_"
      "complex\trelation_complexity\trelation_depth\tflow_depth\tresolution_cycle\tvariance_restart\tcross_file_"
      "deferral\n",
      out);
  for (const auto& [name, c] : counts()) {
    std::fprintf(out, "%s\t%lld", name.c_str(), static_cast<long long>(c.checkMicroseconds));
    for (int64_t n : c.events) {
      std::fprintf(out, "\t%lld", static_cast<long long>(n));
    }
    std::fputc('\n', out);
  }
  std::fclose(out);
}

}  // namespace tspp::checker::census

#endif

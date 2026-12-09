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

uint64_t idTieSeed() {
  static const uint64_t seed = [] {
    const char* s = std::getenv("TSPP_ID_TIE_SEED");
    return s != nullptr ? std::strtoull(s, nullptr, 10) : 0;
  }();
  return seed;
}

uint64_t seededTieKey(uint64_t id) {
  // splitmix64 of the id mixed with the seed: a fixed permutation of ids for each seed.
  uint64_t z = id + idTieSeed() * 0x9e3779b97f4a7c15ULL;
  z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
  z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
  return z ^ (z >> 31);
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
  std::fputs("file\tcheck_us", out);
  for (const char* name : kEventNames) {
    std::fprintf(out, "\t%s", name);
  }
  std::fputc('\n', out);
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

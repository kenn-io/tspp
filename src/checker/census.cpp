#include "checker/census.hpp"

#ifdef TSPP_CENSUS

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "ast/sourcefile.hpp"

namespace tspp::checker::census {

namespace {

struct FileCounts {
  int64_t checkMicroseconds = 0;
  std::array<int64_t, static_cast<size_t>(Event::Count)> events{};
};

std::mutex mu;
std::atomic<uint64_t> nextProgramIdCounter{1};

using FileRowKey = std::pair<uint64_t, std::string>;

std::map<FileRowKey, FileCounts>& counts() {
  static auto* m = new std::map<FileRowKey, FileCounts>();
  return *m;
}

std::vector<CheckerDupStats*>& activeDupStats() {
  static auto* v = new std::vector<CheckerDupStats*>();
  return *v;
}

struct FinishedDupState {
  size_t checkers = 0;
  std::array<TableMissCounts, static_cast<size_t>(Table::Count)> tables{};
};

FinishedDupState& finishedDupStats() {
  static auto* s = new FinishedDupState();
  return *s;
}

void mergeDupStats(FinishedDupState& dst, CheckerDupStats& src) {
  if (src.snapshotMaps) {
    src.snapshotMaps(src);
  }
  dst.checkers++;
  for (size_t i = 0; i < static_cast<size_t>(Table::Count); ++i) {
    dst.tables[i].totalMisses += src.tables[i].totalMisses;
    dst.tables[i].transientMisses += src.tables[i].transientMisses;
    if (i < kFirstTypeTable) {
      dst.tables[i].astKeys.insert(src.tables[i].astKeys.begin(), src.tables[i].astKeys.end());
    }
  }
}

std::string nameOf(const ast::SourceFile* file) {
  return file != nullptr ? std::string(file->fileName().asString()) : std::string("<none>");
}

}  // namespace

bool dupEnabled() {
  static const bool enabled = [] {
    const char* path = std::getenv("TSPP_CENSUS_DUP_OUT");
    return path != nullptr && *path != '\0';
  }();
  return enabled;
}

uint64_t nextProgramId() { return nextProgramIdCounter.fetch_add(1, std::memory_order_relaxed); }

void registerDupStats(CheckerDupStats* stats) {
  if (!dupEnabled()) {
    return;
  }
  std::lock_guard lock(mu);
  activeDupStats().push_back(stats);
}

void unregisterDupStats(CheckerDupStats* stats) {
  if (!dupEnabled()) {
    return;
  }
  std::lock_guard lock(mu);
  auto& active = activeDupStats();
  if (auto it = std::ranges::find(active, stats); it != active.end()) {
    mergeDupStats(finishedDupStats(), *stats);
    active.erase(it);
  }
}

void record(Event event, uint64_t programId, const ast::SourceFile* file) {
  std::lock_guard lock(mu);
  uint64_t keyProgram = file != nullptr ? programId : 0;
  counts()[FileRowKey{keyProgram, nameOf(file)}].events[static_cast<size_t>(event)]++;
}

void recordCheckTime(uint64_t programId, const ast::SourceFile* file, int64_t microseconds) {
  std::lock_guard lock(mu);
  uint64_t keyProgram = file != nullptr ? programId : 0;
  counts()[FileRowKey{keyProgram, nameOf(file)}].checkMicroseconds += microseconds;
}

size_t countRowsForFileForTest(std::string_view fileName) {
  std::lock_guard lock(mu);
  size_t n = 0;
  for (const auto& [key, c] : counts()) {
    if (key.second == fileName) {
      ++n;
    }
  }
  return n;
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

bool useContentOrder() {
  static const bool enabled = [] {
    const char* s = std::getenv("TSPP_CONTENT_ORDER");
    return s != nullptr && *s != '\0' && *s != '0';
  }();
  return enabled;
}

bool useNestingOrder() {
  static const bool enabled = [] {
    const char* s = std::getenv("TSPP_NESTING_ORDER");
    return s != nullptr && *s != '\0' && *s != '0';
  }();
  return enabled;
}

void writeReport() {
  if (const char* path = std::getenv("TSPP_CENSUS_OUT"); path != nullptr && *path != '\0') {
    if (std::FILE* out = std::fopen(path, "w"); out != nullptr) {
      std::lock_guard lock(mu);
      std::fputs("file\tcheck_us", out);
      for (const char* name : kEventNames) {
        std::fprintf(out, "\t%s", name);
      }
      std::fputc('\n', out);
      ankerl::unordered_dense::set<uint64_t> programIds;
      for (const auto& [key, c] : counts()) {
        if (key.first != 0) {
          programIds.insert(key.first);
        }
      }
      bool multiProgram = programIds.size() > 1;
      for (const auto& [key, c] : counts()) {
        if (multiProgram && key.first != 0) {
          std::fprintf(out, "p%llu:%s\t%lld", static_cast<unsigned long long>(key.first), key.second.c_str(),
                       static_cast<long long>(c.checkMicroseconds));
        } else {
          std::fprintf(out, "%s\t%lld", key.second.c_str(), static_cast<long long>(c.checkMicroseconds));
        }
        for (int64_t n : c.events) {
          std::fprintf(out, "\t%lld", static_cast<long long>(n));
        }
        std::fputc('\n', out);
      }
      std::fclose(out);
    }
  }
  if (const char* dupPath = std::getenv("TSPP_CENSUS_DUP_OUT"); dupPath != nullptr && *dupPath != '\0') {
    if (std::FILE* out = std::fopen(dupPath, "w"); out != nullptr) {
      std::lock_guard lock(mu);
      FinishedDupState total = finishedDupStats();
      for (CheckerDupStats* stats : activeDupStats()) {
        mergeDupStats(total, *stats);
      }
      std::fputs(
          "table\tcheckers\ttotal_misses\tast_misses\ttransient_misses\tunique_ast_keys\tdup_ast_misses\tast_dup_"
          "ratio\n",
          out);
      for (size_t i = 0; i < static_cast<size_t>(Table::Count); ++i) {
        const auto& t = total.tables[i];
        int64_t astMisses = t.totalMisses - t.transientMisses;
        int64_t uniqueAst = static_cast<int64_t>(t.astKeys.size());
        int64_t dupAst = i < kFirstTypeTable ? (astMisses - uniqueAst) : 0;
        double ratio = uniqueAst > 0 ? static_cast<double>(astMisses) / static_cast<double>(uniqueAst) : 0.0;
        std::fprintf(out, "%s\t%zu\t%lld\t%lld\t%lld\t%lld\t%lld\t%.3f\n", kTableNames[i], total.checkers,
                     static_cast<long long>(t.totalMisses), static_cast<long long>(astMisses),
                     static_cast<long long>(t.transientMisses), static_cast<long long>(uniqueAst),
                     static_cast<long long>(dupAst), ratio);
      }
      std::fclose(out);
    }
  }
}

}  // namespace tspp::checker::census

#endif

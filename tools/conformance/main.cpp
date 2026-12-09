// tspp-conformance runs tsgo's compiler and conformance tests (ts-ref/tsc/testdata/tests/cases) through the ported
// test runner and compares each configuration's error baseline with tsgo's reference baseline. It prints one line
// per configuration, sorted: "PASS <suite>/<test>", "FAIL <suite>/<test>" or "SKIP <suite>/<test>: <reason>".
//
// Usage: tspp-conformance [--suite compiler|conformance] [--local <dir>] [--failures <file>] [--unported] [filter]
//   --suite <name>     run one suite (default: both)
//   --local <dir>      write each differing baseline under <dir>/<suite>/ (default: nowhere)
//   --failures <file>  write each failing configuration's failure text to <file>
//   --unported         print a ranked frequency table of unported checker functions to stderr
//   filter             run only the test files whose base name contains filter

#include <tbb/global_control.h>
#include <tbb/parallel_for.h>

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <string>
#include <unordered_map>
#include <vector>

#include "checker/census.hpp"
#include "core/cpuprofile.hpp"
#include "core/stack.hpp"
#include "testrunner/testrunner.hpp"
#include "tspath/path.hpp"

namespace {

struct Line {
  std::string text;
  std::string failure;
};

int run(int argc, char** argv) {
  std::vector<tspp::testrunner::CompilerTestType> suites = {tspp::testrunner::CompilerTestType::Regression,
                                                            tspp::testrunner::CompilerTestType::Conformance};
  std::string localRoot;
  std::string failuresPath;
  std::string filter;
  bool printUnported = false;
  for (int i = 1; i < argc; ++i) {
    std::string_view arg = argv[i];
    if (arg == "--suite" && i + 1 < argc) {
      std::string_view suite = argv[++i];
      if (suite == "compiler") {
        suites = {tspp::testrunner::CompilerTestType::Regression};
      } else if (suite == "conformance") {
        suites = {tspp::testrunner::CompilerTestType::Conformance};
      } else {
        std::fprintf(stderr, "tspp-conformance: unknown suite %s\n", argv[i]);
        return 2;
      }
    } else if (arg == "--local" && i + 1 < argc) {
      localRoot = argv[++i];
    } else if (arg == "--failures" && i + 1 < argc) {
      failuresPath = argv[++i];
    } else if (arg == "--unported") {
      printUnported = true;
    } else if (!arg.starts_with("--") && filter.empty()) {
      filter = arg;
    } else {
      std::fprintf(stderr,
                   "usage: tspp-conformance [--suite compiler|conformance] [--local <dir>] "
                   "[--failures <file>] [--unported] [filter]\n");
      return 2;
    }
  }

  struct Job {
    tspp::testrunner::CompilerTestType type;
    std::string file;
  };
  std::vector<Job> jobs;
  for (tspp::testrunner::CompilerTestType type : suites) {
    for (std::string& file : tspp::testrunner::enumerateTestFiles(type)) {
      if (filter.empty() || tspp::tspath::getBaseFileName(file).find(filter) != std::string::npos) {
        jobs.push_back(Job{type, std::move(file)});
      }
    }
  }

  std::vector<std::vector<Line>> results(jobs.size());
  tbb::parallel_for(size_t{0}, jobs.size(), [&](size_t i) {
    std::string suite(tspp::testrunner::suiteName(jobs[i].type));
    for (tspp::testrunner::CompilerTestResult& result :
         tspp::testrunner::runTest(jobs[i].type, jobs[i].file, localRoot)) {
      std::string name = suite + "/" + result.testName;
      if (!result.skipped.empty()) {
        results[i].push_back(Line{"SKIP " + name + ": " + result.skipped, ""});
      } else if (!result.failure.empty()) {
        results[i].push_back(Line{"FAIL " + name, std::move(result.failure)});
      } else {
        results[i].push_back(Line{"PASS " + name, ""});
      }
    }
  });

  std::vector<Line> lines;
  for (std::vector<Line>& fileLines : results) {
    std::ranges::move(fileLines, std::back_inserter(lines));
  }
  std::ranges::sort(lines, {}, &Line::text);
  size_t passed = 0;
  size_t failed = 0;
  size_t skipped = 0;
  size_t unportedTests = 0;
  std::unordered_map<std::string, size_t> unportedCounts;
  std::ofstream failures;
  if (!failuresPath.empty()) {
    failures.open(failuresPath, std::ios::binary);
  }
  for (const Line& line : lines) {
    std::fwrite(line.text.data(), 1, line.text.size(), stdout);
    std::fputc('\n', stdout);
    if (line.text.starts_with("PASS")) {
      passed++;
    } else if (line.text.starts_with("FAIL")) {
      failed++;
      if (line.failure.starts_with("UNPORTED: ")) {
        unportedTests++;
        if (printUnported) {
          std::string_view list = std::string_view(line.failure).substr(10);
          while (!list.empty()) {
            size_t comma = list.find(", ");
            std::string_view fn = comma == std::string_view::npos ? list : list.substr(0, comma);
            unportedCounts[std::string(fn)]++;
            list = comma == std::string_view::npos ? std::string_view{} : list.substr(comma + 2);
          }
        }
      }
      if (failures.is_open()) {
        failures << line.text << "\n" << line.failure << "\n";
      }
    } else {
      skipped++;
    }
  }
  std::fprintf(stderr, "tspp-conformance: %zu passed, %zu failed (%zu unported), %zu skipped\n", passed, failed,
               unportedTests, skipped);
  if (printUnported && !unportedCounts.empty()) {
    std::vector<std::pair<std::string, size_t>> ranked(unportedCounts.begin(), unportedCounts.end());
    std::ranges::sort(ranked, [](const auto& a, const auto& b) {
      return a.second != b.second ? a.second > b.second : a.first < b.first;
    });
    std::fprintf(stderr, "Top unported checker functions:\n");
    for (size_t i = 0; i < ranked.size() && i < 40; ++i) {
      std::fprintf(stderr, "  %6zu  %s\n", ranked[i].second, ranked[i].first.c_str());
    }
  }
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  tspp::core::ScopedCpuProfile cpuProfile;
  int status = 0;
  // Parsing recurses as deep as the input nests; every worker gets a stack as large as Go's limit.
  tbb::global_control stack(tbb::global_control::thread_stack_size, tspp::core::goMaxStackSize);
  tspp::core::callWithStack(tspp::core::goMaxStackSize, [&] { status = run(argc, argv); });
#ifdef TSPP_CENSUS
  tspp::checker::census::writeReport();
#endif
  return status;
}

// Scanner throughput on large single files. Run from the release preset:
//   build/release/bench/micro/scanner_bench
#include <benchmark/benchmark.h>

#include <fstream>
#include <iterator>
#include <string>

#include "scanner/scanner.hpp"

namespace {

std::string readSource(const char* relative) {
  std::ifstream in(std::string(TSPP_SOURCE_DIR) + "/" + relative, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

void scanFile(benchmark::State& state, const char* relative) {
  std::string text = readSource(relative);
  if (text.empty()) {
    state.SkipWithError("missing input; run scripts/ts-ref.sh setup");
    return;
  }
  tspp::scanner::Scanner s;
  for (auto _ : state) {
    s.setText(text);
    int64_t tokens = 0;
    while (s.scan() != tspp::ast::Kind::EndOfFile) {
      tokens++;
    }
    benchmark::DoNotOptimize(tokens);
  }
  state.SetBytesProcessed(static_cast<int64_t>(state.iterations()) * static_cast<int64_t>(text.size()));
}

void BM_ScanLibDom(benchmark::State& state) { scanFile(state, "ts-ref/tsc/internal/bundled/libs/lib.dom.d.ts"); }
BENCHMARK(BM_ScanLibDom);

void BM_ScanLargestCorpusFile(benchmark::State& state) {
  scanFile(state, "ts-ref/tsc/testdata/tests/cases/compiler/manyConstExports.ts");
}
BENCHMARK(BM_ScanLargestCorpusFile);

}  // namespace

BENCHMARK_MAIN();

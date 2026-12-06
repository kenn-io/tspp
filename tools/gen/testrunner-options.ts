// Generates the compiler options a compiler test may vary by (ts-ref/tsc/internal/testrunner/options_generated.go).
import { readRef, writeGenerated } from "./common.ts";

const source = "tsc/internal/testrunner/options_generated.go";
const go = readRef(source);
const block = go.match(/var compilerVaryBy = collections\.NewSetFromItems\(([^)]*)\)/);
if (!block) {
  throw new Error(`compilerVaryBy not found in ${source}`);
}
const names = [...block[1].matchAll(/"([^"]+)"/g)].map((m) => m[1]);

let body = `#include "testrunner/testrunner.hpp"

namespace tspp::testrunner {

const std::set<std::string, std::less<>>& compilerVaryBy() {
  static const std::set<std::string, std::less<>> set = {
`;
for (const name of names) {
  body += `      "${name}",\n`;
}
body += `  };
  return set;
}

}  // namespace tspp::testrunner
`;
writeGenerated("src/testrunner/options.gen.cpp", "testrunner-options.ts", source, body);

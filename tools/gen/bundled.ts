// Generates the bundled lib files' table: the names tsgo embeds (ts-ref/tsc/internal/bundled/libs_generated.go), each
// with its contents embedded with #embed from ts-ref/tsc/internal/bundled/libs (CMake passes that as --embed-dir).
import { readRef, writeGenerated } from "./common.ts";

const source = "tsc/internal/bundled/libs_generated.go";
const go = readRef(source);
const block = go.match(/var LibNames = \[\]string\{([^}]*)\}/);
if (!block) {
  throw new Error(`LibNames not found in ${source}`);
}
const names = [...block[1].matchAll(/"([^"]+)"/g)].map((m) => m[1]);

let body = `#include "bundled/bundled.hpp"

// #embed is C23 and C++26; clang and GCC accept it in C++20 as an extension, which this file's compile flags allow.

namespace tspp::bundled {

namespace {

`;
names.forEach((name, i) => {
  body += `const unsigned char lib${i}[] = {\n#embed "${name}"\n};\n`;
});
body += `
const std::array<EmbeddedLib, ${names.length}> libs = {{
`;
names.forEach((name, i) => {
  body += `    {"${name}", std::string_view(reinterpret_cast<const char*>(lib${i}), sizeof lib${i})},\n`;
});
body += `}};

}  // namespace

std::span<const EmbeddedLib> embeddedLibs() { return libs; }

}  // namespace tspp::bundled
`;
writeGenerated("src/bundled/libs.gen.cpp", "bundled.ts", source, body);

// Generates src/ast/kind.gen.{hpp,cpp} from the AST schema (ts-ref/tools/scripts/tsc/ast.json).
//
// Kind values are positions in the schema's element list, as in Go's generator. The generator also reads Go's
// kind_generated.go and fails if the two disagree, so a schema change that Go has not picked up cannot slip in.
import { readRef, writeGenerated } from "./common.ts";

interface KindElement {
  name?: string;
  comment?: string;
}

const schemaPath = "tools/scripts/tsc/ast.json";
const schema = JSON.parse(readRef(schemaPath));
const elements: KindElement[] = schema.kinds.elements.map((e: string | KindElement) =>
  typeof e === "string" ? { name: e } : e
);
const markers: { name: string; value: string }[] = schema.kinds.markers;
const names = elements.filter(e => e.name).map(e => e.name!);

// Cross-check against Go's generated enum.
const goKinds = readRef("tsc/internal/ast/kind_generated.go");
const goBlock = goKinds.slice(goKinds.indexOf("const ("), goKinds.indexOf("KindCount"));
const goNames = [...goBlock.matchAll(/^\tKind(\w+)/gm)].map(m => m[1]);
if (goNames.join(",") !== names.join(",")) {
  throw new Error("ast.json kinds differ from Go's kind_generated.go; is ts-ref at the pin?");
}

const header: string[] = [
  "#pragma once",
  "",
  "#include <cstdint>",
  "#include <string>",
  "",
  "namespace tspp::ast {",
  "",
  "enum class Kind : int16_t {",
];
let first = true;
for (const e of elements) {
  if (!e.name) {
    header.push(`  // ${e.comment}`);
    continue;
  }
  const trailing = e.comment ? `  // ${e.comment}` : "";
  header.push(`  ${e.name}${first ? " = 0" : ""},${trailing}`);
  first = false;
}
header.push("  Count,", "};", "");
for (const m of markers) {
  const value = names.includes(m.value) ? `Kind::${m.value}` : m.value;
  header.push(`inline constexpr Kind ${m.name} = ${value};`);
}
header.push(
  "",
  '// Go\'s stringer name ("KindIdentifier"), or "Kind(<n>)" for a value outside the enum.',
  "std::string kindName(Kind kind);",
  "",
  "}  // namespace tspp::ast",
  "",
);

const source: string[] = [
  '#include "ast/kind.gen.hpp"',
  "",
  "#include <array>",
  "#include <string_view>",
  "",
  "namespace tspp::ast {",
  "",
  "namespace {",
  "",
  `constexpr std::array<std::string_view, ${names.length}> kindNames = {`,
  ...names.map(n => `    "Kind${n}",`),
  "};",
  "",
  "}  // namespace",
  "",
  "std::string kindName(Kind kind) {",
  "  auto index = static_cast<int>(kind);",
  "  if (index < 0 || index >= static_cast<int>(kindNames.size())) {",
  '    return "Kind(" + std::to_string(index) + ")";',
  "  }",
  "  return std::string(kindNames[static_cast<size_t>(index)]);",
  "}",
  "",
  "}  // namespace tspp::ast",
  "",
];

writeGenerated("src/ast/kind.gen.hpp", "ast-kinds.ts", schemaPath, header.join("\n"));
writeGenerated("src/ast/kind.gen.cpp", "ast-kinds.ts", schemaPath, source.join("\n"));

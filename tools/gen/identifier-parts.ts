// Generates src/stringutil/identifier_parts.gen.cpp from Go's identifier range tables.
import { readRef, writeGenerated } from "./common.ts";

const source = "tsc/internal/stringutil/identifier_parts_generated.go";
const text = readRef(source);

function tableRanges(name: string): string[] {
  const start = text.indexOf(`var ${name} = &unicode.RangeTable{`);
  if (start < 0) throw new Error(`table ${name} not found`);
  const end = text.indexOf("\n}\n", start);
  const body = text.slice(start, end);
  const ranges = [...body.matchAll(/\{(0x[0-9A-Fa-f]+), (0x[0-9A-Fa-f]+), (\d+)\}/g)];
  if (ranges.length === 0) throw new Error(`table ${name} is empty`);
  return ranges.map(([, lo, hi, stride]) => `    {${lo}, ${hi}, ${stride}},`);
}

function emitTable(name: string): string {
  return [
    `constexpr UnicodeRange ${name}Ranges[] = {`,
    ...tableRanges(name),
    "};",
    "",
  ].join("\n");
}

const names = ["unicodeESNextIdentifierStart", "unicodeESNextIdentifierPart"];
const body = [
  '#include "stringutil/identifier_parts.hpp"',
  "",
  "namespace tspp::stringutil {",
  "",
  "namespace {",
  "",
  ...names.map(emitTable),
  "}  // namespace",
  "",
  ...names.map(n => `const std::span<const UnicodeRange> ${n} = ${n}Ranges;`),
  "",
  "}  // namespace tspp::stringutil",
  "",
].join("\n");

writeGenerated("src/stringutil/identifier_parts.gen.cpp", "identifier-parts.ts", source, body);

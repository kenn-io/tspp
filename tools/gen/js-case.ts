// Generates src/stringutil/js_case.gen.cpp from Go's JavaScript casing tables.
import { readRef, writeGenerated } from "./common.ts";

const source = "tsc/internal/stringutil/js_case_generated.go";
const text = readRef(source);

// A Go interpreted string literal of \uXXXX and \UXXXXXXXX escapes, as C++ text of UTF-8 \x escapes.
function cppString(goLiteral: string): string {
  let decoded = "";
  for (let i = 0; i < goLiteral.length; ) {
    const match = /^\\(?:u([0-9A-Fa-f]{4})|U([0-9A-Fa-f]{8}))/.exec(goLiteral.slice(i));
    if (!match) throw new Error(`unexpected string literal ${goLiteral}`);
    decoded += String.fromCodePoint(parseInt(match[1] ?? match[2], 16));
    i += match[0].length;
  }
  const bytes = [...Buffer.from(decoded, "utf8")];
  return `"${bytes.map(b => "\\x" + b.toString(16).toUpperCase().padStart(2, "0")).join("")}"`;
}

function mappings(): string[] {
  const entry =
    /^\t(0x[0-9A-F]+):\s+\{lower: "([^"]*)", upper: "([^"]*)"(?:, conditionalLower: "([^"]*)")?, condition: specialCasingCondition(None|FinalSigma)\},$/gm;
  const rows = [...text.matchAll(entry)].map(([, rune, lower, upper, conditional, condition]) => ({
    rune: parseInt(rune, 16),
    line:
      `    {${rune}, ${cppString(lower)}, ${cppString(upper)}, ` +
      `${conditional === undefined ? '""' : cppString(conditional)}, SpecialCasingCondition::${condition}},`,
  }));
  const declared = text.match(/^\t0x[0-9A-F]+:/gm)?.length ?? 0;
  if (rows.length === 0 || rows.length !== declared) throw new Error(`parsed ${rows.length} of ${declared} mappings`);
  rows.sort((a, b) => a.rune - b.rune);
  return rows.map(r => r.line);
}

function tableRanges(name: string): string[] {
  const start = text.indexOf(`var ${name} = &unicode.RangeTable{`);
  if (start < 0) throw new Error(`table ${name} not found`);
  const end = text.indexOf("\n}\n", start);
  const ranges = [...text.slice(start, end).matchAll(/\{(0x[0-9A-Fa-f]+), (0x[0-9A-Fa-f]+), (\d+)\}/g)];
  if (ranges.length === 0) throw new Error(`table ${name} is empty`);
  return ranges.map(([, lo, hi, stride]) => `    {${lo}, ${hi}, ${stride}},`);
}

const tables = ["unicodeCasedRanges", "unicodeCaseIgnorableRanges"];
const body = [
  '#include "stringutil/js_case.hpp"',
  "",
  "namespace tspp::stringutil {",
  "",
  "namespace {",
  "",
  "constexpr SpecialCasingMapping specialCasingMappingsTable[] = {",
  ...mappings(),
  "};",
  "",
  ...tables.flatMap(name => [`constexpr UnicodeRange ${name}Table[] = {`, ...tableRanges(name), "};", ""]),
  "}  // namespace",
  "",
  "const std::span<const SpecialCasingMapping> specialCasingMappings = specialCasingMappingsTable;",
  ...tables.map(name => `const std::span<const UnicodeRange> ${name} = ${name}Table;`),
  "",
  "}  // namespace tspp::stringutil",
  "",
].join("\n");

writeGenerated("src/stringutil/js_case.gen.cpp", "js-case.ts", source, body);

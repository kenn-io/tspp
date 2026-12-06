// Generates src/scanner/unicodeproperties.gen.cpp from Go's scanner/unicodeproperties.go: the Unicode property
// names and values that regular expression literals may use in \p{...}.
import { readRef, writeGenerated } from "./common.ts";

const source = "tsc/internal/scanner/unicodeproperties.go";
const text = readRef(source);

function block(start: string): string {
  const i = text.indexOf(start);
  if (i < 0) throw new Error(`${start} not found`);
  const end = text.indexOf("\n)\n", i) >= 0 && text.indexOf("\n)\n", i) < text.indexOf("\n}\n", i)
    ? text.indexOf("\n)\n", i)
    : text.indexOf("\n}\n", i);
  return text.slice(i, end);
}
function strings(body: string): string[] {
  return [...body.matchAll(/"([^"]*)"/g)].map(m => m[1]);
}

const nonBinary = [...block("var nonBinaryUnicodeProperties").matchAll(/"([^"]+)":\s*"([^"]+)"/g)].map(m => [m[1], m[2]]);
const binary = strings(block("var binaryUnicodeProperties"));
const ofStrings = strings(block("var binaryUnicodePropertiesOfStrings"));
const scripts = strings(block("var scriptValues"));
const valuesBlock = block("var valuesOfNonBinaryUnicodeProperties");
const gcStart = valuesBlock.indexOf('"General_Category": collections.NewSetFromItems(');
const generalCategory = strings(valuesBlock.slice(gcStart + '"General_Category":'.length, valuesBlock.indexOf("),", gcStart)));
if (!valuesBlock.includes('"Script": scriptValues') || !valuesBlock.includes('"Script_Extensions": scriptValues')) {
  throw new Error("valuesOfNonBinaryUnicodeProperties changed shape; update the generator");
}

const sorted = (xs: string[]) => [...new Set(xs)].sort();
const list = (name: string, xs: string[]) => [
  `constexpr std::string_view ${name}Items[] = {`,
  ...sorted(xs).map(x => `    "${x}",`),
  "};",
  "",
];

const body = [
  '#include "scanner/unicodeproperties.hpp"',
  "",
  "namespace tspp::scanner {",
  "",
  "namespace {",
  "",
  "constexpr UnicodePropertyAlias nonBinaryUnicodePropertyItems[] = {",
  ...nonBinary.sort((a, b) => (a[0] < b[0] ? -1 : 1)).map(([k, v]) => `    {"${k}", "${v}"},`),
  "};",
  "",
  ...list("binaryUnicodeProperties", binary),
  ...list("binaryUnicodePropertiesOfStrings", ofStrings),
  ...list("scriptValues", scripts),
  ...list("generalCategoryValues", generalCategory),
  "}  // namespace",
  "",
  "const std::span<const UnicodePropertyAlias> nonBinaryUnicodeProperties = nonBinaryUnicodePropertyItems;",
  "const SortedStrings binaryUnicodeProperties{binaryUnicodePropertiesItems};",
  "const SortedStrings binaryUnicodePropertiesOfStrings{binaryUnicodePropertiesOfStringsItems};",
  "const SortedStrings scriptValues{scriptValuesItems};",
  "const SortedStrings generalCategoryValues{generalCategoryValuesItems};",
  "",
  "}  // namespace tspp::scanner",
  "",
];
writeGenerated("src/scanner/unicodeproperties.gen.cpp", "unicode-properties.ts", source, body.join("\n"));

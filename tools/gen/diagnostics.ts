// Generates src/diagnostics/messages.gen.{hpp,cpp} from Go's diagnostics_generated.go.
//
// Reading Go's generated file (rather than diagnosticMessages.json) reuses Go's variable names and keys exactly.
import { readRef, writeGenerated } from "./common.ts";

const source = "tsc/internal/diagnostics/diagnostics_generated.go";
const text = readRef(source);

// Decodes a Go string literal produced by %q (strconv.Quote).
function decodeGoString(quoted: string): string {
  let out = "";
  for (let i = 1; i < quoted.length - 1; i++) {
    const c = quoted[i];
    if (c !== "\\") {
      out += c;
      continue;
    }
    const e = quoted[++i];
    switch (e) {
      case "n": out += "\n"; break;
      case "t": out += "\t"; break;
      case "r": out += "\r"; break;
      case "\\": out += "\\"; break;
      case '"': out += '"'; break;
      case "'": out += "'"; break;
      case "a": out += "\x07"; break;
      case "b": out += "\b"; break;
      case "f": out += "\f"; break;
      case "v": out += "\v"; break;
      case "x": out += String.fromCodePoint(parseInt(quoted.slice(i + 1, i + 3), 16)); i += 2; break;
      case "u": out += String.fromCodePoint(parseInt(quoted.slice(i + 1, i + 5), 16)); i += 4; break;
      case "U": out += String.fromCodePoint(parseInt(quoted.slice(i + 1, i + 9), 16)); i += 8; break;
      default: throw new Error(`unknown escape \\${e} in ${quoted}`);
    }
  }
  return out;
}

// A C++ narrow string literal whose bytes are the UTF-8 encoding of s.
function cppString(s: string): string {
  let out = '"';
  for (const byte of Buffer.from(s, "utf8")) {
    if (byte === 0x22) out += '\\"';
    else if (byte === 0x5c) out += "\\\\";
    else if (byte === 0x0a) out += "\\n";
    else if (byte === 0x09) out += "\\t";
    else if (byte >= 0x20 && byte < 0x7f) out += String.fromCharCode(byte);
    else out += `\\${byte.toString(8).padStart(3, "0")}`;
  }
  return out + '"';
}

const line =
  /^var (\w+) = &Message\{code: (-?\d+), category: Category(\w+), key: ("(?:[^"\\]|\\.)*"), text: ("(?:[^"\\]|\\.)*")((?:, \w+: true)*)\}$/;
interface Msg {
  name: string;
  code: string;
  category: string;
  key: string;
  text: string;
  flags: Set<string>;
}
const messages: Msg[] = [];
for (const l of text.split("\n")) {
  if (!l.startsWith("var ") || l.startsWith("var allMessages")) continue;
  const m = l.match(line);
  if (!m) throw new Error(`unrecognized message line: ${l}`);
  const flags = new Set([...m[6].matchAll(/(\w+): true/g)].map(f => f[1]));
  messages.push({
    name: m[1],
    code: m[2],
    category: m[3],
    key: decodeGoString(m[4]),
    text: decodeGoString(m[5]),
    flags,
  });
}

const header = [
  "#pragma once",
  "",
  '#include "diagnostics/diagnostics.hpp"',
  "",
  "namespace tspp::diagnostics {",
  "",
  ...messages.map(m => `extern const Message ${m.name};`),
  "",
  `inline constexpr int messageCount = ${messages.length};`,
  "",
  "}  // namespace tspp::diagnostics",
  "",
];

const bool = (m: Msg, f: string) => (m.flags.has(f) ? "true" : "false");
const body = [
  '#include "diagnostics/messages.gen.hpp"',
  "",
  "namespace tspp::diagnostics {",
  "",
  ...messages.map(m =>
    `const Message ${m.name}{${m.code}, Category::${m.category}, ${cppString(m.key)},\n` +
    `                         ${cppString(m.text)},\n` +
    `                         ${bool(m, "reportsUnnecessary")}, ${bool(m, "elidedInCompatibilityPyramid")}, ` +
    `${bool(m, "reportsDeprecated")}};`
  ),
  "",
  "}  // namespace tspp::diagnostics",
  "",
];

writeGenerated("src/diagnostics/messages.gen.hpp", "diagnostics.ts", source, header.join("\n"));
writeGenerated("src/diagnostics/messages.gen.cpp", "diagnostics.ts", source, body.join("\n"));

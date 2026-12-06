// Generates C++ enum classes from Go flag and enum constant blocks, e.g.
//
//   type NodeFlags uint32                       enum class NodeFlags : uint32_t {
//   const (                                       None = 0,
//     NodeFlagsNone NodeFlags = 0          =>     Let = 1 << 0,  // Variable declaration
//     NodeFlagsLet  NodeFlags = 1 << 0 // ...     ...
//                                               };
//                                               TSPP_BITMASK(NodeFlags)
//
// Constant names lose their type-name prefix, Go's `&^` and unary `^` become `& ~` and `~`, and `iota` counts as in
// Go. Each entry of `enums` lists the Go file, the types to translate and the generated header.
import { readRef, writeGenerated } from "./common.ts";

interface EnumSpec {
  type: string;
  bitmask: boolean;
  prefix?: string;  // constant-name prefix, if not the type name (Tristate's constants are TSUnknown, TSFalse, ...)
}

interface FileSpec {
  go: string;
  out: string;
  namespace: string;
  enums: EnumSpec[];
}

const files: FileSpec[] = [
  {
    go: "tsc/internal/core/scriptkind.go",
    out: "src/core/scriptkind.gen.hpp",
    namespace: "tspp::core",
    enums: [{ type: "ScriptKind", bitmask: false }],
  },
  {
    go: "tsc/internal/core/tristate.go",
    out: "src/core/tristate.gen.hpp",
    namespace: "tspp::core",
    enums: [{ type: "Tristate", bitmask: false, prefix: "TS" }],
  },
  {
    go: "tsc/internal/core/options_generated.go",
    out: "src/core/modulekind.gen.hpp",
    namespace: "tspp::core",
    enums: [{ type: "ModuleKind", bitmask: false }],
  },
  {
    go: "tsc/internal/ast/nodeflags.go",
    out: "src/ast/nodeflags.gen.hpp",
    namespace: "tspp::ast",
    enums: [{ type: "NodeFlags", bitmask: true }],
  },
  {
    go: "tsc/internal/ast/modifierflags.go",
    out: "src/ast/modifierflags.gen.hpp",
    namespace: "tspp::ast",
    enums: [{ type: "ModifierFlags", bitmask: true }],
  },
  {
    go: "tsc/internal/ast/symbolflags.go",
    out: "src/ast/symbolflags.gen.hpp",
    namespace: "tspp::ast",
    enums: [{ type: "SymbolFlags", bitmask: true }],
  },
  {
    go: "tsc/internal/ast/checkflags.go",
    out: "src/ast/checkflags.gen.hpp",
    namespace: "tspp::ast",
    enums: [{ type: "CheckFlags", bitmask: true }],
  },
  {
    go: "tsc/internal/ast/flow.go",
    out: "src/ast/flowflags.gen.hpp",
    namespace: "tspp::ast",
    enums: [{ type: "FlowFlags", bitmask: true }],
  },
  {
    go: "tsc/internal/ast/functionflags.go",
    out: "src/ast/functionflags.gen.hpp",
    namespace: "tspp::ast",
    enums: [{ type: "FunctionFlags", bitmask: true }],
  },
];

const goToCppUnderlying: Record<string, string> = {
  uint8: "uint8_t",
  byte: "uint8_t",
  uint16: "uint16_t",
  uint32: "uint32_t",
  uint64: "uint64_t",
  int8: "int8_t",
  int16: "int16_t",
  int32: "int32_t",
  int64: "int64_t",
  int: "int32_t",
};

function translateExpr(expr: string, prefix: string): string {
  // Go's << binds tighter than + and -, C++'s looser: parenthesize shifts that sit next to other operators.
  if (/<</.test(expr) && /[-+]/.test(expr.replace(/\w+\s*<<\s*\w+/g, ""))) {
    expr = expr.replace(/(\w+)\s*<<\s*(\w+)/g, "($1 << $2)");
  }
  return expr
    .replace(/&\^/g, "& ~")
    .replace(/\^(?=\s*[A-Za-z(])/g, "~")
    .replace(new RegExp(`\\b${prefix}(\\w+)`, "g"), "$1");
}

function translateEnum(text: string, spec: EnumSpec): string {
  const typeDecl = text.match(new RegExp(`^type ${spec.type} (\\w+)$`, "m"));
  if (!typeDecl) throw new Error(`type ${spec.type} not found`);
  const underlying = goToCppUnderlying[typeDecl[1]];
  if (!underlying) throw new Error(`unsupported underlying type ${typeDecl[1]}`);

  // The const block that declares the first constant of this type.
  const blocks = [...text.matchAll(/^const \(\n([\s\S]*?)^\)/gm)].map(m => m[1]);
  const prefix = spec.prefix ?? spec.type;
  const block = blocks.find(b => new RegExp(`^\\t${prefix}\\w*\\s+${spec.type}\\b`, "m").test(b));
  if (!block) throw new Error(`const block for ${spec.type} not found`);

  const lines: string[] = [`enum class ${spec.type} : ${underlying} {`];
  let iotaExpr: string | undefined;
  let iota = 0;
  for (const raw of block.split("\n")) {
    const line = raw.trim();
    if (line === "") {
      lines.push("");
      continue;
    }
    if (line.startsWith("//")) {
      lines.push(`  ${line}`);
      continue;
    }
    const m = line.match(new RegExp(`^${prefix}(\\w+)(?:\\s+${spec.type})?(?:\\s*=\\s*([^/]*?))?\\s*(//.*)?$`));
    if (!m) throw new Error(`unrecognized constant line in ${spec.type}: ${line}`);
    const [, name, valueExpr, comment] = m;
    let value: string;
    if (valueExpr !== undefined) {
      if (/\biota\b/.test(valueExpr)) iotaExpr = valueExpr;
      else iotaExpr = undefined;
      value = translateExpr(valueExpr.replace(/\biota\b/g, String(iota)), prefix);
    } else {
      if (iotaExpr === undefined) throw new Error(`implicit value without iota in ${spec.type}: ${line}`);
      value = translateExpr(iotaExpr.replace(/\biota\b/g, String(iota)), prefix);
    }
    iota++;
    lines.push(`  ${name} = ${value},${comment ? `  ${comment}` : ""}`);
  }
  lines.push("};");
  if (spec.bitmask) lines.push(`TSPP_BITMASK(${spec.type})`);
  return lines.join("\n");
}

for (const file of files) {
  const text = readRef(file.go);
  const body = [
    "#pragma once",
    "",
    "#include <cstdint>",
    "",
    '#include "core/flags.hpp"',
    "",
    `namespace ${file.namespace} {`,
    "",
    ...file.enums.map(e => translateEnum(text, e) + "\n"),
    `}  // namespace ${file.namespace}`,
    "",
  ].join("\n");
  writeGenerated(file.out, "go-enums.ts", file.go, body);
}

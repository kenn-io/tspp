// Generates the AST oracle's per-node field dumpers from tsgo's AST schema, once in Go (the oracle) and once in C++
// (tspp-dump), so both print every schema member of every node in the same order and format. Outputs:
//
//   tools/oracle/parse/fields.gen.go   func dumpFields(d *dumper, n *ast.Node)
//   tools/dump/astdump.gen.cpp         void dumpFields(AstDumper& d, ast::Node* n)
//
// The dumpers call one method per member category: str, boolean, kind, hex, node, nodeList, modifiers and nodes.
// SourceFile is hand-written in tsgo and is dumped by hand on both sides.
import * as path from "node:path";
import { pathToFileURL } from "node:url";
import { fieldName } from "./ast-names.ts";
import { tsRef, writeGenerated } from "./common.ts";

const schemaModule = await import(pathToFileURL(path.join(tsRef, "tools/scripts/tsc/schema.ts")).href);
const api = schemaModule.api;
type NodeType = any;
type MemberInfo = any;

const source = "tools/scripts/tsc/ast.json";
const generator = "ast-dump.ts";

// Each kind belongs to the last node type that lists it, as in ast-nodes.ts.
function canonicalNodesByKind(): Map<NodeType, any[]> {
  const nodeByKind = new Map<string, { node: NodeType; kind: any }>();
  for (const node of api.nodes()) {
    for (const kind of node.allKinds()) nodeByKind.set(kind.formatGoConstant(), { node, kind });
  }
  const kindsByNode = new Map<NodeType, any[]>();
  for (const { node, kind } of nodeByKind.values()) {
    const kinds = kindsByNode.get(node);
    if (kinds) kinds.push(kind);
    else kindsByNode.set(node, [kind]);
  }
  return kindsByNode;
}

type Category = "str" | "boolean" | "kind" | "hex" | "node" | "nodeList" | "modifiers" | "nodes" | "text";

function category(m: MemberInfo): Category | undefined {
  const t = m.type;
  if (t.kind === "primitive") {
    switch (t.name) {
      case "string":
        return "str";
      case "bool":
        return "boolean";
      case "TokenFlags":
        return "hex";
      default:
        return undefined;  // NodeFlags members fold into the node's flags; `any` is synthetic-only
    }
  }
  if (t.kind === "list") {
    if (t.listKind === "ModifierList") return "modifiers";
    if (t.listKind === "NodeList") return "nodeList";
    return t.elementType.kind === "primitive" ? "text" : "nodes";
  }
  if (t.baseKind() === "kind") return "kind";
  return "node";
}

function dumpedMembers(node: NodeType): { m: MemberInfo; cat: Category }[] {
  const result: { m: MemberInfo; cat: Category }[] = [];
  for (const m of node.members.filter((x: MemberInfo) => !x.noFactory)) {
    if (m.isKindParam()) continue;
    const cat = category(m);
    if (cat) result.push({ m, cat });
  }
  return result;
}

const kindsByNode = canonicalNodesByKind();

function goAccess(m: MemberInfo, cat: Category): string {
  if (cat === "text") return "n.Text()";
  if (m.name === "modifiers") return "n.Modifiers()";
  if (m.name === "name") return "x.Name()";
  return `x.${m.name}`;
}

function goCall(m: MemberInfo, cat: Category): string {
  const value = goAccess(m, cat);
  switch (cat) {
    case "text":
      return `d.str("${m.name}", ${value})`;
    case "hex":
      return `d.hex("${m.name}", int64(${value}))`;
    case "node":
    case "nodeList":
    case "modifiers":
    case "nodes":
      return `d.${cat}("${m.name}", ${value}, n)`;
    default:
      return `d.${cat}("${m.name}", ${value})`;
  }
}

function cppCall(m: MemberInfo, cat: Category): string {
  const value = cat === "text" ? "n->textString()" : `x->${fieldName(m)}`;
  switch (cat) {
    case "text":
      return `d.str("${m.name}", ${value});`;
    case "hex":
      return `d.hex("${m.name}", static_cast<int64_t>(${value}));`;
    case "node":
    case "nodeList":
    case "modifiers":
    case "nodes":
      return `d.${cat}("${m.name}", ${value}, n);`;
    default:
      return `d.${cat}("${m.name}", ${value});`;
  }
}

function goFile(): string {
  const lines = [
    "package main",
    "",
    'import "github.com/microsoft/TypeScript/tsc/internal/ast"',
    "",
    "func dumpFields(d *dumper, n *ast.Node) {",
    "\tswitch n.Kind {",
  ];
  for (const [node, kinds] of kindsByNode) {
    if (node.handWritten) continue;
    const members = dumpedMembers(node);
    if (members.length === 0) continue;
    lines.push(`\tcase ${kinds.map((k: any) => `ast.${k.formatGoConstant()}`).join(", ")}:`);
    if (members.some(({ m, cat }) => goAccess(m, cat).startsWith("x."))) lines.push(`\t\tx := n.As${node.name}()`);
    for (const { m, cat } of members) lines.push(`\t\t${goCall(m, cat)}`);
  }
  lines.push("\t}", "}", "");
  return lines.join("\n");
}

function cppFile(): string {
  const lines = [
    '#include "astdump.hpp"',
    "",
    "namespace tspp::dump {",
    "",
    "using ast::Kind;",
    "",
    "void dumpFields(AstDumper& d, ast::Node* n) {",
    "  switch (n->kind) {",
  ];
  for (const [node, kinds] of kindsByNode) {
    if (node.handWritten) continue;
    const members = dumpedMembers(node);
    if (members.length === 0) continue;
    for (const k of kinds) lines.push(`    case Kind::${k.formatGoConstant().replace(/^Kind/, "")}:`);
    lines.push("    {");
    if (members.some(({ cat }) => cat !== "text")) lines.push(`      auto* x = n->as${node.name}();`);
    for (const { m, cat } of members) lines.push(`      ${cppCall(m, cat)}`);
    lines.push("      break;", "    }");
  }
  lines.push("    default:", "      break;", "  }", "}", "", "}  // namespace tspp::dump", "");
  return lines.join("\n");
}

writeGenerated("tools/oracle/parse/fields.gen.go", generator, source, goFile());
writeGenerated("tools/dump/astdump.gen.cpp", generator, source, cppFile());

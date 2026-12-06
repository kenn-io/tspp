// Generates the C++ AST from tsgo's AST schema (ts-ref/tools/scripts/tsc/ast.json), reusing tsgo's schema module
// so that base resolution, inherited members and kind aliases mean exactly what they mean to tsgo's Go generator
// (tools/scripts/tsc/generate-go-ast.ts). Outputs:
//
//   src/ast/forward.gen.hpp        forward declarations of every base and node struct
//   src/ast/nodes.gen.hpp          type aliases, base structs and node structs
//   src/ast/node_methods.gen.inc   declarations spliced into struct Node (casts and kind-dispatched accessors)
//   src/ast/factory_methods.gen.inc declarations spliced into class NodeFactory
//   src/ast/casts.gen.hpp          inline casts, is* guards and kind-alias guards
//   src/ast/ast.gen.cpp            factories, forEachChild, clone and accessor dispatch
//
// Needs `scripts/ts-ref.sh gen-deps` (the schema module imports tinyexec).
import * as path from "node:path";
import { pathToFileURL } from "node:url";
import { tsRef, writeGenerated } from "./common.ts";

const schemaModule = await import(pathToFileURL(path.join(tsRef, "tools/scripts/tsc/schema.ts")).href);
const api = schemaModule.api;
type NodeType = any;
type MemberInfo = any;
type Type = any;

const source = "tools/scripts/tsc/ast.json";
const generator = "ast-nodes.ts";

const cppKeywords = new Set([
  "alignas", "alignof", "and", "asm", "auto", "bool", "break", "case", "catch", "char", "class", "concept", "const",
  "consteval", "constexpr", "constinit", "continue", "decltype", "default", "delete", "do", "double", "else", "enum",
  "explicit", "export", "extern", "false", "float", "for", "friend", "goto", "if", "inline", "int", "long", "mutable",
  "namespace", "new", "noexcept", "not", "nullptr", "operator", "or", "private", "protected", "public", "register",
  "requires", "return", "short", "signed", "sizeof", "static", "struct", "switch", "template", "this", "throw",
  "true", "try", "typedef", "typeid", "typename", "union", "unsigned", "using", "virtual", "void", "volatile",
  "while", "xor",
]);

// Lowercases a leading initialism as well: JSDocPropertyTags becomes jsDocPropertyTags, IsArrayType isArrayType.
function lowerFirst(s: string): string {
  const run = /^[A-Z]+/.exec(s)?.[0] ?? "";
  if (run.length <= 1 || run.length === s.length) return s.charAt(0).toLowerCase() + s.slice(1);
  const keep = /[a-z]/.test(s.charAt(run.length)) ? run.length - 1 : run.length;
  return s.slice(0, keep).toLowerCase() + s.slice(keep);
}

function escapeKeyword(name: string): string {
  return cppKeywords.has(name) ? `${name}_` : name;
}

// Go's private (lowercase) fields get a trailing underscore; exported fields become lowerCamelCase.
function isPrivateMember(m: MemberInfo): boolean {
  if (m.inherited) return !!m.inheritedField?.private || /^[a-z]/.test(m.name);
  return !!m.private || /^[a-z]/.test(m.name);
}

function fieldName(m: MemberInfo): string {
  if (/^[a-z]/.test(m.name)) return `${m.name}_`;
  return escapeKeyword(lowerFirst(m.name));
}

function paramName(m: MemberInfo): string {
  return escapeKeyword(m.goParamName());
}

// ── Types ───────────────────────────────────────────────────────────────────

const primitiveCpp: Record<string, string> = {
  string: "std::string_view",
  bool: "bool",
  NodeFlags: "NodeFlags",
  TokenFlags: "TokenFlags",
  any: "void*",
};

const goOnlyCpp: Record<string, string> = {
  "*FlowNode": "FlowNode*",
  "*Symbol": "Symbol*",
  SymbolTable: "SymbolTable*",
  "*Node": "Node*",
  "atomic.Uint32": "std::atomic<uint32_t>",
};

function cppType(m: MemberInfo): string {
  if (m.goOnly) {
    const t = goOnlyCpp[String(m.rawType)];
    if (!t) throw new Error(`no C++ type for go-only ${m.rawType}`);
    return t;
  }
  return cppTypeOf(m.type);
}

function cppTypeOf(type: Type): string {
  // Kind aliases (ImportPhaseModifierSyntaxKind) and unions of kinds are Go's Kind.
  if (type.kind !== "list" && type.baseKind() === "kind") return "Kind";
  switch (type.kind) {
    case "primitive": {
      const t = primitiveCpp[type.name];
      if (!t) throw new Error(`no C++ type for primitive ${type.name}`);
      return t;
    }
    case "list":
      if (type.listKind === "raw") {
        if (type.elementType.kind === "primitive" && type.elementType.name === "string") {
          return "std::span<const std::string_view>";
        }
        return "std::span<Node* const>";
      }
      if (type.listKind === "ModifierList") return "ModifierList*";
      return "NodeList*";
    case "kind":
      return "Kind";
    case "union":
      // Go's UnionType.formatGoReference: a union of kinds alone is a Kind.
      if (type.types.every((t: Type) => t.baseKind() === "kind")) return "Kind";
      return "Node*";
    default:
      // node, alias, union and type-parameter types are all *Node in Go.
      return "Node*";
  }
}

function isStringType(type: Type): boolean {
  return type.kind === "primitive" && type.name === "string";
}

function isStringListType(type: Type): boolean {
  return type.kind === "list" && type.listKind === "raw" && type.elementType.kind === "primitive" &&
    type.elementType.name === "string";
}

function isRawNodeListType(type: Type): boolean {
  return type.kind === "list" && type.listKind === "raw" && !isStringListType(type);
}

function isNodeFlagsMember(m: MemberInfo): boolean {
  return m.type.kind === "primitive" && m.type.name === "NodeFlags";
}

function schemaMembers(node: NodeType): MemberInfo[] {
  return node.members.filter((m: MemberInfo) => !m.noFactory);
}

function hasTextContent(node: NodeType): boolean {
  if (node.members.length === 0) return false;
  return schemaMembers(node).some((m: MemberInfo) => isStringType(m.type) || isStringListType(m.type));
}

function kindConst(kind: any): string {
  return `Kind::${kind.formatGoConstant().replace(/^Kind/, "")}`;
}

// A bitmask in the schema is written with Go names (TokenFlagsNumericLiteralFlags, NodeFlagsOptionalChain).
function bitmaskCpp(mask: string): string {
  const m = mask.match(/^(TokenFlags|NodeFlags)(\w+)$/);
  if (!m) throw new Error(`unrecognized bitmask ${mask}`);
  return `${m[1]}::${m[2]}`;
}

// ── Structure (mirrors generate-go-ast.ts) ──────────────────────────────────

const HAND_WRITTEN_BASES = new Set(["NodeBase"]);

function isInheritedDeclarationMarker(base: NodeType | undefined): boolean {
  return !!base && base.fields.length === 0 && base.extendsKeys.length === 1 &&
    base.extendsKeys[0] === "DeclarationBase";
}

function isZeroSizeBase(key: string): boolean {
  const base = api.getBase(key);
  return !!base && base.fields.length === 0 && (base.extendsKeys.length === 0 || isInheritedDeclarationMarker(base));
}

function expandGoExtends(extendsKeys: string[]): string[] {
  const result: string[] = [];
  const seen = new Set<string>();
  for (const key of extendsKeys) {
    const base = api.getBase(key);
    const keys = isInheritedDeclarationMarker(base) ? [key, ...(base?.extendsKeys ?? [])] : [key];
    for (const expanded of keys) {
      if (!seen.has(expanded)) {
        seen.add(expanded);
        result.push(expanded);
      }
    }
  }
  return result;
}

function containsNodeBase(key: string): boolean {
  if (key === "NodeBase") return true;
  return baseEmbeds(api.getBase(key)).some(containsNodeBase);
}

function baseEmbeds(base: NodeType | undefined): string[] {
  return base && !isInheritedDeclarationMarker(base) ? cppBases(base.extendsKeys) : [];
}

// C++ base list: the base that contains NodeBase first (so Node sits at offset zero), then the rest in schema order.
function cppBases(extendsKeys: string[]): string[] {
  const keys = expandGoExtends(extendsKeys);
  const nodeBase = keys.filter(containsNodeBase);
  return [...nodeBase, ...keys.filter(k => !containsNodeBase(k))];
}

function canonicalNodesByKind(): Map<NodeType, any[]> {
  const nodeByKind = new Map<string, { node: NodeType; kind: any }>();
  for (const node of api.nodes()) {
    for (const kind of node.allKinds()) {
      nodeByKind.set(kind.formatGoConstant(), { node, kind });
    }
  }
  const kindsByNode = new Map<NodeType, any[]>();
  for (const { node, kind } of nodeByKind.values()) {
    const kinds = kindsByNode.get(node);
    if (kinds) kinds.push(kind);
    else kindsByNode.set(node, [kind]);
  }
  return kindsByNode;
}

const kindsByNode = canonicalNodesByKind();

function kindCases(node: NodeType): string {
  return (kindsByNode.get(node) ?? []).map(k => `case ${kindConst(k)}:`).join("\n");
}

function kindCheckExpr(node: NodeType, expr: string): string {
  const kinds = kindsByNode.get(node) ?? [];
  if (kinds.length === 1) return `${expr} == ${kindConst(kinds[0])}`;
  if (kinds.length === 0) return "false";
  return `isKindOf${node.name}(${expr})`;
}

// ── nodes.gen.hpp ───────────────────────────────────────────────────────────

function emitField(lines: string[], m: MemberInfo) {
  const comment = m.optional ? "  // Optional" : "";
  lines.push(`  ${cppType(m)} ${fieldName(m)}{};${comment}`);
}

// Field names a base struct contributes, through its own bases too.
function fieldsVia(key: string): string[] {
  const base = api.getBase(key);
  if (!base) return [];
  const own = base.fields.filter((f: MemberInfo) => !f.noGo).map(fieldName);
  return [...own, ...baseEmbeds(base).flatMap(fieldsVia)];
}

// Node declares accessors such as text(), type() and statements() (node.hpp), and Go's mixin bases declare fields of
// the same names. A struct that derives from both would find the name in two bases, so it pulls the mixin's field
// forward, as Go's field promotion does.
function promotedFields(bases: string[], fields: MemberInfo[]): string[] {
  if (!bases.some(containsNodeBase)) return [];
  const own = new Set(fields.map(fieldName));
  const lines: string[] = [];
  for (const key of bases) {
    if (containsNodeBase(key)) continue;
    for (const field of fieldsVia(key)) {
      if (!own.has(field)) lines.push(`  using ${key}::${field};`);
    }
  }
  return lines;
}

function emitStruct(lines: string[], name: string, bases: string[], fields: MemberInfo[], extra: string[] = []) {
  const baseList = bases.length > 0 ? ` : ${bases.join(", ")}` : "";
  lines.push(`struct ${name}${baseList} {`);
  lines.push(...promotedFields(bases, fields));
  for (const f of fields) emitField(lines, f);
  lines.push(...extra);
  lines.push("};", "");
}

function nodesHeader(): string {
  const lines: string[] = [
    "#pragma once",
    "",
    "#include <atomic>",
    "#include <cstdint>",
    "#include <span>",
    "#include <string_view>",
    "",
    '#include "ast/node.hpp"',
    "",
    "namespace tspp::ast {",
    "",
    "// Node type aliases: Go names a node by its concrete type, but every node is a *Node.",
  ];
  for (const node of api.nodes()) lines.push(`using ${node.name}Node = Node;`);
  for (const node of api.nodes()) {
    for (const alias of node.instantiationAliases) lines.push(`using ${alias.name} = Node;`);
  }
  lines.push("", "// NodeList aliases");
  for (const alias of api.listAliases()) lines.push(`using ${alias.name} = NodeList;  // NodeList[${alias.elementTypeName}]`);
  lines.push("", "// Node union aliases");
  for (const alias of api.nodeAliases()) {
    const comment = alias.isBaseAlias && alias.baseKey ? `Node with ${alias.baseKey}` :
      alias.isUnion ? alias.unionMemberNames.join(" | ") : "";
    lines.push(`using ${alias.name} = Node;${comment ? `  // ${comment}` : ""}`);
  }
  lines.push("", "// Kind union aliases");
  for (const { name } of api.kindAliases()) lines.push(`using ${name} = Kind;`);
  lines.push("", "// Base structs", "");

  // Bases in dependency order: C++ needs a base defined before a struct derives from it.
  const emitted = new Set<string>(HAND_WRITTEN_BASES);
  const emitBase = (base: NodeType) => {
    if (emitted.has(base.key)) return;
    emitted.add(base.key);
    for (const key of baseEmbeds(base)) emitBase(api.getBase(key));
    const fields = base.fields.filter((f: MemberInfo) => !f.noGo);
    emitStruct(lines, base.key, baseEmbeds(base), fields);
  };
  for (const base of api.bases()) emitBase(base);

  lines.push("// Node structs", "");
  for (const node of api.nodes()) {
    if (node.handWritten) {
      lines.push(`struct ${node.name};  // hand-written`, "");
      continue;
    }
    const fields = node.members.filter((m: MemberInfo) => !m.inherited && !m.isKindParam() && !m.noGo);
    const extra: string[] = [];
    const nameMember = schemaMembers(node).find((m: MemberInfo) => m.name === "name");
    if (nameMember && isPrivateMember(nameMember)) {
      extra.push("  Node* name() const { return name_; }");
    }
    emitStruct(lines, node.name, cppBases(node.extendsKeys), fields, extra);
  }
  lines.push("}  // namespace tspp::ast", "");
  return lines.join("\n");
}

// ── node_methods.gen.inc / casts.gen.hpp ────────────────────────────────────

const NODE_ACCESSORS = [
  { method: "caseOrDefaultClauseData", base: "CaseOrDefaultClauseBase" },
  { method: "flowNodeData", base: "FlowNodeBase" },
  { method: "declarationData", base: "DeclarationBase" },
  { method: "exportableData", base: "ExportableBase" },
  { method: "localsContainerData", base: "LocalsContainerBase" },
  { method: "functionLikeData", base: "FunctionLikeBase" },
  { method: "classLikeData", base: "ClassLikeBase" },
  { method: "bodyData", base: "BodyBase" },
  { method: "literalLikeData", base: "LiteralLikeNodeBase" },
  { method: "templateLiteralLikeData", base: "TemplateLiteralLikeNodeBase" },
];

function transitiveBaseKeys(node: NodeType): Set<string> {
  const seen = new Set<string>();
  const visit = (n: NodeType) => {
    for (const base of n.extends) {
      if (!seen.has(base.key)) {
        seen.add(base.key);
        visit(base);
      }
    }
  };
  visit(node);
  return seen;
}

function hasMember(node: NodeType, name: string): boolean {
  return schemaMembers(node).some((m: MemberInfo) => m.name === name);
}

function nodeMethodsInc(): string {
  const lines: string[] = ["// Spliced into struct Node (src/ast/node.hpp)."];
  for (const node of api.nodes()) {
    lines.push(`${node.name}* as${node.name}();`);
    lines.push(`const ${node.name}* as${node.name}() const;`);
  }
  for (const { method, base } of NODE_ACCESSORS) lines.push(`${base}* ${method}();`);
  lines.push("Node* name() const;", "ModifierList* modifiers() const;", "void setModifiers(ModifierList* modifiers);");
  lines.push("bool forEachChild(Visitor v);", "Node* clone(NodeFactory& f);", "Node* visitEachChild(NodeVisitor& v);");
  return lines.join("\n") + "\n";
}

function castsHeader(): string {
  const lines: string[] = [
    "#pragma once",
    "",
    '#include "ast/nodes.gen.hpp"',
    '#include "ast/sourcefile.hpp"',
    '#include "core/assert.hpp"',
    "",
    "namespace tspp::ast {",
    "",
  ];
  for (const node of api.nodes()) {
    const kinds = kindsByNode.get(node) ?? [];
    if (kinds.length > 1) {
      lines.push(`constexpr bool isKindOf${node.name}(Kind kind) {`, "  switch (kind) {");
      for (const k of kinds) lines.push(`    case ${kindConst(k)}:`);
      lines.push("      return true;", "    default:", "      return false;", "  }", "}", "");
    }
    lines.push(
      `inline ${node.name}* Node::as${node.name}() {`,
      `  TSPP_ASSERT(${kindCheckExpr(node, "kind")}, "Invalid node cast to ${node.name}");`,
      `  return static_cast<${node.name}*>(this);`,
      "}",
      `inline const ${node.name}* Node::as${node.name}() const {`,
      `  TSPP_ASSERT(${kindCheckExpr(node, "kind")}, "Invalid node cast to ${node.name}");`,
      `  return static_cast<const ${node.name}*>(this);`,
      "}",
      "",
    );
  }
  lines.push("// Is* guards", "");
  for (const node of api.nodes()) {
    const kindTypes = node.kindTypes();
    if (node.kindType.kind === "typeParameter") {
      lines.push(`inline bool is${node.name}(const Node* node) {`, "  switch (node->kind) {");
      for (const k of kindTypes) lines.push(`    case ${kindConst(k)}:`);
      lines.push("      return true;", "    default:", "      return false;", "  }", "}", "");
      continue;
    }
    if (node.isMultiKind()) {
      for (const k of kindTypes) {
        lines.push(`inline bool is${k.name}(const Node* node) { return node->kind == ${kindConst(k)}; }`);
      }
      lines.push("");
      continue;
    }
    lines.push(`inline bool is${node.name}(const Node* node) { return node->kind == Kind::${node.syntaxKindName}; }`);
    for (const alias of node.kindAliases) {
      lines.push(`inline bool is${alias}(const Node* node) { return node->kind == Kind::${alias}; }`);
    }
  }
  lines.push("", "// Kind alias guards", "");
  const skipGuards = new Set(["isJSDocKind"]);
  for (const guard of api.kindGuards()) {
    const name = schemaModule.kindGuardName(guard.aliasName).replace(/^is/, "is");
    if (skipGuards.has(name)) continue;
    if (guard.type === "range") {
      const ref = (n: string) => (api.hasKindElement(n) ? `Kind::${n}` : n);
      lines.push(`constexpr bool ${name}(Kind kind) { return kind >= ${ref(guard.first)} && kind <= ${ref(guard.last)}; }`);
    } else {
      const expanded = api.expandKindAliasMembers(guard.aliasName);
      lines.push(`constexpr bool ${name}(Kind kind) {`, "  switch (kind) {");
      for (const k of expanded) lines.push(`    case ${kindConst(k)}:`);
      lines.push("      return true;", "    default:", "      return false;", "  }", "}");
    }
  }
  lines.push("", "}  // namespace tspp::ast", "");
  return lines.join("\n");
}

// ── factory_methods.gen.inc / ast.gen.cpp ───────────────────────────────────

function factoryParams(node: NodeType): string {
  return schemaMembers(node).map((m: MemberInfo) => `${m.isKindParam() ? "Kind" : cppType(m)} ${paramName(m)}`).join(", ");
}

function factoryDeclarations(): string {
  const lines: string[] = ["// Spliced into class NodeFactory (src/ast/factory.hpp)."];
  for (const node of api.nodes()) {
    if (node.handWritten) continue;
    if (node.name === "Token") {
      lines.push("Node* newToken(Kind kind);");
      continue;
    }
    lines.push(`Node* new${node.name}(${factoryParams(node)});`);
    for (const alias of node.kindAliases) lines.push(`Node* new${alias}(${factoryParams(node)});`);
    if (hasUpdate(node)) lines.push(`Node* update${node.name}(${updateParams(node)});`);
  }
  return lines.join("\n") + "\n";
}

function updateMembers(node: NodeType): MemberInfo[] {
  return schemaMembers(node).filter((m: MemberInfo) => !m.isKindParam());
}

// Go's generateUpdateFactory: leaf nodes (no child members) get no Update method.
function hasUpdate(node: NodeType): boolean {
  if (node.handWritten || node.name === "Token") return false;
  const members = updateMembers(node);
  return members.length > 0 && members.some((m: MemberInfo) => m.isChild());
}

function updateParams(node: NodeType): string {
  return [`${node.name}* node`, ...updateMembers(node).map((m: MemberInfo) => `${cppType(m)} ${paramName(m)}`)].join(", ");
}

function emitUpdate(lines: string[], node: NodeType) {
  const members = schemaMembers(node);
  const comparisons = updateMembers(node).map((m: MemberInfo) => {
    const p = paramName(m);
    const field = `node->${fieldName(m)}`;
    // Go compares raw slices with core.Same (identity), everything else with !=.
    if (m.type.kind === "list" && m.type.listKind === "raw") return `!core::same(${p}, ${field})`;
    return `${p} != ${field}`;
  });
  const newArgs = members.map((m: MemberInfo) => (m.isKindParam() ? "node->kind" : paramName(m))).join(", ");
  lines.push(`Node* NodeFactory::update${node.name}(${updateParams(node)}) {`);
  lines.push(`  if (${comparisons.join(" || ")}) {`);
  if (node.kindAliases.length > 0) {
    lines.push("    switch (node->kind) {", `      case Kind::${node.syntaxKindName}:`,
      `        return updateNode(new${node.name}(${newArgs}), node);`);
    for (const alias of node.kindAliases) {
      lines.push(`      case Kind::${alias}:`, `        return updateNode(new${alias}(${newArgs}), node);`);
    }
    lines.push("      default:", `        core::fatal("unexpected kind in Update${node.name}");`, "    }");
  } else {
    lines.push(`    return updateNode(new${node.name}(${newArgs}), node);`);
  }
  lines.push("  }", "  return node;", "}", "");
}

// Go's generateVisitEachChild.
function visitEachChildBody(node: NodeType): string[] {
  if (node.handWrittenVisitor) return [`return visitEachChild${node.name}(self, v);`];
  const body: string[] = [];
  const args = updateMembers(node).map((m: MemberInfo) => {
    const access = `self->${fieldName(m)}`;
    if (!m.isChild()) return access;
    if (m.type.kind === "list" && m.type.listKind === "raw") {
      const local = paramName(m);
      body.push(`auto ${local} = v.sameMapNodes(${access});`);
      return local;
    }
    const goVisit = m.visit ? `visit${m.visit[0].toUpperCase()}${m.visit.slice(1)}`
      : m.listKind === "ModifierList" ? "visitModifiers"
      : m.listKind === "NodeList" ? "visitNodes"
      : m.type.kind === "primitive" && m.type.name === "Token" ? "visitToken"
      : "visitNode";
    // The unexported Go helpers whose names collide with exported NodeVisitor methods (src/ast/visitor.hpp).
    const hooked = new Set(["visitNode", "visitNodes", "visitModifiers", "visitEmbeddedStatement"]);
    const visit = hooked.has(goVisit) ? `${goVisit}Hooked` : goVisit;
    const result = `v.${visit}(${access})`;
    return m.optional ? result : `requiredChild(${access}, ${result})`;
  });
  body.push(`return v.factory->update${node.name}(${["self", ...args].join(", ")});`);
  return body;
}

function emitFactory(lines: string[], funcName: string, kindName: string, node: NodeType) {
  const members = schemaMembers(node);
  const kindMember = members.find((m: MemberInfo) => m.isKindParam());
  const nodeFlagsMembers = members.filter((m: MemberInfo) => isNodeFlagsMember(m));
  lines.push(`Node* NodeFactory::${funcName}(${factoryParams(node)}) {`);
  if (kindMember) {
    lines.push(`  TSPP_ASSERT(${kindCheckExpr(node, paramName(kindMember))}, "Invalid node kind for ${node.name}");`);
  }
  if (node.name === "ArrowFunction") {
    lines.push("  if (equalsGreaterThanToken == nullptr) {", "    equalsGreaterThanToken = newToken(Kind::EqualsGreaterThanToken);", "  }");
  }
  lines.push(`  auto* data = arena_.make<${node.name}>();`);
  for (const m of members) {
    if (m.isKindParam() || isNodeFlagsMember(m)) continue;
    const p = paramName(m);
    let value = p;
    if (isStringType(m.type)) value = `internText(${p})`;
    else if (isStringListType(m.type)) value = `internTexts(${p})`;
    else if (isRawNodeListType(m.type)) value = `arena_.copyArray<Node*>(${p})`;
    else if (m.bitmask) value = `${p} & ${bitmaskCpp(m.bitmask)}`;
    lines.push(`  data->${fieldName(m)} = ${value};`);
  }
  if (hasTextContent(node)) lines.push("  textCount_++;");
  const kindArg = kindMember ? paramName(kindMember) : `Kind::${kindName}`;
  lines.push(`  Node* node = newNode(${kindArg}, data);`);
  for (const m of nodeFlagsMembers) {
    const p = paramName(m);
    lines.push(m.bitmask ? `  node->flags |= ${p} & ${bitmaskCpp(m.bitmask)};` : `  node->flags = ${p};`);
  }
  lines.push("  return node;", "}", "");
}

function emitTokenFactory(lines: string[], node: NodeType) {
  const tokenKinds = new Set(node.allKinds().map((k: any) => k.formatGoConstant()));
  lines.push("Node* NodeFactory::newToken(Kind kind) {", '  TSPP_ASSERT(isTokenKind(kind), "Invalid token kind");', "  switch (kind) {");
  for (const [canonicalNode, kinds] of kindsByNode) {
    if (canonicalNode === node) continue;
    const overlapping = kinds.filter((k: any) => tokenKinds.has(k.formatGoConstant()));
    if (overlapping.length === 0) continue;
    for (const k of overlapping) lines.push(`    case ${kindConst(k)}:`);
    lines.push(`      return newNode(kind, arena_.make<${canonicalNode.name}>());`);
  }
  lines.push("    default:", "      return newNode(kind, arena_.make<Token>());", "  }", "}", "");
}

function forEachChildBody(node: NodeType): string[] {
  if (node.handWrittenVisitor) return [`  return forEachChild${node.name}(self, v);`];
  const parts = schemaMembers(node).filter((m: MemberInfo) => m.isChild()).map((m: MemberInfo) => {
    const access = `self->${fieldName(m)}`;
    if (m.listKind === "raw") return `visitNodes(v, ${access})`;
    if (m.listKind === "ModifierList") return `visitModifiers(v, ${access})`;
    if (m.listKind === "NodeList") return `visitNodeList(v, ${access})`;
    return `visit(v, ${access})`;
  });
  return [`  return ${parts.join(" ||\n         ")};`];
}

function hasForEachChild(node: NodeType): boolean {
  if (node.handWritten) return true;
  return schemaMembers(node).some((m: MemberInfo) => m.isChild());
}

function cloneArgs(node: NodeType): string {
  return schemaMembers(node).map((m: MemberInfo) => {
    if (m.isKindParam()) return "self->kind";
    const type = m.declaredType;
    if (m.inherited && type?.kind === "alias" && type.name === "ModifierLike") return "self->modifiers()";
    return `self->${fieldName(m)}`;
  }).join(", ");
}

function sourceFile(): string {
  const lines: string[] = [
    '#include "ast/ast.hpp"',
    '#include "core/core.hpp"',
    "",
    "namespace tspp::ast {",
    "",
    "// Hand-written visitors and clones (ast.go).",
    "bool forEachChildSourceFile(SourceFile* node, Visitor v);",
  ];
  for (const node of api.nodes()) {
    if (node.handWrittenVisitor) {
      lines.push(`bool forEachChild${node.name}(${node.name}* node, Visitor v);`);
      lines.push(`Node* visitEachChild${node.name}(${node.name}* node, NodeVisitor& v);`);
    }
  }
  lines.push("Node* cloneSourceFile(SourceFile* node, NodeFactory& f);");
  lines.push("Node* visitEachChildSourceFile(SourceFile* node, NodeVisitor& v);", "", "// Factories", "");
  for (const node of api.nodes()) {
    if (node.handWritten) continue;
    if (node.name === "Token") emitTokenFactory(lines, node);
    else emitFactory(lines, `new${node.name}`, node.syntaxKindName, node);
    for (const alias of node.kindAliases) emitFactory(lines, `new${alias}`, alias, node);
    if (hasUpdate(node)) emitUpdate(lines, node);
  }

  lines.push("// forEachChild", "", "bool Node::forEachChild(Visitor v) {", "  switch (kind) {");
  for (const node of api.nodes()) {
    if (!hasForEachChild(node)) continue;
    const kinds = node.allKinds();
    if (kinds.length === 0) continue;
    for (const k of kinds) lines.push(`    case ${kindConst(k)}:`);
    lines.push("    {", `      auto* self = static_cast<${node.name}*>(this);`);
    if (node.handWritten) {
      lines.push(`      return forEachChild${node.name}(self, v);`);
    } else {
      lines.push(...forEachChildBody(node).map(l => `    ${l}`));
    }
    lines.push("    }");
  }
  lines.push("    default:", "      return false;", "  }", "}", "");

  lines.push("// clone (shallow: children are shared, as in Go)", "", "Node* Node::clone(NodeFactory& f) {", "  switch (kind) {");
  for (const [node, kinds] of kindsByNode) {
    for (const k of kinds) lines.push(`    case ${kindConst(k)}:`);
    lines.push("    {", `      auto* self = static_cast<${node.name}*>(this);`);
    if (node.handWritten) {
      lines.push(`      return clone${node.name}(self, f);`);
    } else if (node.name === "Token") {
      lines.push("      return f.cloneNode(f.newToken(self->kind), self);");
    } else if (node.kindAliases.length > 0) {
      lines.push("      switch (self->kind) {", `        case Kind::${node.syntaxKindName}:`,
        `          return f.cloneNode(f.new${node.name}(${cloneArgs(node)}), self);`);
      for (const alias of node.kindAliases) {
        lines.push(`        case Kind::${alias}:`, `          return f.cloneNode(f.new${alias}(${cloneArgs(node)}), self);`);
      }
      lines.push("        default:", `          core::fatal("unexpected kind in ${node.name}.Clone");`, "      }");
    } else {
      lines.push(`      return f.cloneNode(f.new${node.name}(${cloneArgs(node)}), self);`);
    }
    lines.push("    }");
  }
  lines.push("    default:", "      return nullptr;", "  }", "}", "");

  lines.push("// visitEachChild", "", "Node* Node::visitEachChild(NodeVisitor& v) {", "  switch (kind) {");
  for (const node of api.nodes()) {
    if (!hasForEachChild(node)) continue;
    const kinds = node.allKinds();
    if (kinds.length === 0) continue;
    for (const k of kinds) lines.push(`    case ${kindConst(k)}:`);
    lines.push("    {", `      auto* self = static_cast<${node.name}*>(this);`);
    if (node.handWritten) {
      lines.push(`      return visitEachChild${node.name}(self, v);`);
    } else {
      lines.push(...visitEachChildBody(node).map(l => `      ${l}`));
    }
    lines.push("    }");
  }
  lines.push("    default:", "      return this;", "  }", "}", "");

  const dispatch = (signature: string, has: (n: NodeType) => boolean, body: (n: NodeType) => string, fallback: string) => {
    lines.push(`${signature} {`, "  switch (kind) {");
    for (const node of api.nodes()) {
      if (!has(node)) continue;
      const kinds = node.allKinds();
      if (kinds.length === 0) continue;
      for (const k of kinds) lines.push(`    case ${kindConst(k)}:`);
      lines.push(`      ${body(node)}`);
    }
    lines.push("    default:", `      ${fallback}`, "  }", "}", "");
  };
  lines.push("// Accessor dispatch", "");
  for (const { method, base } of NODE_ACCESSORS) {
    dispatch(`${base}* Node::${method}()`, n => transitiveBaseKeys(n).has(base),
      n => `return static_cast<${n.name}*>(this);`, "return nullptr;");
  }
  dispatch("Node* Node::name() const", n => hasMember(n, "name"), n => {
    const m = schemaMembers(n).find((x: MemberInfo) => x.name === "name");
    return `return static_cast<const ${n.name}*>(this)->${fieldName(m)};`;
  }, "return nullptr;");
  dispatch("ModifierList* Node::modifiers() const", n => hasMember(n, "modifiers"),
    n => `return static_cast<const ${n.name}*>(this)->modifiers_;`, "return nullptr;");
  dispatch("void Node::setModifiers(ModifierList* modifiers)", n => hasMember(n, "modifiers"),
    n => `static_cast<${n.name}*>(this)->modifiers_ = modifiers;\n      return;`, "return;");
  lines.push("}  // namespace tspp::ast", "");
  return lines.join("\n");
}

function forwardHeader(): string {
  const lines = ["#pragma once", "", "namespace tspp::ast {", ""];
  for (const base of api.bases()) if (!HAND_WRITTEN_BASES.has(base.key)) lines.push(`struct ${base.key};`);
  for (const node of api.nodes()) lines.push(`struct ${node.name};`);
  lines.push("", "}  // namespace tspp::ast", "");
  return lines.join("\n");
}

writeGenerated("src/ast/forward.gen.hpp", generator, source, forwardHeader());
writeGenerated("src/ast/nodes.gen.hpp", generator, source, nodesHeader());
writeGenerated("src/ast/node_methods.gen.inc", generator, source, nodeMethodsInc());
writeGenerated("src/ast/factory_methods.gen.inc", generator, source, factoryDeclarations());
writeGenerated("src/ast/casts.gen.hpp", generator, source, castsHeader());
writeGenerated("src/ast/ast.gen.cpp", generator, source, sourceFile());

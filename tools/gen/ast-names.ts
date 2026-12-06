// C++ spellings of tsgo's AST names, shared by the AST generators (ast-nodes.ts, ast-dump.ts).

type MemberInfo = any;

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
export function lowerFirst(s: string): string {
  const run = /^[A-Z]+/.exec(s)?.[0] ?? "";
  if (run.length <= 1 || run.length === s.length) return s.charAt(0).toLowerCase() + s.slice(1);
  const keep = /[a-z]/.test(s.charAt(run.length)) ? run.length - 1 : run.length;
  return s.slice(0, keep).toLowerCase() + s.slice(keep);
}

export function escapeKeyword(name: string): string {
  return cppKeywords.has(name) ? `${name}_` : name;
}

// Go's private (lowercase) fields get a trailing underscore; exported fields become lowerCamelCase.
export function fieldName(m: MemberInfo): string {
  if (/^[a-z]/.test(m.name)) return `${m.name}_`;
  return escapeKeyword(lowerFirst(m.name));
}

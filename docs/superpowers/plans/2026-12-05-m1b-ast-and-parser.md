# M1b: AST and parser implementation plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or
> superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Port tsgo's AST and parser (including JSDoc parsing and the JS reparser) to C++, gated on a
byte-identical AST dump against tsgo on every unit of the compiler and conformance corpus.

**Architecture:** AST node types, factories, casts, child visitors and accessors are generated from the schema
tsgo generates its own Go AST from (`tools/scripts/tsc/ast.json`). Each node kind is a struct that derives from
`ast::Node` (first base, so `Node*` and the concrete pointer share an address) plus the schema's field bases, and
lives in a per-file bump arena. The parser is a function-by-function port of `parser/*.go`. The oracle dump format is
generated from the same schema for Go and C++, so a schema change cannot make the two dumpers disagree.

**Tech stack:** as M0/M1a (C++20, CMake, oneTBB, GoogleTest, Node generators, Go oracles).

**Spec:** [docs/superpowers/specs/2026-12-05-tspp-design.md](../specs/2026-12-05-tspp-design.md); conventions in
[AGENTS.md](../../../AGENTS.md).

## Global constraints

- Everything in AGENTS.md "Porting rules".
- AST nodes and node lists live in a `core::Arena`; every type allocated there is trivially destructible
  (`static_assert`). `SourceFile` owns its arena and its non-trivial side tables (diagnostics, imports, pragmas).
- AST pointers are non-owning `ast::Node*`. Go's type aliases (`Expression`, `Statement`, `TypeNode`, ...) are C++
  aliases of `Node`, as in Go.
- Node text (`Identifier::text` and literal text) is a `std::string_view` into the source text when the value equals
  it, else into the file arena.

## Review focus

1. Test cases with several `// @filename:` units must be split exactly as tsgo's test runner does, or the gate
   compares different inputs. Owned by Task 5 (the oracle splits with tsgo's own `testrunner` package).
2. JSDoc is parsed lazily in tsgo for TS files (`Node.JSDoc(file)`). The dump must force it the same way on both
   sides. Task 5.
3. Reparsed clones (JS type aliases and imports from JSDoc) share subtrees with original nodes. The dump prints each
   node's real parent when it differs from the traversal parent. Task 5.
4. Deep recursion on pathological inputs (deeply nested expressions in the corpus). The parser must not overflow the
   default 8 MiB stack where Go's growable stacks do not. Task 4 runs parsing on a thread with a large stack and
   records the limit.
5. Memory use per file: the arena must not hold quadratic garbage from speculative parses (lookahead allocates nodes
   that are discarded). Task 6 records arena bytes per source byte.

---

### Task 1: Arena and hand-written AST foundations

**Files:** `src/core/arena.hpp`, `src/core/arena.cpp`; `src/ast/{ast,nodeflags,modifierflags,functionflags,
parseoptions,precedence,diagnostic,subtreefacts}.{hpp,cpp}` (the hand-written parts of the Go files of the same
names that the parser needs); tests in `tests/core/arena_test.cpp`, `tests/ast/`.

**Interfaces produced:**
- `class core::Arena` with `template <class T, class... A> T* make(A&&...)` (requires trivially destructible T),
  `template <class T> std::span<T> makeArray(size_t n)`, `std::string_view copyString(std::string_view)`,
  `size_t bytesUsed() const`. Chunks come from mimalloc; chunk size 64 KiB growing to 1 MiB.
- `ast::Node { Kind kind; NodeFlags flags; core::TextRange loc; Node* parent; }`, `ast::NodeList`, `ast::ModifierList`,
  `ast::NodeFactory` (holds the arena and `NodeFactoryHooks`), `ast::SourceFile` (hand-written, as in Go).

### Task 2: AST generator

**Files:** `tools/gen/ast-nodes.ts` producing `src/ast/ast.gen.hpp` and `src/ast/ast.gen.cpp`; test
`tests/ast/factory_test.cpp`.

**Produces**, for each schema node: the struct with schema bases and members; `Node::asX()` casts with a kind
assert; `NodeFactory::newX(...)` with Go's parameter order; `forEachChild` (dispatch on kind, children in schema
order, `visit` overrides as in Go); `isX` guards and kind-alias guards; the polymorphic accessors Go generates on
`*Node` (`name()`, `expression()`, `type()`, `body()`, ...); `clone` (deep clone, used by the reparser).
Update/VisitEachChild are left for the transformers.

### Task 3: AST utilities the parser uses

Port the functions of `ast/utilities.go` and `ast/ast.go` that the parser calls, in Go's order, as the parser port
reaches them. Tests port the matching Go tests.

### Task 4: Parser

**Files:** `src/parser/{parser_1,parser_2,...,types,references,utilities,jsdoc,reparser}.{hpp,cpp}`.

Port `parser.go` (split into numbered parts by line range), `types.go`, `references.go`, `utilities.go`, `jsdoc.go`
and `reparser.go`. Entry point `parser::parseSourceFile(const ast::SourceFileParseOptions&, std::string_view text,
core::ScriptKind) -> std::unique_ptr<ast::SourceFile>`. Unit tests port `parser_test.go` where it needs no checker.

### Task 5: AST oracle and corpus gate

**Files:** `tools/gen/ast-dump.ts` (generates the field dumpers for both `tools/oracle/parse/fields.gen.go` and
`tools/dump/astdump.gen.cpp`), `tools/oracle/parse/main.go`, `tools/oracle/run-parse.sh`.

The oracle has two modes: `split <outdir>` materializes every unit of every corpus test case with tsgo's
`testrunner` (file name, content, and the parse options the compiler would use), writing a list; `dump` prints the
AST of each listed unit: nodes in `forEachChild` pre-order with depth, kind, pos, end, flags and scalar fields, JSDoc
nodes before children, real parent when it differs, then the SourceFile results (diagnostics with messages, imports,
module augmentations, ambient modules, comment directives, pragmas, references, external module indicator).
`tspp-dump ast` prints the same. Gate: every unit identical; also run on the vscode and t3code trees.

### Task 6: Parallel parse benchmark

`tspp-dump parse-tree <dir> [--threads N]` parses every file with TBB and reports files, bytes, nodes, arena bytes and
seconds. Record 1/16/64-thread numbers for vscode next to tsgo's and tsrs's `Parse time` from
`--extendedDiagnostics`.

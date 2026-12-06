# M0 + M1a: foundation and scanner implementation plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or
> superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** A building C++20 project with pinned dependencies and reference tooling, plus a port of tsgo's scanner that
produces byte-identical token streams to Go on the whole conformance corpus.

**Architecture:** CMake builds one static library per ported Go package (`tspp_core`, `tspp_stringutil`,
`tspp_jsnum`, `tspp_diagnostics`, `tspp_ast`, `tspp_scanner`) and the `tspp` executable. Generated C++ comes from
TypeScript generators that read the pinned `ts-ref` checkout. A Go oracle program dumps tokens with the Go scanner,
and the `tspp-dump` tool dumps them with ours. A script compares both on every corpus file.

**Tech stack:** C++20, Clang 21 (primary) and GCC 15, CMake 4 + Ninja, oneTBB 2023.2.0, mimalloc 3.6.1, ankerl
unordered_dense 5.3.2, GoogleTest 1.18.0, Google Benchmark 1.10.0, Node 26 for generators, Go 1.27 for oracles.

**Spec:** [docs/superpowers/specs/2026-12-05-tspp-design.md](../specs/2026-12-05-tspp-design.md)

## Global constraints

- TypeScript pin: microsoft/TypeScript `75280642094620aaa7fa01077be1f456d0178655` (7.1.1-rc), checked out at
  `ts-ref/` (git-ignored).
- C++20 only; must build warning-free with Clang 21 and GCC 15 under `-Wall -Wextra -Wpedantic -Werror`.
- Dependencies only through `FetchContent`, pinned by tag and `URL_HASH SHA256`.
- One C++ source file per Go source file, same base name, same function order. Go identifiers keep their spelling
  with a lowercase first letter for functions (`Scan` becomes `scan`). Types are `UpperCamelCase`.
- Namespace `tspp::<gopackage>`, directory `src/<gopackage>/`, include path rooted at `src/`
  (`#include "scanner/scanner.hpp"`).
- Source positions are `int32_t` (Go `core.TextPos`), so Go's arithmetic and `-1` sentinels port unchanged.
- No exceptions thrown below `src/driver`. Go `panic` becomes `TSPP_ASSERT` / `tspp::core::fatal`.
- Generated files end in `.gen.hpp` / `.gen.cpp`, are committed, and `tools/gen/check.sh` proves they are fresh.
- Apache-2.0 with Microsoft's notice in `NOTICE`.

## Review focus

1. Invalid UTF-8 in source text. Go decodes it as `utf8.RuneError` with width 1. The C++ decoder must return the
   same rune and width, or positions drift. Test in Task 3.
2. Lone surrogate escapes (`"\ud800"`). Go encodes them with `EncodeJSStringRune` as 3-byte WTF-8. Token values must
   match byte for byte. Test in Task 6.
3. Numeric literal text normalization (`0x1F`, `1_000`, `1e21`, `.5`). Token values go through `jsnum`, whose
   number-to-string must match JavaScript's `Number.prototype.toString`. Test in Task 4.
4. Files with a BOM, `\r\n`, U+2028 and U+2029 line breaks. Line starts must match Go. Test in Task 3.
5. Very large files (several MB of minified code). The scanner must not be quadratic; the oracle run includes the
   largest corpus files and vscode's `src` bundle files.

---

### Task 1: Build skeleton

**Files:**
- Create: `CMakeLists.txt`, `CMakePresets.json`, `cmake/Dependencies.cmake`, `cmake/Warnings.cmake`
- Create: `src/driver/main.cpp`, `src/driver/CMakeLists.txt`, `src/CMakeLists.txt`
- Create: `tests/CMakeLists.txt`, `tests/driver/version_test.cpp`
- Create: `scripts/check.sh`, `.clang-format`, `LICENSE`, `NOTICE`
- Modify: `README.md`, `.gitignore` (add `build/`)

**Interfaces:**
- Produces: CMake function `tspp_add_library(<name> SOURCES ... DEPS ...)` that makes static library `tspp_<name>`
  with include root `src/` and the warning flags. `tspp_add_test(<name> SOURCES ... DEPS ...)` that makes a GoogleTest
  executable registered with CTest.
- Produces: presets `dev` (Clang, Debug, ASan+UBSan), `release` (Clang, RelWithDebInfo, `-O3`, ThinLTO), `gcc`
  (GCC, Debug). Build dirs `build/<preset>`.
- Produces: `tspp --version` prints `tspp 0.0.0 (TypeScript 7.1.1-rc, microsoft/TypeScript@7528064209)` and exits 0.

- [ ] **Step 1:** Write `tests/driver/version_test.cpp`: runs the built `tspp --version` (path from a compile
  definition `TSPP_BINARY`) and asserts stdout equals the line above plus `\n`.
- [ ] **Step 2:** Configure and build with `cmake --preset dev && cmake --build build/dev`; expect the test to fail
  because `main.cpp` prints nothing.
- [ ] **Step 3:** Implement `main.cpp`. Version strings come from `cmake/Pin.cmake` variables
  `TSPP_TS_VERSION` / `TSPP_TS_COMMIT`, passed as compile definitions.
- [ ] **Step 4:** `scripts/check.sh` builds the `dev` and `gcc` presets, runs `ctest --output-on-failure` for both,
  and runs `clang-format --dry-run --Werror` on `src/` and `tests/` through `uvx clang-format@21`. Run it; expect
  success.
- [ ] **Step 5:** Commit.

### Task 2: Reference checkout tooling

**Files:**
- Create: `cmake/Pin.cmake` (the single source of the pin), `scripts/ts-ref.sh`

**Interfaces:**
- Produces: `scripts/ts-ref.sh setup` clones `ts-ref/` sparse (`tsc`, `tools/scripts/tsc`, `tools/scripts/gen`,
  `packages/typescript/lib`, `packages/typescript/schemas`) at the pin. `scripts/ts-ref.sh verify` exits non-zero unless
  `HEAD` equals the pin and the tracked tree is clean. Both read the pin from `cmake/Pin.cmake`.
- Produces: `scripts/ts-ref.sh go-build <oracle-dir>` copies `tools/oracle/<name>/main.go` to
  `ts-ref/tsc/cmd/tspp-oracle-<name>/main.go` and builds it to `build/oracle/tspp-oracle-<name>` with
  `GOTOOLCHAIN=auto GOWORK=off`.

- [ ] **Step 1:** Run `scripts/ts-ref.sh verify` before writing it; expect "No such file".
- [ ] **Step 2:** Implement the script with `set -euo pipefail`.
- [ ] **Step 3:** Run `verify` on the existing checkout; expect exit 0. Change the pin in a scratch copy of
  `Pin.cmake` and run with `TSPP_PIN_FILE` pointed at it; expect a mismatch error naming both commits.
- [ ] **Step 4:** `scripts/check.sh` runs `ts-ref.sh verify` when `ts-ref/` exists. Commit.

### Task 3: core and stringutil

**Files:**
- Create: `src/core/{core,text,languagevariant,scripttarget,flags,assert}.hpp`, `src/core/text.cpp`
- Create: `src/stringutil/{util,identifier,compare}.{hpp,cpp}`, `src/stringutil/identifier_parts.gen.cpp`
- Create: `src/stringutil/utf8.hpp` (Go `unicode/utf8` semantics), `tools/gen/identifier-parts.ts`
- Test: `tests/core/text_test.cpp`, `tests/stringutil/util_test.cpp`, `tests/stringutil/utf8_test.cpp`

**Interfaces:**
- Produces: `using core::TextPos = int32_t;` `struct core::TextRange { TextPos pos, end; }` with Go's methods
  (`len`, `containsInclusive`, `withPos`, ...). `enum class core::LanguageVariant { Standard, JSX }`,
  `enum class core::ScriptTarget` with Go's values. `std::vector<TextPos> core::computeECMALineStarts(std::string_view)`.
- Produces: `TSPP_BITMASK(EnumType)` declares `| & ^ ~ |= &= ^=` for an `enum class`, plus
  `bool core::hasFlag(E value, E flag)` (Go `x&F != 0`) and `bool core::hasAllFlags(E value, E flags)`.
- Produces: `struct stringutil::DecodedRune { char32_t rune; int32_t size; }`,
  `DecodedRune decodeRune(std::string_view, int32_t pos)`, `decodeLastRune`, constant `runeError = U'�'`,
  `runeSelf = 0x80`. All stringutil predicates with Go names (`isLineBreak`, `isWhiteSpaceLike`, `isDigit`,
  `isOctalDigit`, `isHexDigit`, `isASCIILetter`, `isHighSurrogate`, `isLowSurrogate`, `surrogatePairToCodePoint`,
  `encodeJSStringRune(std::string&, char32_t)`, `isUnicodeIdentifierStart`, `isUnicodeIdentifierPart`).

- [ ] **Step 1:** Write tests. Port the cases of Go's `stringutil/util_test.go`. Add utf8 cases:
  `decodeRune("\xff", 0) == {U'�', 1}`, `decodeRune("\xe2\x82", 0) == {U'�', 1}`,
  `decodeRune("🦀", 0) == {U'\U0001F980', 4}`, surrogate code points encoded in 3 bytes decode as `runeError` width 1
  (Go rejects them). Line starts: `"a\r\nb\rc\u2028d\u2029e"` gives `{0, 3, 5, 9, 13}`; a leading BOM does not shift
  line 0.
- [ ] **Step 2:** Build; expect compile failures.
- [ ] **Step 3:** Implement. `tools/gen/identifier-parts.ts` reads `identifier_parts_generated.go`, extracts the
  `R16`/`R32` ranges and writes sorted `{lo, hi, stride}` arrays; lookup is a binary search.
- [ ] **Step 4:** Tests pass on `dev` and `gcc`. Commit.

### Task 4: jsnum

**Files:**
- Create: `src/jsnum/{jsnum,string,pseudobigint}.{hpp,cpp}`
- Test: `tests/jsnum/{jsnum,string,pseudobigint}_test.cpp`

**Interfaces:**
- Produces: `struct jsnum::Number { double value; }` with Go's operations used by the scanner and later the checker,
  `Number jsnum::fromString(std::string_view)` (JavaScript `StringToNumber`), `std::string jsnum::Number::toString()`
  (JavaScript `Number::toString(10)`), `std::string jsnum::parsePseudoBigInt(std::string_view)`.

- [ ] **Step 1:** Port every table case from Go's `jsnum_test.go`, `string_test.go` and `pseudobigint_test.go` into
  GoogleTest tables. Must include `toString(1e21) == "1e+21"`, `toString(1e-7) == "1e-7"`,
  `toString(0.1 + 0.2) == "0.30000000000000004"`, `toString(-0.0) == "0"`, `fromString("0x1F") == 31`,
  `fromString("  12  ") == 12`, `fromString("1_000")` is NaN, `parsePseudoBigInt("0x10") == "16"`.
- [ ] **Step 2:** Run; expect failures.
- [ ] **Step 3:** Implement `toString` on `std::to_chars` shortest representation, then rewrite the exponent and
  digit placement by ECMA-262 `Number::toString` steps. `fromString` follows Go's `jsnum/string.go` structure.
- [ ] **Step 4:** Tests pass. Commit.

### Task 5: Generators for kinds and diagnostic messages

**Files:**
- Create: `tools/gen/ast-kinds.ts`, `tools/gen/diagnostics.ts`, `tools/gen/check.sh`, `tools/gen/README.md`
- Create (generated): `src/ast/kind.gen.hpp`, `src/ast/kind.gen.cpp`, `src/diagnostics/messages.gen.hpp`,
  `src/diagnostics/messages.gen.cpp`
- Create: `src/ast/tokenflags.hpp` (hand port of `ast/tokenflags.go`), `src/diagnostics/diagnostics.{hpp,cpp}`
- Test: `tests/ast/kind_test.cpp`, `tests/diagnostics/format_test.cpp`

**Interfaces:**
- Produces: `enum class ast::Kind : int16_t` with every element of `ast.json` `kinds.elements` in order, plus range
  markers as `constexpr Kind` values (`ast::FirstKeyword`, ...). `std::string_view ast::kindName(Kind)` returns Go's
  stringer name (`"KindIdentifier"`).
- Produces: `struct diagnostics::Message { int32_t code; Category category; std::string_view key; std::string_view
  text; bool reportsUnnecessary, elidedInCompatibilityPyramid, reportsDeprecated; }` and one
  `extern const Message <GoName>;` per message, Go variable names unchanged (`X_0_expected`).
  `std::string diagnostics::format(std::string_view text, std::span<const std::string> args)` (Go `Format`).
- Produces: `tools/gen/check.sh` re-runs every generator into a temp dir and fails on any diff with the committed files.

- [ ] **Step 1:** Tests: `kindName(Kind::Identifier) == "KindIdentifier"`; `Kind::FirstKeyword <= Kind::TypeKeyword
  && Kind::TypeKeyword <= Kind::LastKeyword`; the count of `Kind` values equals the count in Go's
  `kind_generated.go` (the test reads the number from a generated constant the generator computes from the Go file,
  independently from `ast.json`). `format("'{0}' expected.", {";"}) == "';' expected."`;
  `X_0_expected.code == 1005`.
- [ ] **Step 2:** Run; expect failures.
- [ ] **Step 3:** Write the generators. `ast-kinds.ts` imports `ts-ref/tools/scripts/tsc/schema.ts` for the kind list
  and markers. `diagnostics.ts` follows `tsc/internal/diagnostics/generate.go` for variable names and keys.
  Run with `node tools/gen/<name>.ts`.
- [ ] **Step 4:** Tests pass; `tools/gen/check.sh` passes; add it to `scripts/check.sh`. Commit.

### Task 6: Scanner port

**Files:**
- Create: `src/scanner/{scanner,regexp,unicodeproperties,utilities}.{hpp,cpp}`
- Test: `tests/scanner/scanner_test.cpp`

Port `scanner.go` through line 2585 (everything before `GetScannerForSourceFile`), `regexp.go`,
`unicodeproperties.go`, and the parts of `utilities.go` that take no `*ast.Node`. The node-dependent functions move
to the parser milestone.

**Interfaces:**
- Consumes: Tasks 3, 4 and 5.
- Produces: `class scanner::Scanner` with Go's public API in lower camel case: `setText`, `setOnError`,
  `setLanguageVariant`, `setScriptTarget`, `setSkipTrivia`, `scan`, `token`, `tokenFullStart`, `tokenStart`,
  `tokenEnd`, `tokenText`, `tokenValue` (returns `std::string_view` valid until the next scan), `tokenFlags`,
  `hasPrecedingLineBreak`, every `reScan*` and `scanJsx*` method, `mark`/`rewind` (Go `Mark`/`Rewind` on
  `ScannerState`), `lookAhead` and `tryScan` taking a callable.
- Produces: `using scanner::ErrorCallback = function_ref<void(const diagnostics::Message&, int32_t start,
  int32_t length, std::span<const std::string> args)>` (`core::function_ref` added to `src/core/function_ref.hpp`).

- [ ] **Step 1:** Port Go's `scanner_test.go` cases that need no nodes (`TestScanStringPreservesLoneSurrogates`,
  `TestNormalizeJSDocTypeSourceText`) and add: scanning `let x = 0x1F;` yields
  `LetKeyword, Identifier("x"), EqualsToken, NumericLiteral("31"), SemicolonToken, EndOfFile`; an unterminated string
  reports `Unterminated_string_literal` at the right start and length; `"\xff"` source scans with the same token
  positions as Go (value from the oracle run).
- [ ] **Step 2:** Run; expect failures.
- [ ] **Step 3:** Port. Keep `textToKeyword` as a perfect switch on length then text, or a sorted array, measured by
  the Task 8 benchmark; Go's map is not required.
- [ ] **Step 4:** Tests pass. Commit.

### Task 7: Scanner oracle and corpus gate

**Files:**
- Create: `tools/oracle/scan/main.go`, `tools/dump/dump.cpp`, `tools/dump/CMakeLists.txt`,
  `tools/oracle/run-scan.sh`

**Interfaces:**
- Produces: both `tspp-oracle-scan` and `tspp-dump tokens` take `[--trivia] [--jsx] <file>...` and print, for each
  file, a header `# <path>` then one line per token `<KindName> <fullStart> <start> <end> <flags-hex> <json value>`
  and one line per scan error `! <code> <start> <length> <json message>`.
- Produces: `tools/oracle/run-scan.sh [file-list]` runs both on every file under `ts-ref/tsc/testdata/tests/cases`
  (`--jsx` for `.tsx`/`.jsx`), in both trivia modes, in parallel with `xargs -P`, and prints
  `scan: <matched>/<total> files identical` and the first differing lines of up to 10 mismatches. Exit 1 on any
  mismatch.

- [ ] **Step 1:** Write the Go oracle and build it with `scripts/ts-ref.sh go-build scan`.
- [ ] **Step 2:** Write `tspp-dump tokens`. Run `run-scan.sh` on the corpus; expect mismatches at first.
- [ ] **Step 3:** Fix the scanner until the run reports `13203/13203` identical in both modes. Each fix gets a unit
  test in `tests/scanner/` reproducing the mismatch.
- [ ] **Step 4:** Add `run-scan.sh` to `scripts/check.sh` under `--full`. Commit.

### Task 8: Scanner benchmark

**Files:**
- Create: `bench/micro/scanner_bench.cpp`, `bench/micro/CMakeLists.txt`, `tools/dump/` gains `tspp-dump scan-tree`
- Modify: `docs/research/rust-ports-and-cpp.md` (append a "tspp measurements" section)

**Interfaces:**
- Produces: `tspp-dump scan-tree <dir> [--threads N]` scans every `.ts`/`.tsx`/`.d.ts` file under a directory with
  `tbb::parallel_for_each` over memory-mapped files and prints `files`, `bytes`, `tokens`, `seconds`.

- [ ] **Step 1:** Google Benchmark case scanning the largest corpus file and `lib.dom.d.ts`, reporting bytes/second.
- [ ] **Step 2:** Run `scan-tree` on `bench/.work/vscode/src` and `bench/.work/vscode/node_modules` at 1, 16 and 64
  threads with the `release` preset; record the numbers. No assertion on speed anywhere in tests.
- [ ] **Step 3:** Commit.

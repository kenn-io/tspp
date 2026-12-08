# Code generators

Each generator reads the pinned TypeScript checkout in `ts-ref/` (see `scripts/ts-ref.sh`; `ast-nodes.ts` also
needs `scripts/ts-ref.sh gen-deps`) and writes committed
C++ files ending in `.gen.hpp` or `.gen.cpp`. Run from the repository root with Node 24 or later:

| Generator | Reads | Writes |
| --- | --- | --- |
| `identifier-parts.ts` | `stringutil/identifier_parts_generated.go` | `src/stringutil/identifier_parts.gen.cpp` |
| `js-case.ts` | `stringutil/js_case_generated.go` | `src/stringutil/js_case.gen.cpp` |
| `ast-kinds.ts` | `tools/scripts/tsc/ast.json`, checked against `ast/kind_generated.go` | `src/ast/kind.gen.{hpp,cpp}` |
| `diagnostics.ts` | `diagnostics/diagnostics_generated.go` | `src/diagnostics/messages.gen.{hpp,cpp}` |
| `ast-nodes.ts` | `tools/scripts/tsc/ast.json` through tsgo's `schema.ts` | `src/ast/{forward,nodes,casts}.gen.hpp`, `src/ast/{node_methods,factory_methods}.gen.inc`, `src/ast/ast.gen.cpp` |
| `go-enums.ts` | Go flag and enum constant blocks (`NodeFlags`, `ModifierFlags`, `ScriptKind`, ...) | `src/*/<file>.gen.hpp` |
| `unicode-properties.ts` | `scanner/unicodeproperties.go` | `src/scanner/unicodeproperties.gen.cpp` |
| `gounicode/main.go` | Go's `unicode.CaseRanges` and `unicode.SimpleFold` | `src/gostd/unicode_case.gen.cpp` |

Run the Go generator from `ts-ref/tsc` so the toolchain matches the pinned module:
`cd ts-ref/tsc && GOWORK=off go run ../../tools/gen/gounicode/main.go ../..`.

`tools/gen/check.sh` regenerates everything into a temporary directory and fails if a committed file differs.
`scripts/check.sh` runs it. After a pin change, run each generator and commit the results with the pin.

# M3 checker port: proposed decisions

Status: proposal, awaiting the owner's decision. It refines the "Checker port" and "M3" sections of
[the design](2026-12-05-tspp-design.md) and decides only what M3 needs. The store API for sharing stays an M4a
decision.

The conformance runner (`tools/conformance`) is the M3 gate. On 2026-12-06, 6,849 of 14,066 test configurations
pass. Nearly every failure is a missing checker error. The most common missing codes are TS2322 (not assignable),
TS2304 (cannot find name), TS2564 (property not initialized) and TS2339 (property does not exist).

## D1. Types mirror Go's embedding

Go's `Type` is a small header (`flags`, `objectFlags`, `id`, `symbol`, `alias`) that each concrete type struct
embeds first (`checker/types.go:793`). Go converts between them with `AsObjectType()` and similar accessors.

**Proposal:** a C++ `Type` header struct with each concrete type deriving from it, allocated in the checker's arena,
with checked `static_cast` accessors of the same names. No virtual functions. Type ids come from a per-checker
counter in creation order, as in Go, so the places where ids reach output (`compareTypes` tie-breaks,
`isDeeplyNestedType`) agree with tsgo when the code runs in Go's order.

*Alternative:* a flattened or id-only representation now. It would serve M4 better but would make every function
differ from its Go original, which is what the hybrid design avoids.

## D2. Lazy fields stay fields, behind accessors

Go caches results in mutable fields on types and symbols, for example an object type's resolved members. The design
wants these to become table entries so that published types are immutable (M4).

**Proposal:** in M3 they stay fields, but checker code reads and writes them only through accessor functions named
after the Go field (`resolvedMembers(t)` and `setResolvedMembers(t, v)`). M4 can redirect the accessors to tables
without touching call sites. It costs one line of boilerplate per lazy field.

*Alternative:* tables from the start. That is more work before anything passes, and it builds against a store API
that M4a has not measured.

## D3. Link stores keep Go's shape

Go keeps most checker state in about 30 link stores keyed by node or symbol (`checker.go:710`). Node and symbol ids
are assigned on first use from an atomic counter, as tspp's `ast::Node::id` and `ast::Symbol::id` already are.

**Proposal:** a `LinkStore<Key, Links>` template with Go's `get` (create on first use) and `tryGet`. It is backed by
a paged array indexed by id, with a hash map for ids outside the dense block, as in `checker/links.go`. Each store is
private to its checker, so M3 needs no locking.

## D4. Unported code fails the test, not the process

The checker will be ported in slices, so tests will reach functions that are not ported yet. `core::fatal` would
stop the whole conformance run.

**Proposal:** a `notPorted("functionName")` call that marks the checker as incomplete and returns a neutral value
(the error type, or false). The runner reports the test as failed with the function's name, so the most frequently
missing functions can be counted across the corpus. A test can only pass if no unported function ran, and the
ratchet keeps passing tests passing.

This has a one-time cost. Most of today's passing configurations expect no errors and pass only because nothing
checks them. Once the harness runs the checker, every one of them that reaches an unported function fails. The
ratchet list is reset at that point to the configurations the checker really passes, and it grows from there.
The alternative, running the checker only on tests it can finish, would keep the list but hide what is unported.

## D5. Port in slices chosen by the runner, in Go file order

Functions keep Go's file and order (`checker.go` split into numbered parts). Which functions to port next comes from
the runner's `notPorted` counts. Proposed first slices:

1. **Skeleton.** `NewChecker`, global symbol merging, global types such as `Array` and `Promise`, `checkSourceFile`
   walking statements, and diagnostics through `Program.GetSemanticDiagnostics`, including `@ts-ignore` and
   `@ts-expect-error` filtering and the file-located inclusion diagnostics that wait on that path today.
2. **Names and grammar.** `resolveName` (TS2304, TS2552) and `grammarchecks.go`.
3. **Primitive types and assignability.** Intrinsic and literal types, declared types of variables and parameters,
   and `relater.go` for primitives, unions and object literals (TS2322, TS2345, TS2353).
4. **Classes, interfaces and members** (TS2339, TS2564, TS2741), then flow analysis (`flow.go`, TS2454), then
   inference and generics.

## D6. One checker per program in M3

tsgo runs four checkers by default and gives each a share of the files. Test baselines are the same either way,
except for the three tests tsgo skips in concurrent mode.

**Proposal:** M3 runs one checker per program, like `--singleThreaded`. The parallel modes (N private checkers, then
shared tables) are M4.

## Decision needed

Accept D1–D6 as written, or name the ones to change. D2 and D4 are the ones with lasting cost if they turn out wrong.

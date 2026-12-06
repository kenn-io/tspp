# M3 checker port: decisions

Status: accepted, 2026-12-06. This refines the "Checker port" and "M3" sections of
[the design](2026-12-05-tspp-design.md) and decides only what M3 needs. The store API for sharing stays an M4a
decision.

The conformance runner (`tools/conformance`) is the M3 gate. After PR #12, 7,041 of 14,066 test configurations pass
(mostly empty-error tests that pass because no checker runs yet). Nearly every failure is a missing checker error. The
most common missing codes are TS2322 (not assignable), TS2304 (cannot find name), TS2564 (property not initialized) and
TS2339 (property does not exist).

## D1. Types mirror Go's embedding

Go's `Type` is a small header (`flags`, `objectFlags`, `id`, `symbol`, `alias`) that each concrete type struct
embeds first (`checker/types.go:793`). Go converts between them with `AsObjectType()` and similar accessors.

**Decision:** a C++ `Type` header struct with each concrete type deriving from it, allocated in the checker's arena,
with checked `static_cast` accessors of the same names. No virtual functions. Unlike Go, `Type` omits the `checker`
back-pointer (only eight call sites in Go's checker read `t.checker`, and every one has a `Checker` in scope). That
shrinks `Type` from 40 bytes to 32 bytes (half a cache line, enforced with `static_assert`) and keeps types free of
single-checker ownership for M4. Type ids come from a per-checker counter in creation order, as in Go, so the places
where ids reach output (`compareTypes` tie-breaks, `isDeeplyNestedType`) agree with tsgo when the code runs in Go's
order.

*Alternative:* a flattened or id-only representation now. It would serve M4 better but would make every function
differ from its Go original, which is what the hybrid design avoids.

## D2. Lazy fields stay fields, behind accessors

Go caches results in mutable fields on types and symbols, for example an object type's resolved members. The design
wants these to become table entries so that published types are immutable (M4).

**Decision:** in M3 they stay fields, but checker code reads and writes them only through accessor functions named
after the Go field (`resolvedMembers(t)` and `setResolvedMembers(t, v)`). M4 can redirect the accessors to tables
without touching call sites. It costs one line of boilerplate per lazy field.

*Alternative:* tables from the start. That is more work before anything passes, and it builds against a store API
that M4a has not measured.

## D3. Link stores keep Go's shape

Go keeps most checker state in about 30 link stores keyed by node or symbol (`checker.go:710`). Node and symbol ids
are assigned on first use from an atomic counter, as tspp's `ast::Node::id` and `ast::Symbol::id` already are.

**Decision:** a `LinkStore<Key, Links>` template with Go's `get` (create on first use) and `tryGet`, plus
`PagedLinkStore<Links>` and block-allocated node/symbol id generators (`NodeIdGenerator`, `SymbolIdGenerator`) as in
`checker/links.go`. Trivially destructible link structs allocate from the checker's arena; link structs that own
dynamic containers allocate from a pointer-stable `std::deque` so teardown frees them without leaks. Each store is
private to its checker, so M3 needs no locking.

## D4. Unported code fails the test, not the process

The checker will be ported in slices, so tests will reach functions that are not ported yet. `core::fatal` would
stop the whole conformance run.

**Decision:** a `notPorted("functionName")` call that records the missing function on the checker and returns a neutral
value (the error type, or false). The conformance runner fails any test that called `notPorted` and prints the missing
function names, so we can rank the highest-impact missing functions across the corpus. A test passes only when no
unported function ran, and `tools/conformance/passing.txt` keeps passing tests passing. The `tspp` CLI fails with a
non-zero exit status if any `notPorted` call runs, so CLI users never get a false clean check. Once M3 finishes,
`notPorted` is deleted.

This has a one-time cost. Most of today's passing configurations expect no errors and pass only because nothing
checks them. Once the harness runs the checker, every one of them that reaches an unported function fails. The
passing list resets once at that point to the configurations the checker genuinely passes, and grows from there.
Running the checker only on tests it can finish would keep the old list but hide what is unported.

## D5. Port in slices chosen by the runner, in Go file order

Functions keep Go's file and order (`checker.go` split into numbered parts). Which functions to port next comes from
the runner's `notPorted` counts. Proposed first slices:

1. **Skeleton.** `Checker` creation, global symbol merging, global types such as `Array` and `Object`,
   `checkSourceFile` walking statements, global diagnostics, and wiring into `Program::getSemanticDiagnostics` and
   `tools/conformance`.
2. **Names and grammar.** `resolveName` (TS2304, TS2552) and `grammarchecks.go`.
3. **Primitive types and assignability.** Intrinsic and literal types, declared types of variables and parameters,
   and `relater.go` for primitives, unions and object literals (TS2322, TS2345, TS2353).
4. **Classes, interfaces and members** (TS2339, TS2564, TS2741), then flow analysis (`flow.go`, TS2454), then
   inference and generics.

## D6. One checker per program in M3

tsgo runs four checkers by default and gives each a share of the files. Test baselines are the same either way,
except for the three tests tsgo skips in concurrent mode.

**Decision:** M3 runs one checker per program, like `--singleThreaded`. The parallel modes (N private checkers, then
shared tables) are M4.

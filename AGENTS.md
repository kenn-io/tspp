# tspp agent guide

tspp is a C++20 port of the TypeScript 7 type checker (Microsoft's Go compiler, "tsgo"), built for many-core
machines. Read [the architecture guide](docs/design/architecture.md) and
[the shared-store parallel checker design](docs/design/parallel-checker.md) before changing architecture.

## Build and gate

```sh
scripts/ts-ref.sh setup        # once: sparse checkout of microsoft/TypeScript at the pin in cmake/Pin.cmake
cmake --preset dev             # Clang debug; gcc = GCC + ASan/UBSan; release = Clang -O3 ThinLTO
cmake --build build/dev
scripts/check.sh               # gate: dev and gcc builds and tests, clang-format, generator freshness
scripts/check.sh --full        # also the corpus oracles (tools/oracle/run-*.sh) and the conformance ratchet
scripts/check.sh --full --asan # also the conformance tests under the gcc preset's ASan/UBSan build
scripts/pgo.sh [tsconfig...]   # Clang PGO (conformance suite + configs) and BOLT (configs) build: build/pgo/tspp
```

CI checks Markdown only. Follow [Kit's OKF profile](https://github.com/kenn-io/kit/blob/main/docs/adopting-docs.md),
stage new files and run `scripts/check-docs.sh` after editing documentation.

Run `scripts/check.sh --full --asan` on your machine before asking for a merge and say what you ran.
The `--full` stages run concurrently, one per 16 CPUs, and log to `build/gate/`. The corpus scan, parse, bind and JSDoc
oracles are skipped when the front end and the corpus match an earlier passing run in any worktree of the checkout;
`--no-cache` runs them all.

## Porting rules

- The Go source in `ts-ref/tsc/internal` at the pin is the specification. Port a Go file to one C++ file with the
  same base name, functions in the same order. Split a huge Go file into numbered parts, still in order.
- Names keep Go's spelling: `getTypeOfSymbol` stays `getTypeOfSymbol` (exported Go names lose the capital first
  letter). Types are `UpperCamelCase`. One directory and namespace per Go package: `src/<pkg>`, `tspp::<pkg>`.
- Go standard-library behavior (UTF-8, case folding, `strings`) lives in `src/gostd`. Match Go exactly, including
  error cases; generate tables from the Go toolchain when Go's behavior depends on them (`tools/gen/gounicode`).
- Positions are `int32_t` byte offsets, as in Go, so `-1` sentinels port unchanged. A rune is `tspp::Rune`
  (`int32_t`).
- No exceptions below `src/driver`. A Go `panic` becomes `TSPP_ASSERT` or `core::fatal`.
- Do not port a function before something uses it, but keep ported functions in Go's order so later additions slot
  in.
- Generated files end in `.gen.hpp`/`.gen.cpp`, come from `tools/gen`, are committed, and are not formatted by hand.
  `tools/gen/check.sh` must pass.

## Verifying a port

Every ported stage gets an oracle: a Go program in `tools/oracle/<stage>/main.go`, built inside `ts-ref` with
`scripts/ts-ref.sh go-build <stage>`, prints the stage's result in a text format that `tspp-dump` also prints.
`tools/oracle/run-<stage>.sh` compares the two on the whole compiler and conformance corpus, and must report no
difference. Fix a mismatch with a unit test that reproduces it. Oracle dumps of large inputs are gigabytes: stream
them into `cmp`, never into `/tmp`.

tsgo's own compiler and conformance tests run through a port of its test runner (`src/testrunner`,
`tools/conformance`), which compares each test configuration's error baseline with tsgo's reference baseline.
`tools/conformance/passing.txt` lists the configurations that pass; `tools/conformance/run.sh` fails if one of them
stops passing. When a change makes more pass, add them with `tools/conformance/run.sh --update` in the same PR.

Performance claims need a benchmark run on the release preset, recorded in `docs/research/rust-ports-and-cpp.md`
("tspp measurements"). Compare with tsrs using the PGO and BOLT build from `scripts/pgo.sh`, since tsrs ships one.
Unit tests never assert timing.

## Site and status dashboard

To refresh benchmark results on `tspp.kenn.io`:

1. Run 3 rotated rounds on each target host with `bench/run.py --rounds 3 --phase both --json-out <file.json>`. When
   measuring a prebuilt binary (`--tspp-bin build/pgo/tspp`), pass `--tspp-commit $(git rev-parse --short HEAD)` so
   provenance is recorded. On Linux, run under `systemd-run --user --scope -p CPUQuota=1600%` using the `scripts/pgo.sh`
   build; on Apple Silicon, build with Clang PGO (or `release`) and run `bench/run.py` directly (`cpu` is detected via
   `sysctl`).
2. Import one or both run files into `tools/status/data/site-data.json` and render locally:

   ```sh
   python3 tools/status/render.py --out build/site --update-data \
     --import-run "linux-x86_64=linux.json:PGO + BOLT" \
     --import-run "darwin-arm64=macos.json:PGO"
   ```

   `--import-run` merges per platform without dropping other platforms' history and derives the Apple Silicon chip label
   (for example `Apple M5 Max`) from `metadata.cpu`.
3. Update `docs/benchmarks.md` tables and caveats to match the imported numbers, and update the hero summary or roadmap
   steps in `tools/status/render.py` if rankings or shared-store milestones changed.
4. `tools/status/render.py --out build/site` is the Vercel build command (`vercel.json`); `tools/status/publish.sh DEST`
   also syncs a rendered copy to an rsync destination. Refresh `site-data.json` after each merge or benchmark run.

## Pull requests

- Work on a feature branch and open a PR against `main` on `kenn-io/tspp`.
- Merges are squash merges only. The PR title becomes the commit subject and the PR description becomes the commit
  body, so write the description as the commit message: what changed, why, the evidence, and the limits.
- `main` requires linear history and rejects force pushes.
- roborev reviews every PR head and posts a "roborev: Combined Review (<sha>)" comment (read it with
  `gh pr view <n> --json comments`). Do not merge until that comment exists for the current head. Weigh every finding:
  fix it, or decline it with a one-line reason in the PR description. A finding that asks tspp to differ from tsgo is
  declined when tsgo behaves the same way; the oracles define correct behavior.

## Shared machine

Run corpus-wide or benchmark jobs under `systemd-run --user --scope -p CPUQuota=N%` and do not edit a script while
a run of it is in progress. Bash reads scripts as it runs them.

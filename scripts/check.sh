#!/usr/bin/env bash
# Local gate: builds and tests every preset that must stay green, checks formatting,
# and (with --full) runs the corpus oracles and the conformance ratchet.
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
cd "$root"

full=0
[[ ${1:-} == --full ]] && full=1

if [[ -d ts-ref && -x scripts/ts-ref.sh ]]; then
  scripts/ts-ref.sh verify
fi

for preset in dev gcc; do
  cmake --preset "$preset" >/dev/null
  cmake --build "build/$preset"
  ctest --test-dir "build/$preset" --output-on-failure -j "$(nproc)"
done

mapfile -t sources < <(git ls-files 'src/*.cpp' 'src/*.hpp' 'tests/*.cpp' 'tests/*.hpp' 'tools/*.cpp' 'bench/*.cpp' | grep -v '\.gen\.')
if ((${#sources[@]})); then
  uvx --from 'clang-format==21.*' clang-format --dry-run --Werror "${sources[@]}"
fi

if [[ -x tools/gen/check.sh ]]; then
  tools/gen/check.sh
fi

if ((full)); then
  tools/oracle/run-scan.sh
  tools/oracle/run-parse.sh
  tools/oracle/run-parse.sh --bind
  tools/oracle/run-parse.sh --jsdoc
  # Every corpus test with a tsconfig.json or jsconfig.json, and every config under bench/.work when it exists.
  tools/oracle/run-config.sh
  # Every corpus test's program (from its config or its option directives), and every config under bench/.work.
  tools/oracle/run-program.sh
  # tsgo's compiler and conformance tests: every configuration in tools/conformance/passing.txt must still pass.
  tools/conformance/run.sh
  # Real-world trees, when bench/.work has them (see docs/research/rust-ports-and-cpp.md).
  if [[ -d bench/.work ]]; then
    trees=$(mktemp)
    find bench/.work/ -type f \( -name '*.ts' -o -name '*.tsx' -o -name '*.mts' -o -name '*.cts' -o -name '*.js' \
      -o -name '*.jsx' -o -name '*.mjs' -o -name '*.cjs' -o -name '*.json' \) | sort >"$trees"
    tools/oracle/run-parse.sh --files "$trees"
    tools/oracle/run-parse.sh --bind --files "$trees"
    tools/oracle/run-parse.sh --jsdoc --files "$trees"
    rm -f "$trees"
  fi
fi

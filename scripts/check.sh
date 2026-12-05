#!/usr/bin/env bash
# Local gate: builds and tests every preset that must stay green, checks formatting,
# and (with --full) runs the corpus oracles.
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
fi

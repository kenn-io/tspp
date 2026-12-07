#!/usr/bin/env bash
# Local gate: builds and tests every preset that must stay green, checks formatting,
# and (with --full) runs the corpus oracles and the conformance ratchet.
#
# Usage: scripts/check.sh [--full] [--asan] [--no-cache]
#   --full      also run the corpus oracles, the conformance ratchet and the real-world oracles
#   --asan      with --full, also run the conformance tests under the gcc preset's AddressSanitizer and UBSan build,
#               failing on any sanitizer report
#   --no-cache  with --full, run every oracle even when its inputs match an earlier passing run
#
# The --full stages run at the same time, each logging to build/gate/<stage>.log. The scan, parse, bind, JSDoc,
# config, program and real-world stages depend only on the front end (everything under src/ except the checker, the
# pseudochecker and declaration emit) and on the oracle tools. When those inputs hash the same as in an earlier passing
# run of the same stage, recorded in the repository's common git directory and so shared by its worktrees, the stage is
# skipped. The conformance ratchet always runs.
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
cd "$root"

full=0
asan=0
cache=1
for arg in "$@"; do
  case $arg in
    --full) full=1 ;;
    --asan) asan=1 ;;
    --no-cache) cache=0 ;;
    *) echo "usage: scripts/check.sh [--full] [--asan] [--no-cache]" >&2; exit 2 ;;
  esac
done

if [[ -d ts-ref && -x scripts/ts-ref.sh ]]; then
  scripts/ts-ref.sh verify
fi

# Both presets build and test at once; each log is printed when its preset fails.
mkdir -p build/gate
preset_pids=()
for preset in dev gcc; do
  (
    cmake --preset "$preset" >/dev/null
    cmake --build "build/$preset"
    ctest --test-dir "build/$preset" --output-on-failure -j "$(nproc)"
  ) >"build/gate/preset-$preset.log" 2>&1 &
  preset_pids+=($!)
done
status=0
for i in 0 1; do
  if ! wait "${preset_pids[$i]}"; then
    preset=$([[ $i -eq 0 ]] && echo dev || echo gcc)
    echo "check: the $preset preset failed (build/gate/preset-$preset.log):" >&2
    tail -60 "build/gate/preset-$preset.log" >&2
    status=1
  fi
done
((status == 0)) || exit 1
grep -h 'tests passed' build/gate/preset-*.log || true

mapfile -t sources < <(git ls-files 'src/*.cpp' 'src/*.hpp' 'tests/*.cpp' 'tests/*.hpp' 'tools/*.cpp' 'bench/*.cpp' | grep -v '\.gen\.')
if ((${#sources[@]})); then
  uvx --from 'clang-format==21.*' clang-format --dry-run --Werror "${sources[@]}"
fi

if [[ -x tools/gen/check.sh ]]; then
  tools/gen/check.sh
fi

((full)) || exit 0

cache_dir=$(git rev-parse --path-format=absolute --git-common-dir)/tspp-gate-cache
mkdir -p "$cache_dir"
# Every file the config, program and real-world stages can read under bench/.work, node_modules included.
trees=""
if [[ -d bench/.work ]]; then
  trees=$root/build/gate/trees
  find bench/.work/ -type f \( -name '*.ts' -o -name '*.tsx' -o -name '*.mts' -o -name '*.cts' -o -name '*.js' \
    -o -name '*.jsx' -o -name '*.mjs' -o -name '*.cjs' -o -name '*.json' \) | sort >"$trees"
fi

# The front end's inputs: tracked and untracked source outside the checker, the oracle tools, the build
# configuration and the ts-ref pin; files added to the reference corpus (scripts/ts-ref.sh verify rejects changes to
# tracked ones); and every file, directory and symlink under bench/.work, whatever its extension (an extended tsconfig
# may have any, and an empty @types directory changes automatic type inclusion), by type, path, size, modification
# time and link target. A symlink under bench/.work that leads outside it would make inputs the key cannot see, so it
# turns the cache off.
frontend=$( (
  git ls-files -co --exclude-standard -- src tools/oracle tools/dump cmake CMakeLists.txt CMakePresets.json scripts |
    grep -v -E '^src/(checker|pseudochecker|declarations)/' | sort | xargs -d '\n' sha256sum
  if [[ -d ts-ref ]]; then
    git -C ts-ref ls-files -o --exclude-standard -- tsc/testdata | sort | (cd ts-ref && xargs -r -d '\n' sha256sum)
  fi
  if [[ -n $trees ]]; then
    find bench/.work/ -printf '%y %p %s %T@ %l\n' | sort
  fi
) | sha256sum | cut -c1-32)

run_stage() {
  case $1 in
    scan) tools/oracle/run-scan.sh ;;
    parse) tools/oracle/run-parse.sh ;;
    bind) tools/oracle/run-parse.sh --bind ;;
    jsdoc) tools/oracle/run-parse.sh --jsdoc ;;
    # Every corpus test with a tsconfig.json or jsconfig.json, and every config under bench/.work when it exists.
    config) tools/oracle/run-config.sh ;;
    # Every corpus test's program (from its config or its option directives), and every config under bench/.work.
    program) tools/oracle/run-program.sh ;;
    # tsgo's compiler and conformance tests: every configuration in tools/conformance/passing.txt must still pass.
    conformance) tools/conformance/run.sh ;;
    asan) tools/conformance/run-asan.sh ;;
    # Real-world trees, when bench/.work has them (see docs/research/rust-ports-and-cpp.md).
    trees-parse) tools/oracle/run-parse.sh --files "$trees" ;;
    trees-bind) tools/oracle/run-parse.sh --bind --files "$trees" ;;
    trees-jsdoc) tools/oracle/run-parse.sh --jsdoc --files "$trees" ;;
  esac
}
# Each stage's cache key; an empty key always runs.
declare -A stage_key=([scan]=$frontend [parse]=$frontend [bind]=$frontend [jsdoc]=$frontend [config]=$frontend
  [program]=$frontend [conformance]="")
if ((asan)); then
  stage_key[asan]=""
fi
if [[ -n $trees ]]; then
  stage_key[trees-parse]=$frontend
  stage_key[trees-bind]=$frontend
  stage_key[trees-jsdoc]=$frontend
fi

# The stages share oracle binaries; building them first keeps concurrent stages from building the same one.
for oracle in scan parse config program; do
  scripts/ts-ref.sh go-build "$oracle"
done

if [[ -n $trees ]] && [[ -n $(find bench/.work/ -type l -print0 | xargs -0 -r realpath -m |
  grep -v "^$(realpath bench/.work)/" || true) ]]; then
  echo "check: a symlink under bench/.work leads outside it, so no stage is skipped"
  cache=0
fi

declare -A stage_pid stage_start
for name in "${!stage_key[@]}"; do
  key=${stage_key[$name]}
  if ((cache)) && [[ -n $key && -e $cache_dir/$name-$key ]]; then
    echo "check: $name unchanged since a passing run, skipped"
    continue
  fi
  stage_start[$name]=$SECONDS
  (
    rc=0
    run_stage "$name" || rc=$?
    echo "$SECONDS" >"build/gate/$name.end"
    exit "$rc"
  ) >"build/gate/$name.log" 2>&1 &
  stage_pid[$name]=$!
done

failed=()
for name in "${!stage_pid[@]}"; do
  if wait "${stage_pid[$name]}"; then
    echo "check: $name passed ($(($(cat "build/gate/$name.end") - stage_start[$name]))s): $(tail -1 "build/gate/$name.log" | sed "s/^[a-z-]*: //")"
    [[ -n ${stage_key[$name]} ]] && touch "$cache_dir/$name-${stage_key[$name]}"
  else
    failed+=("$name")
  fi
done
for name in "${failed[@]}"; do
  echo "check: $name failed (build/gate/$name.log):" >&2
  tail -40 "build/gate/$name.log" >&2
done
((${#failed[@]} == 0))

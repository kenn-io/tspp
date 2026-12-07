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
# configuration and the ts-ref pin, and every bench file by path, size and modification time.
frontend=$( (
  git ls-files -co --exclude-standard -- src tools/oracle tools/dump cmake CMakeLists.txt CMakePresets.json scripts |
    grep -v -E '^src/(checker|pseudochecker|declarations)/' | sort | xargs -d '\n' sha256sum
  if [[ -n $trees ]]; then
    xargs -d '\n' stat -c '%n %s %Y' <"$trees"
  fi
) | sha256sum | cut -c1-32)

declare -A stage_cmd stage_key
add_stage() {
  local name=$1 key=$2
  shift 2
  stage_cmd[$name]=$*
  stage_key[$name]=$key
}
add_stage scan "$frontend" tools/oracle/run-scan.sh
add_stage parse "$frontend" tools/oracle/run-parse.sh
add_stage bind "$frontend" tools/oracle/run-parse.sh --bind
add_stage jsdoc "$frontend" tools/oracle/run-parse.sh --jsdoc
# Every corpus test with a tsconfig.json or jsconfig.json, and every config under bench/.work when it exists.
add_stage config "$frontend" tools/oracle/run-config.sh
# Every corpus test's program (from its config or its option directives), and every config under bench/.work.
add_stage program "$frontend" tools/oracle/run-program.sh
# tsgo's compiler and conformance tests: every configuration in tools/conformance/passing.txt must still pass.
add_stage conformance "" tools/conformance/run.sh
if ((asan)); then
  add_stage asan "" tools/conformance/run-asan.sh
fi
# Real-world trees, when bench/.work has them (see docs/research/rust-ports-and-cpp.md).
if [[ -n $trees ]]; then
  add_stage trees-parse "$frontend" tools/oracle/run-parse.sh --files "$trees"
  add_stage trees-bind "$frontend" tools/oracle/run-parse.sh --bind --files "$trees"
  add_stage trees-jsdoc "$frontend" tools/oracle/run-parse.sh --jsdoc --files "$trees"
fi

# The stages share oracle binaries; building them first keeps concurrent stages from building the same one.
for oracle in scan parse config program; do
  scripts/ts-ref.sh go-build "$oracle"
done

declare -A stage_pid stage_start
for name in "${!stage_cmd[@]}"; do
  key=${stage_key[$name]}
  if ((cache)) && [[ -n $key && -e $cache_dir/$name-$key ]]; then
    echo "check: $name unchanged since a passing run, skipped"
    continue
  fi
  stage_start[$name]=$SECONDS
  # shellcheck disable=SC2086 # the command is a word list
  (
    rc=0
    ${stage_cmd[$name]} || rc=$?
    echo "$SECONDS" >"build/gate/$name.end"
    exit "$rc"
  ) >"build/gate/$name.log" 2>&1 &
  stage_pid[$name]=$!
done

failed=()
for name in "${!stage_pid[@]}"; do
  if wait "${stage_pid[$name]}"; then
    echo "check: $name passed in $(($(cat "build/gate/$name.end") - stage_start[$name]))s: $(tail -1 "build/gate/$name.log")"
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

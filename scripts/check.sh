#!/usr/bin/env bash
# Local gate: builds and tests every preset that must stay green, checks formatting,
# and (with --full) runs the corpus oracles and the conformance ratchet.
#
# Usage: mise run check [--full] [--asan] [--no-cache]
#   --full      also run the corpus oracles, the conformance ratchet and the real-world oracles
#   --asan      with --full, also run the conformance tests under the gcc preset's AddressSanitizer and UBSan build,
#               failing on any sanitizer report
#   --no-cache  with --full, run every oracle even when its inputs match an earlier passing run
#
# The --full stages run concurrently, one per 16 CPUs, each logging to build/gate/<stage>.log. The scan, parse, bind,
# JSDoc and astnav stages read only the reference corpus and depend only on the front end (everything under src/ except the
# checker, the pseudochecker and declaration emit) and the oracle tools. When those inputs hash the same as in an
# earlier passing run of the stage, recorded in the repository's common git directory and so shared by its worktrees,
# the stage is skipped. The other stages always run. Interrupting the gate stops everything it started.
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
    *) echo "usage: mise run check [--full] [--asan] [--no-cache]" >&2; exit 2 ;;
  esac
done

if ! command -v clang-format >/dev/null; then
  echo "check: clang-format not found; run this script with 'mise run check'" >&2
  exit 1
fi

if [[ -d ts-ref && -x scripts/ts-ref.sh ]]; then
  scripts/ts-ref.sh verify
fi

# Each background job gets its own process group (job control), so an interrupt can stop it and everything it started
# without touching whatever ran the gate.
set -m
jobs_started=()
stop_jobs() {
  trap - INT TERM
  for pid in "${jobs_started[@]}"; do
    kill -TERM -- "-$pid" 2>/dev/null || true
  done
  exit 130
}
trap stop_jobs INT TERM

# The presets build and test at once; each log is printed when its preset fails. The tsan preset builds and runs
# only the tests whose concurrency ThreadSanitizer checks: the store's, its workload's, the intern map's and the link
# stores'.
# The census preset only has to compile, so the counters behind TSPP_CENSUS keep building.
mkdir -p build/gate
presets=(dev gcc tsan census)
preset_pids=()
for preset in "${presets[@]}"; do
  (
    cmake --preset "$preset" >/dev/null
    if [[ $preset == census ]]; then
      cmake --build "build/$preset" --target tspp tspp-conformance checker_test
      "build/$preset/tests/checker_test" --gtest_filter='Census.*'
    elif [[ $preset == tsan ]]; then
      cmake --build "build/$preset" --target store_test store_workload_test intern_map_test links_concurrency_test
      "build/$preset/tests/store_test"
      "build/$preset/tests/store_workload_test"
      "build/$preset/tests/intern_map_test"
      "build/$preset/tests/links_concurrency_test"
    else
      cmake --build "build/$preset"
      ctest --test-dir "build/$preset" --output-on-failure -j "$(nproc)"
    fi
  ) >"build/gate/preset-$preset.log" 2>&1 &
  preset_pids+=($!)
  jobs_started+=($!)
done
status=0
for i in "${!presets[@]}"; do
  if ! wait "${preset_pids[$i]}"; then
    preset=${presets[$i]}
    echo "check: the $preset preset failed (build/gate/preset-$preset.log):" >&2
    tail -60 "build/gate/preset-$preset.log" >&2
    status=1
  fi
done
((status == 0)) || exit 1
grep -h 'tests passed' build/gate/preset-*.log || true

mapfile -t sources < <(git ls-files 'src/*.cpp' 'src/*.hpp' 'tests/*.cpp' 'tests/*.hpp' 'tools/*.cpp' 'bench/*.cpp' | grep -v '\.gen\.')
if ((${#sources[@]})); then
  clang-format --dry-run --Werror "${sources[@]}"
fi

if [[ -x tools/gen/check.sh ]]; then
  tools/gen/check.sh
fi

python3 -B -m unittest discover -s tools/status -p '*_test.py'
python3 -B -m unittest discover -s bench -p '*_test.py'

((full)) || exit 0

cache_dir=$(git rev-parse --path-format=absolute --git-common-dir)/tspp-gate-cache
mkdir -p "$cache_dir"
# The files the real-world stages parse.
trees=""
if [[ -d bench/.work ]]; then
  trees=$root/build/gate/trees
  find bench/.work/ -type f \( -name '*.ts' -o -name '*.tsx' -o -name '*.mts' -o -name '*.cts' -o -name '*.js' \
    -o -name '*.jsx' -o -name '*.mjs' -o -name '*.cjs' -o -name '*.json' \) | sort >"$trees"
fi

# The front end's inputs: tracked and untracked source outside the checker, the oracle tools and the build
# configuration, the checked-out reference revision (the pin may come from TSPP_PIN_FILE), and files added to the
# reference corpus (scripts/ts-ref.sh verify rejects changes to tracked ones). Only the stages that read nothing else (scan, parse, bind, JSDoc) are keyed on them: the config,
# program and real-world stages also read bench/.work, whose inputs (extended configs anywhere, installed packages)
# no key covers fully, so they always run.
frontend=$( (
  git ls-files -co --exclude-standard -- src tools/oracle tools/dump cmake CMakeLists.txt CMakePresets.json scripts |
    grep -v -E '^src/(checker|pseudochecker|declarations)/' | sort | xargs -d '\n' sha256sum
  if [[ -d ts-ref ]]; then
    git -C ts-ref rev-parse HEAD
    git -C ts-ref ls-files -o --exclude-standard -- tsc/testdata | sort | (cd ts-ref && xargs -r -d '\n' sha256sum)
  fi
) | sha256sum | cut -c1-32)

run_stage() {
  case $1 in
    scan) tools/oracle/run-scan.sh ;;
    parse) tools/oracle/run-parse.sh ;;
    bind) tools/oracle/run-parse.sh --bind ;;
    jsdoc) tools/oracle/run-parse.sh --jsdoc ;;
    astnav) tools/oracle/run-parse.sh --astnav ;;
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
    # Full checks of the bench projects against tsgo at the pin, on one checker and on 4 and 16.
    trees-check) tools/oracle/run-check.sh ;;
  esac
}
# Each stage's cache key; an empty key always runs.
declare -A stage_key=([scan]=$frontend [parse]=$frontend [bind]=$frontend [jsdoc]=$frontend [astnav]=$frontend
  [config]=""
  [program]="" [conformance]="")
if ((asan)); then
  stage_key[asan]=""
fi
if [[ -n $trees ]]; then
  stage_key[trees-parse]=""
  stage_key[trees-bind]=""
  stage_key[trees-jsdoc]=""
  stage_key[trees-check]=""
fi

# The stages share oracle binaries; building them first keeps concurrent stages from building the same one.
for oracle in scan parse config program; do
  scripts/ts-ref.sh go-build "$oracle"
done
scripts/ts-ref.sh tsgo-build

# Each stage runs its own work in parallel across the CPUs this script may use (nproc honors CPU affinity), so only
# a few stages run at once: one per 16 CPUs. The longest stages start first.
max_stages=$(($(nproc) / 16))
max_stages=$((max_stages > 0 ? max_stages : 1))
order=(program trees-check trees-bind trees-parse trees-jsdoc asan conformance astnav scan jsdoc parse bind config)
declare -A stage_pid=() stage_start=()
failed=()
finish_stage() {
  local name=$1
  if wait "${stage_pid[$name]}"; then
    echo "check: $name passed ($(($(cat "build/gate/$name.end") - stage_start[$name]))s): $(tail -1 "build/gate/$name.log" | sed "s/^[a-z-]*: //")"
    [[ -n ${stage_key[$name]} ]] && touch "$cache_dir/$name-${stage_key[$name]}"
  else
    failed+=("$name")
  fi
  unset "stage_pid[$name]"
}
for name in "${order[@]}"; do
  [[ -v stage_key[$name] ]] || continue
  key=${stage_key[$name]}
  if ((cache)) && [[ -n $key && -e $cache_dir/$name-$key ]]; then
    echo "check: $name unchanged since a passing run, skipped"
    continue
  fi
  # Wait for a running stage to finish before starting another past the limit.
  while ((${#stage_pid[@]} >= max_stages)); do
    wait -n "${stage_pid[@]}" || true
    for running in "${!stage_pid[@]}"; do
      if ! kill -0 "${stage_pid[$running]}" 2>/dev/null; then
        finish_stage "$running"
      fi
    done
  done
  stage_start[$name]=$SECONDS
  (
    rc=0
    run_stage "$name" || rc=$?
    echo "$SECONDS" >"build/gate/$name.end"
    exit "$rc"
  ) >"build/gate/$name.log" 2>&1 &
  stage_pid[$name]=$!
  jobs_started+=($!)
done
for name in "${!stage_pid[@]}"; do
  finish_stage "$name"
done
for name in "${failed[@]}"; do
  echo "check: $name failed (build/gate/$name.log):" >&2
  tail -40 "build/gate/$name.log" >&2
done
((${#failed[@]} == 0))

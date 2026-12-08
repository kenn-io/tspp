#!/usr/bin/env bash
# Compares `tsc -p <project> --noEmit --pretty false` between tsgo at the pin and tspp on the bench checkouts'
# projects (VS Code's src and t3code's apps/server), single-threaded and with 4 and 16 checkers. Both assign files to
# checkers the same way (compiler/checkerpool.go), and a checker's results depend on the files it checked before, so
# the diagnostics must match exactly at every count. Prints the start of each difference and exits 1 if any run
# differs. Without bench/.work, there is nothing to compare.
#
# Usage: tools/oracle/run-check.sh [--build <dir>]
#   --build <dir>  CMake build directory holding src/driver/tspp (default: build/dev)
set -euo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
build=$root/build/dev
if [[ ${1:-} == --build ]]; then
  build=$2
  shift 2
fi
cd "$root"
tspp=$build/src/driver/tspp
[[ -x $tspp ]] || { echo "run-check: $tspp not built" >&2; exit 1; }
scripts/ts-ref.sh tsgo-build
tsgo=$root/build/oracle/tsgo

runs=()
for project in bench/.work/vscode:src bench/.work/t3code:apps/server; do
  dir=${project%%:*}
  [[ -d $dir ]] || continue
  for checkers in single 4 16; do
    runs+=("$dir $project $checkers")
  done
done
if [[ ${#runs[@]} -eq 0 ]]; then
  echo "check: no bench checkouts, nothing compared"
  exit 0
fi

mkdir -p build/oracle
work=$(mktemp -d "$root/build/oracle/check.XXXXXX")
trap 'find "$work" -delete' EXIT

compare_run() {
  local dir=$1 project=$2 checkers=$3
  local config=${project#*:} name
  name=$(echo "$project-$checkers" | tr '/:' '__')
  local -a flags=(-p "$config" --noEmit --pretty false)
  if [[ $checkers == single ]]; then
    flags+=(--singleThreaded)
  else
    flags+=(--checkers "$checkers")
  fi
  local go_status=0 cpp_status=0
  (cd "$dir" && "$tsgo" "${flags[@]}") >"$work/$name.go" 2>&1 || go_status=$?
  (cd "$dir" && "$tspp" "${flags[@]}") >"$work/$name.cpp" 2>&1 || cpp_status=$?
  if [[ $go_status -ne $cpp_status ]] || ! cmp -s "$work/$name.go" "$work/$name.cpp"; then
    echo "MISMATCH $project $checkers (exit status go=$go_status cpp=$cpp_status)"
    diff "$work/$name.go" "$work/$name.cpp" | head -10 | sed 's/^/  /'
  fi
}
export -f compare_run
export tsgo tspp work
printf '%s\n' "${runs[@]}" | xargs -P "${#runs[@]}" -I{} bash -c 'compare_run {}' >"$work/report"

mismatched=$(grep -c '^MISMATCH' "$work/report" || true)
cat "$work/report"
if [[ $mismatched -eq 0 ]]; then
  echo "check: all ${#runs[@]} runs identical"
else
  echo "check: $mismatched of ${#runs[@]} runs differ"
  exit 1
fi

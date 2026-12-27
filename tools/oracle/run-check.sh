#!/usr/bin/env bash
# Compares `tsc -p <project> --noEmit --pretty false` between tsgo at the pin and tspp on the bench checkouts'
# projects (VS Code's src and t3code's apps/server). The default pool assigns files the same way as tsgo, so
# compare at matching checker counts. Store tasks take files dynamically and must agree with one tsgo checker
# at every count. Prints the start of each difference and exits 1 if any run differs.
#
# Usage: tools/oracle/run-check.sh [--build <dir>] [--store]
#   --build <dir>  CMake build directory holding src/driver/tspp (default: build/dev)
#   --store        compare the store at 1, 4, 16 and 64 tasks with tsgo --singleThreaded
set -euo pipefail
usage() {
  echo "usage: tools/oracle/run-check.sh [--build <dir>] [--store]" >&2
  exit 2
}
root=$(cd "$(dirname "$0")/../.." && pwd)
build=$root/build/dev
store=0
while [[ $# -gt 0 ]]; do
  case $1 in
    --build)
      [[ $# -ge 2 ]] || usage
      build=$(realpath -m "$2")
      shift 2
      ;;
    --store) store=1; shift ;;
    *) usage ;;
  esac
done
cd "$root"
tspp=$build/src/driver/tspp
[[ -x $tspp ]] || { echo "run-check: $tspp not built" >&2; exit 1; }
scripts/ts-ref.sh tsgo-build
tsgo=$root/build/oracle/tsgo

runs=()
total=0
for project in bench/.work/vscode:src bench/.work/t3code:apps/server; do
  dir=${project%%:*}
  [[ -d $dir ]] || continue
  if ((store)); then
    # One reference per project, reused for every task count.
    runs+=("$dir $project single 4 16 64")
    ((total += 4))
  else
    for checkers in single 4 16; do
      runs+=("$dir $project $checkers")
      ((total += 1))
    done
  fi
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
  local go_status=0 cpp_status
  local -a flags=(-p "$config" --noEmit --pretty false)
  # The first checker count in each group determines the reference for the whole group.
  local -a count=(--checkers "$checkers")
  if [[ $checkers == single ]]; then
    count=(--singleThreaded)
  fi
  (cd "$dir" && "$tsgo" "${flags[@]}" "${count[@]}") >"$work/$name.go" 2>&1 || go_status=$?
  if ((store)); then
    flags+=(--store)
  fi
  shift 2
  for checkers in "$@"; do
    if [[ $checkers != single ]]; then
      count=(--checkers "$checkers")
    fi
    cpp_status=0
    (cd "$dir" && "$tspp" "${flags[@]}" "${count[@]}") >"$work/$name.cpp" 2>&1 || cpp_status=$?
    if [[ $go_status -ne $cpp_status ]] || ! cmp -s "$work/$name.go" "$work/$name.cpp"; then
      echo "MISMATCH $project $checkers (exit status go=$go_status cpp=$cpp_status)"
      diff "$work/$name.go" "$work/$name.cpp" | head -10 | sed 's/^/  /'
    fi
  done
}
export -f compare_run
export tsgo tspp work store
printf '%s\n' "${runs[@]}" | xargs -P "${#runs[@]}" -I{} bash -c 'compare_run {}' >"$work/report"

mismatched=$(grep -c '^MISMATCH' "$work/report" || true)
cat "$work/report"
if [[ $mismatched -eq 0 ]]; then
  echo "check: all $total runs identical"
else
  echo "check: $mismatched of $total runs differ"
  exit 1
fi

#!/usr/bin/env bash
# Compares tspp's parser with tsgo's on every unit of every compiler and conformance test: tsgo's test runner splits
# each test into its files, and both sides parse each file and print the whole AST and the SourceFile's parse
# results (format in tools/oracle/parse/main.go). Prints the first difference in each differing batch of 64 units
# and exits 1 if any batch differs.
#
# Usage: tools/oracle/run-parse.sh [--build <dir>] [--files] [list]
#   --build <dir>  CMake build directory holding tools/dump/tspp-dump (default: build/dev)
#   --files        list names plain source files (any tree) to compare as they are, not tests to split
#   list           newline-separated test files (or, with --files, source files) instead of the whole corpus
set -euo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
build=$root/build/dev
if [[ ${1:-} == --build ]]; then
  build=$2
  shift 2
fi
plain=0
if [[ ${1:-} == --files ]]; then
  plain=1
  shift
fi
cd "$root"
scripts/ts-ref.sh go-build parse
oracle=$root/build/oracle/tspp-oracle-parse
dump=$build/tools/dump/tspp-dump
[[ -x $dump ]] || { echo "run-parse: $dump not built" >&2; exit 1; }

# The split units live under build/ (a few hundred MB), not in /tmp; this run's directory is removed on exit.
mkdir -p build/oracle
work=$(mktemp -d "$root/build/oracle/parse.XXXXXX")
trap 'find "$work" -delete' EXIT
if [[ $plain -eq 1 ]]; then
  [[ $# -ge 1 ]] || { echo "run-parse: --files needs a file list" >&2; exit 2; }
  xargs -d '\n' realpath <"$1" >"$work/files"
  "$oracle" files "$work/files" >"$work/manifest"
else
  if [[ $# -ge 1 ]]; then
    cp "$1" "$work/tests"
  else
    find ts-ref/tsc/testdata/tests/cases/compiler ts-ref/tsc/testdata/tests/cases/conformance -type f | sort \
      >"$work/tests"
  fi
  "$oracle" split "$work/tests" "$work/units" >"$work/manifest"
fi
split -l 64 "$work/manifest" "$work/batch."

compare_batch() {
  local batch=$1 line
  # Stream both dumps into cmp: dumps of large inputs run to gigabytes.
  # Compare stdout only (allocator warnings go to stderr); a crash shows as truncated output.
  if cmp -s <("$oracle" dump "$batch") <("$dump" ast "$batch" 2>/dev/null); then
    return
  fi
  line=$(cmp <("$oracle" dump "$batch") <("$dump" ast "$batch" 2>/dev/null) | awk '{print $NF}')
  echo "MISMATCH $("$oracle" dump "$batch" | head -n "$line" | grep '^# ' | tail -1)"
  echo "  go:  $("$oracle" dump "$batch" | sed -n "${line}p")"
  echo "  cpp: $("$dump" ast "$batch" 2>/dev/null | sed -n "${line}p")"
  echo "  cpp stderr: $("$dump" ast "$batch" 2>&1 >/dev/null | tail -3)"
}
export -f compare_batch
export oracle dump
find "$work" -maxdepth 1 -name 'batch.*' -print0 | xargs -0 -P "$(nproc)" -I{} bash -c 'compare_batch {}' >"$work/report"

total=$(wc -l <"$work/manifest")
mismatched=$(grep -c '^MISMATCH' "$work/report" || true)
head -60 "$work/report"
if [[ $mismatched -eq 0 ]]; then
  echo "parse: all $total units identical"
else
  echo "parse: $mismatched batches of 64 units differ among $total units"
  exit 1
fi

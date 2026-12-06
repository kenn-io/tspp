#!/usr/bin/env bash
# Compares the program tspp builds for `tsc -p <config> --listFilesOnly` with tsgo's: its files in order, each
# file's module format, every module and type reference resolution, and the syntactic diagnostics (format in
# tools/oracle/program/main.go). Covers every compiler and conformance test, written out with its symlinks under
# build/ and built from its own tsconfig.json or jsconfig.json or else from a config holding its compiler option
# directives and source files, the projects in tools/oracle/program/fixtures, and every tsconfig/jsconfig in the bench
# checkouts, node_modules included. Prints the first difference in each differing batch of 16 configs and exits 1 if any batch
# differs.
#
# Usage: tools/oracle/run-program.sh [--build <dir>] [--jobs <n>] [list]
#   --build <dir>  CMake build directory holding tools/dump/tspp-dump (default: build/dev)
#   --jobs <n>     batches compared at once (default: nproc/4; each program parses on several threads)
#   list           newline-separated config files (absolute paths) instead of the corpus and bench configs
set -euo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
build=$root/build/dev
jobs=$(($(nproc) / 4))
jobs=$((jobs > 0 ? jobs : 1))
while [[ $# -gt 0 ]]; do
  case $1 in
    --build) build=$2; shift 2 ;;
    --jobs) jobs=$2; shift 2 ;;
    *) break ;;
  esac
done
cd "$root"
source tools/oracle/stream-compare.sh
scripts/ts-ref.sh go-build program
oracle=$root/build/oracle/tspp-oracle-program
dump=$build/tools/dump/tspp-dump
[[ -x $dump ]] || { echo "run-program: $dump not built" >&2; exit 1; }

# The split tests live under build/; this run's directory is removed on exit.
mkdir -p build/oracle
work=$(mktemp -d "$root/build/oracle/program.XXXXXX")
trap 'find "$work" -delete' EXIT
if [[ $# -ge 1 ]]; then
  cp "$1" "$work/configs"
else
  find ts-ref/tsc/testdata/tests/cases/compiler ts-ref/tsc/testdata/tests/cases/conformance -type f | sort \
    >"$work/tests"
  "$oracle" split "$work/tests" "$work/units" >"$work/configs"
  # Small projects for option and project-reference checks the corpus rarely reaches.
  find "$root/tools/oracle/program/fixtures" -name 'tsconfig.json' | sort >>"$work/configs"
  for tree in bench/.work/vscode bench/.work/t3code; do
    [[ -d $tree ]] || continue
    find "$root/$tree" -type f \( -name 'tsconfig*.json' -o -name 'jsconfig*.json' \) | sort >>"$work/configs"
  done
fi
split -l 16 "$work/configs" "$work/batch."

compare_batch() {
  local batch=$1 line
  local -a go_cmd=("$oracle" dump "$batch") cpp_cmd=("$dump" program "$batch")
  cmd_a=go_cmd cmd_b=cpp_cmd
  if stream_compare "$work"; then
    return
  fi
  if [[ $streams_differ -eq 0 ]]; then
    echo "MISMATCH # exit status go=$status_a cpp=$status_b in the batch starting $(head -1 "$batch")"
    echo "  cpp stderr: $("$dump" program "$batch" 2>&1 >/dev/null | tail -3)"
    return
  fi
  # cmp reports "... differ: byte B, line L" or "EOF on <file> after byte B, line L".
  line=$(cmp <("$oracle" dump "$batch") <("$dump" program "$batch" 2>/dev/null) 2>&1 | grep -o 'line [0-9]*' |
    head -1 | awk '{print $2}')
  line=${line:-1}
  echo "MISMATCH $("$oracle" dump "$batch" | head -n "$line" | grep '^# ' | tail -1)"
  echo "  go:  $("$oracle" dump "$batch" | sed -n "${line}p" | cut -c1-300)"
  echo "  cpp: $("$dump" program "$batch" 2>/dev/null | sed -n "${line}p" | cut -c1-300)"
  echo "  cpp stderr: $("$dump" program "$batch" 2>&1 >/dev/null | grep -v mimalloc | tail -3)"
}
export -f compare_batch stream_compare
export oracle dump work
find "$work" -maxdepth 1 -name 'batch.*' -print0 | xargs -0 -P "$jobs" -I{} bash -c 'compare_batch {}' >"$work/report"

total=$(wc -l <"$work/configs")
mismatched=$(grep -c '^MISMATCH' "$work/report" || true)
head -60 "$work/report"
if [[ $mismatched -eq 0 ]]; then
  echo "program: all $total configs identical"
else
  echo "program: $mismatched batches of 16 configs differ among $total configs"
  exit 1
fi

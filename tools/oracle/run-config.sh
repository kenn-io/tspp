#!/usr/bin/env bash
# Compares tspp's `tsc -p <config> --showConfig` with tsgo's: every compiler and conformance test that has a
# tsconfig.json or jsconfig.json (written out with its other files under build/), and every tsconfig/jsconfig in the
# bench checkouts outside node_modules. Both sides print the diagnostics tsc would report or the configuration it
# would show (format in tools/oracle/config/main.go). Prints the first difference in each differing batch of 32
# configs and exits 1 if any batch differs.
#
# Usage: tools/oracle/run-config.sh [--build <dir>] [list]
#   --build <dir>  CMake build directory holding tools/dump/tspp-dump (default: build/dev)
#   list           newline-separated config files (absolute paths) instead of the corpus and bench configs
set -euo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
build=$root/build/dev
if [[ ${1:-} == --build ]]; then
  build=$2
  shift 2
fi
cd "$root"
source tools/oracle/stream-compare.sh
scripts/ts-ref.sh go-build config
oracle=$root/build/oracle/tspp-oracle-config
dump=$build/tools/dump/tspp-dump
[[ -x $dump ]] || { echo "run-config: $dump not built" >&2; exit 1; }

# The split tests live under build/; this run's directory is removed on exit.
mkdir -p build/oracle
work=$(mktemp -d "$root/build/oracle/config.XXXXXX")
trap 'find "$work" -delete' EXIT
if [[ $# -ge 1 ]]; then
  cp "$1" "$work/configs"
else
  find ts-ref/tsc/testdata/tests/cases/compiler ts-ref/tsc/testdata/tests/cases/conformance -type f | sort \
    >"$work/tests"
  "$oracle" split "$work/tests" "$work/units" >"$work/configs"
  for tree in bench/.work/vscode bench/.work/t3code; do
    [[ -d $tree ]] || continue
    find "$root/$tree" -name node_modules -prune -o -type f \( -name 'tsconfig*.json' -o -name 'jsconfig*.json' \) \
      -print | sort >>"$work/configs"
  done
fi
split -l 32 "$work/configs" "$work/batch."

compare_batch() {
  local batch=$1 line
  local -a go_cmd=("$oracle" dump "$batch") cpp_cmd=("$dump" config "$batch")
  cmd_a=go_cmd cmd_b=cpp_cmd
  if stream_compare "$work"; then
    return
  fi
  if [[ $streams_differ -eq 0 ]]; then
    echo "MISMATCH # exit status go=$status_a cpp=$status_b in the batch starting $(head -1 "$batch")"
    echo "  cpp stderr: $("$dump" config "$batch" 2>&1 >/dev/null | tail -3)"
    return
  fi
  # cmp reports "... differ: byte B, line L" or "EOF on <file> after byte B, line L".
  line=$(cmp <("$oracle" dump "$batch") <("$dump" config "$batch" 2>/dev/null) 2>&1 | grep -o 'line [0-9]*' | head -1 |
    awk '{print $2}')
  line=${line:-1}
  echo "MISMATCH $("$oracle" dump "$batch" | head -n "$line" | grep '^# ' | tail -1)"
  echo "  go:  $("$oracle" dump "$batch" | sed -n "${line}p" | cut -c1-300)"
  echo "  cpp: $("$dump" config "$batch" 2>/dev/null | sed -n "${line}p" | cut -c1-300)"
  echo "  cpp stderr: $("$dump" config "$batch" 2>&1 >/dev/null | grep -v mimalloc | tail -3)"
}
export -f compare_batch stream_compare
export oracle dump work
find "$work" -maxdepth 1 -name 'batch.*' -print0 | xargs -0 -P "$(nproc)" -I{} bash -c 'compare_batch {}' >"$work/report"

total=$(wc -l <"$work/configs")
mismatched=$(grep -c '^MISMATCH' "$work/report" || true)
head -60 "$work/report"
if [[ $mismatched -eq 0 ]]; then
  echo "config: all $total configs identical"
else
  echo "config: $mismatched batches of 32 configs differ among $total configs"
  exit 1
fi

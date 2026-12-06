#!/usr/bin/env bash
# Compares tspp's scanner with tsgo's on every compiler and conformance test file: Scan in both trivia modes with
# rescans of '/', '}' and '>' tokens, and the JSX and JSDoc scanning entry points over the whole text. Prints the first difference in each differing batch of 64 files and exits 1
# if any batch differs.
#
# Usage: tools/oracle/run-scan.sh [--build <dir>] [file-list]
#   --build <dir>  CMake build directory holding tools/dump/tspp-dump (default: build/dev)
#   file-list      newline-separated paths to compare instead of the whole corpus
set -euo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
build=$root/build/dev
if [[ ${1:-} == --build ]]; then
  build=$2
  shift 2
fi
cd "$root"
source tools/oracle/stream-compare.sh
scripts/ts-ref.sh go-build scan
oracle=$root/build/oracle/tspp-oracle-scan
dump=$build/tools/dump/tspp-dump
[[ -x $dump ]] || { echo "run-scan: $dump not built" >&2; exit 1; }

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
if [[ $# -ge 1 ]]; then
  cp "$1" "$work/files"
else
  find ts-ref/tsc/testdata/tests/cases/compiler ts-ref/tsc/testdata/tests/cases/conformance -type f | sort >"$work/files"
fi
split -l 64 "$work/files" "$work/batch."

compare_batch() {
  local batch=$1 mode line
  local -a files modeArgs
  mapfile -t files <"$batch"
  for mode in "--rescan" "--trivia --rescan" "--entry=jsx" "--entry=jsdoc" "--entry=jsdoc-text"; do
    read -ra modeArgs <<<"$mode"
    # Stream both dumps into cmp: token dumps of large minified files run to gigabytes. Both scanners must also exit
    # 0, or two failures with empty output would compare as equal.
    local -a go_cmd=("$oracle" "${modeArgs[@]}" "${files[@]}")
    local -a cpp_cmd=("$dump" tokens "${modeArgs[@]}" "${files[@]}")
    cmd_a=go_cmd cmd_b=cpp_cmd
    if stream_compare "$work"; then
      continue
    fi
    if [[ $status_a -ne 0 || $status_b -ne 0 ]]; then
      echo "MISMATCH $mode # exit status go=$status_a cpp=$status_b in the batch starting ${files[0]}"
      continue
    fi
    # Rerun to report the file and first differing line.
    line=$(cmp <("$oracle" "${modeArgs[@]}" "${files[@]}") <("$dump" tokens "${modeArgs[@]}" "${files[@]}") |
      awk '{print $NF}')
    echo "MISMATCH $mode $("$oracle" "${modeArgs[@]}" "${files[@]}" | head -n "$line" | grep '^# ' | tail -1)"
    echo "  go:  $("$oracle" "${modeArgs[@]}" "${files[@]}" | sed -n "${line}p")"
    echo "  cpp: $("$dump" tokens "${modeArgs[@]}" "${files[@]}" | sed -n "${line}p")"
  done
}
export -f compare_batch stream_compare
export oracle dump work
find "$work" -name 'batch.*' -print0 | xargs -0 -P "$(nproc)" -I{} bash -c 'compare_batch {}' >"$work/report"

total=$(wc -l <"$work/files")
mismatched=$(grep -c '^MISMATCH' "$work/report" || true)
head -40 "$work/report"
if [[ $mismatched -eq 0 ]]; then
  echo "scan: all $total files identical in all scanning modes"
else
  echo "scan: $mismatched (batch, mode) pairs differ among $total files"
  exit 1
fi

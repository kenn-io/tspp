#!/usr/bin/env bash
# Compares tspp's scanner with tsgo's on every compiler and conformance test file, in both trivia modes, with
# rescans of '/', '}' and '>' tokens. Prints the first difference in each differing batch of 64 files and exits 1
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
  local batch=$1 mode
  local -a files modeArgs
  mapfile -t files <"$batch"
  for mode in "--rescan" "--trivia --rescan"; do
    read -ra modeArgs <<<"$mode"
    "$oracle" "${modeArgs[@]}" "${files[@]}" >"$batch.go"
    "$dump" tokens "${modeArgs[@]}" "${files[@]}" >"$batch.cpp"
    if ! cmp -s "$batch.go" "$batch.cpp"; then
      # Name each differing file once, with its first differing line from each side.
      awk -v cpp="$batch.cpp" -v mode="$mode" '
        BEGIN { while ((getline line < cpp) > 0) c[++n] = line }
        { g[NR] = $0 }
        END {
          for (i = 1; i <= (NR > n ? NR : n); i++) {
            if (g[i] ~ /^# /) file = substr(g[i], 3)
            if (g[i] != c[i]) { print "MISMATCH " mode " " file "\n  go:  " g[i] "\n  cpp: " c[i]; exit }
          }
        }' "$batch.go"
    fi
    # Token dumps of large inputs are many gigabytes in total; keep only one batch's at a time.
    rm -f "$batch.go" "$batch.cpp"
  done
}
export -f compare_batch
export oracle dump
find "$work" -name 'batch.*' -print0 | xargs -0 -P "$(nproc)" -I{} bash -c 'compare_batch {}' >"$work/report"

total=$(wc -l <"$work/files")
mismatched=$(grep -c '^MISMATCH' "$work/report" || true)
head -40 "$work/report"
if [[ $mismatched -eq 0 ]]; then
  echo "scan: all $total files identical in both trivia modes"
else
  echo "scan: $mismatched (batch, mode) pairs differ among $total files"
  exit 1
fi

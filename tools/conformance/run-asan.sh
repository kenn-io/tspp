#!/usr/bin/env bash
# Runs every compiler and conformance test under the gcc preset's AddressSanitizer and UBSan build and fails on any
# sanitizer report. Leak checking is off: the checker's arenas live until exit.
#
# Usage: tools/conformance/run-asan.sh [--build <dir>]   (default: build/gcc)
set -euo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
build=$root/build/gcc
if [[ ${1:-} == --build ]]; then
  build=$(realpath -m "$2")
fi
cd "$root"
cmake --build "$build" --target tspp-conformance >/dev/null
mkdir -p build/conformance
log=$(mktemp "$root/build/conformance/asan.XXXXXX")
status=0
ASAN_OPTIONS=detect_leaks=0 UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 \
  "$build/tools/conformance/tspp-conformance" >"$log" 2>&1 || status=$?
reports=$(grep -ciE 'runtime error|AddressSanitizer' "$log" || true)
grep -o 'tspp-conformance: .*' "$log" || true
if ((status != 0 || reports != 0)); then
  grep -iE -A20 'runtime error|AddressSanitizer' "$log" | head -60 >&2 || tail -20 "$log" >&2
  echo "asan: exit status $status, $reports sanitizer reports (log: $log)" >&2
  exit 1
fi
rm -f "$log"
echo "asan: no sanitizer reports"

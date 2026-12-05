#!/usr/bin/env bash
# Fails if any committed generated file differs from what the generators produce from ts-ref/.
set -euo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
cd "$root"
for generator in tools/gen/*.ts; do
  [[ $(basename "$generator") == common.ts ]] && continue
  node "$generator" "$out"
done
(cd ts-ref/tsc && GOWORK=off GOTOOLCHAIN=auto go run ../../tools/gen/gounicode/main.go "$out")
status=0
while IFS= read -r -d '' generated; do
  relative=${generated#"$out"/}
  if ! diff -q "$generated" "$relative" >/dev/null 2>&1; then
    echo "gen: $relative is stale; run node tools/gen/<generator>.ts" >&2
    status=1
  fi
done < <(find "$out" -type f -print0)
exit $status

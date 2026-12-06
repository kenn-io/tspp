#!/usr/bin/env bash
# Thread-scaling matrix for tsgo, tsrs, tsc-rs and bun check on one project.
# Usage: bench/scaling.sh <checkout dir> <tsconfig project> [thread counts...]
# Prints TSV: checker, threads, wall s, user s, sys s, peak RSS KiB, error count.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
bin=$here/node_modules
declare -A cmd=(
  [tsgo]=$bin/@typescript/typescript-linux-x64/lib/tsc
  [tsrs]=$bin/@tsrs/linux-x64-gnu/tsrs
  [tsc-rs]=$bin/@tsc-rs/linux-x64/lib/tsc
)
dir=$1 project=$2
shift 2
threads=("${@:-1 4 16 64}")
read -ra threads <<<"${threads[*]}"
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
cd "$dir"
printf 'checker\tthreads\twall\tuser\tsys\trss_kib\terrors\n'
run() {
  local name=$1 k=$2
  shift 2
  /usr/bin/time -q -f '%e\t%U\t%S\t%M' -o "$out/time" "$@" >"$out/stdout" 2>&1 || true
  printf '%s\t%s\t%s\t%s\n' "$name" "$k" "$(cat "$out/time")" "$(grep -c 'error TS' "$out/stdout" || true)"
}
for name in tsgo tsrs tsc-rs; do
  for k in "${threads[@]}"; do
    run "$name" "$k" "${cmd[$name]}" -p "$project" --noEmit --incremental false --pretty false --checkers "$k"
  done
done
for k in "${threads[@]}"; do
  run bun "$k" bun check --no-script --all --no-pretty --threads="$k" -p "$project"
done

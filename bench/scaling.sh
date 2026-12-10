#!/usr/bin/env bash
# Thread-scaling matrix for tspp, tsgo, tsrs, tsc-rs, and bun check on one project.
#
# Usage: bench/scaling.sh <checkout dir> <tsconfig project> [thread counts...]
# Environment:
#   TSPP_BIN   path to tspp binary (default: build/release/src/driver/tspp)
#
# Prints TSV: checker, threads, wall s, user s, sys s, peak RSS KiB, error count.
# Unavailable tools are skipped cleanly.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/.." && pwd)
bin=$here/node_modules

resolve_first() {
  local p
  for p in "$@"; do
    if [[ -x "$p" ]]; then
      printf '%s\n' "$p"
      return 0
    fi
  done
  return 1
}

declare -A cmd=()
tspp_bin=${TSPP_BIN:-$root/build/release/src/driver/tspp}
if [[ "$tspp_bin" != */* ]]; then
  tspp_bin=$(command -v "$tspp_bin" 2>/dev/null || true)
fi
if [[ -n "$tspp_bin" && -x "$tspp_bin" ]]; then
  tspp_dir=$(cd "$(dirname "$tspp_bin")" && pwd)
  cmd[tspp]="$tspp_dir/$(basename "$tspp_bin")"
fi
if p=$(resolve_first "$bin"/@typescript/typescript-*/lib/tsc "$bin/.bin/tsc" 2>/dev/null); then
  cmd[tsgo]=$p
fi
if p=$(resolve_first "$bin"/@tsrs/*/tsrs "$bin/.bin/tsrs" 2>/dev/null); then
  cmd[tsrs]=$p
fi
if p=$(resolve_first "$bin"/@tsc-rs/*/lib/tsc "$bin/.bin/tsc-rs" 2>/dev/null); then
  cmd[tsc-rs]=$p
fi

dir=$1
project=$2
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

for name in tspp tsgo tsrs tsc-rs; do
  [[ -v cmd[$name] ]] || continue
  for k in "${threads[@]}"; do
    single=false
    ((k == 1)) && single=true
    run "$name" "$k" "${cmd[$name]}" -p "$project" --noEmit --incremental false --composite false --pretty false \
      --singleThreaded "$single" --checkers "$k"
  done
done

if command -v bun >/dev/null 2>&1; then
  for k in "${threads[@]}"; do
    run bun "$k" bun check --no-script --all --no-pretty --threads="$k" -p "$project"
  done
fi

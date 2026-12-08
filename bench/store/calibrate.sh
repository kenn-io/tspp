#!/usr/bin/env bash
# Prints how much more work private executors repeat at 4, 8 and 16 threads than one thread does: the ratio of
# results computed (deterministic) and of CPU (user + sys). Compare the computed ratio with the measured duplication
# named in the parameter file's header.
#
# Usage: bench/store/calibrate.sh <params> [store-sim]
set -euo pipefail
params=$1
sim=${2:-build/release/bench/store/store-sim}
run() {
  "$sim" --params "$params" --executor private --threads "$1" |
    sed -E 's/.* user=([0-9.]+) sys=([0-9.]+) .* computed=([0-9]+) .*/\1 \2 \3/'
}
read -r user sys computed <<<"$(run 1)"
base_cpu=$(echo "$user + $sys" | bc -l)
printf 'threads=1 computed=%d cpu=%.3f\n' "$computed" "$base_cpu"
for k in 4 8 16; do
  read -r u s c <<<"$(run "$k")"
  printf 'threads=%d computed=%.3f cpu=%.2f\n' "$k" "$(echo "$c / $computed" | bc -l)" "$(echo "($u + $s) / $base_cpu" | bc -l)"
done

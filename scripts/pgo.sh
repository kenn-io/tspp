#!/usr/bin/env bash
# Build build/pgo/src/driver/tspp with GCC profile-guided optimization.
#
# Usage: scripts/pgo.sh [<tsconfig.json>...]
#
# Builds the pgo-generate preset, trains it on the conformance suite and on each tsconfig given (checked with
# --noEmit, single-threaded, incremental and composite off), then builds the pgo preset from the recorded profile. The suite needs nothing beyond
# ts-ref, so any machine that runs the gate can build the same binary. Set JOBS to limit build parallelism.
set -euo pipefail

root=$(cd "$(dirname "$0")/.." && pwd)
cd "$root"
jobs=${JOBS:-$(nproc)}
profile=build/pgo-profile

# Diagnostics and failing configurations (exit statuses 1 and 2) are part of training. Any other status means the
# run did not check what it was given, such as a crash or a project tspp refuses.
train() {
  local status=0
  "$@" >/dev/null 2>&1 || status=$?
  if ((status > 2)); then
    echo "pgo: training run failed with status $status: $*" >&2
    exit 1
  fi
}

if [[ -d $profile ]]; then
  find "$profile" -delete
fi
cmake --preset pgo-generate >/dev/null
cmake --build build/pgo-generate --target tspp tspp-conformance -j"$jobs"

echo "pgo: training on the conformance suite" >&2
train build/pgo-generate/tools/conformance/tspp-conformance
for config in "$@"; do
  echo "pgo: training on $config" >&2
  # tspp does not implement incremental checking and refuses such projects; check them as plain projects.
  train build/pgo-generate/src/driver/tspp -p "$config" --noEmit --singleThreaded --incremental false --composite false
done

# Ninja does not track the profile, so rebuild every object against the new one.
cmake --preset pgo >/dev/null
cmake --build build/pgo --target tspp -j"$jobs" --clean-first
echo "pgo: built build/pgo/src/driver/tspp" >&2

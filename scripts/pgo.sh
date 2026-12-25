#!/usr/bin/env bash
# Build build/pgo/tspp with Clang profile-guided optimization and, when projects are given, BOLT.
#
# Usage: scripts/pgo.sh [<tsconfig.json>...]
#
# 1. Builds the pgo-generate preset and trains it on the conformance suite and on each tsconfig given (checked with
#    --noEmit, incremental and composite off). Both run twice, in the default mode on one thread and with the shared
#    store, so that the compiler does not treat the store's code as cold.
# 2. Builds the pgo preset from the merged profile.
# 3. With tsconfigs given, instruments that binary with BOLT, runs it on the same tsconfigs, and lays out its code
#    from that profile. Without them, build/pgo/tspp is the PGO binary.
#
# Needs llvm-profdata and llvm-bolt (Debian/Ubuntu: llvm-21, bolt-21) and Clang's profile runtime
# (libclang-rt-21-dev). LLVM_BIN names the directory with the LLVM tools (default /usr/lib/llvm-21/bin), and
# CLANG_RESOURCE_DIR a Clang resource directory to use instead of Clang's own, for a runtime installed elsewhere.
# JOBS limits build parallelism.
set -euo pipefail

root=$(cd "$(dirname "$0")/.." && pwd)
cd "$root"
jobs=${JOBS:-$(nproc)}
llvm_bin=${LLVM_BIN:-/usr/lib/llvm-21/bin}
profile=build/pgo-profile
for tool in llvm-profdata llvm-bolt merge-fdata; do
  if [[ ! -x $llvm_bin/$tool ]]; then
    echo "pgo: $llvm_bin/$tool not found; install llvm-21 and bolt-21 or set LLVM_BIN" >&2
    exit 1
  fi
done
extra=()
if [[ -n ${CLANG_RESOURCE_DIR:-} ]]; then
  extra=(-DCMAKE_CXX_FLAGS=-resource-dir="$CLANG_RESOURCE_DIR" -DCMAKE_C_FLAGS=-resource-dir="$CLANG_RESOURCE_DIR"
    -DCMAKE_EXE_LINKER_FLAGS_RELEASE=-resource-dir="$CLANG_RESOURCE_DIR")
fi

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

train_projects() {
  local tspp=$1 config
  shift
  for config in "$@"; do
    echo "pgo: training on $config" >&2
    # tspp does not implement incremental checking and refuses such projects; check them as plain projects.
    train "$tspp" -p "$config" --noEmit --singleThreaded --incremental false --composite false
    # Four threads, so that waiting for another task's result is in the profile too.
    TSPP_STORE_TASKS=4 TSPP_STORE_THREADS=1 \
      train "$tspp" -p "$config" --noEmit --store --checkers 4 --incremental false --composite false
  done
}

if [[ -d $profile ]]; then
  find "$profile" -delete
fi
mkdir -p "$profile"
cmake --preset pgo-generate "${extra[@]}" >/dev/null
cmake --build build/pgo-generate --target tspp tspp-conformance -j"$jobs"

echo "pgo: training on the conformance suite" >&2
train build/pgo-generate/tools/conformance/tspp-conformance
TS_TEST_USE_STORE=1 train build/pgo-generate/tools/conformance/tspp-conformance
train_projects build/pgo-generate/src/driver/tspp "$@"
"$llvm_bin/llvm-profdata" merge -o "$profile/tspp.profdata" "$profile"/raw/*.profraw

# Ninja does not track the profile, so rebuild every object against the new one.
cmake --preset pgo "${extra[@]}" >/dev/null
cmake --build build/pgo --target tspp -j"$jobs" --clean-first

if (($# == 0)); then
  cp build/pgo/src/driver/tspp build/pgo/tspp
  echo "pgo: built build/pgo/tspp (no projects given, so without BOLT)" >&2
  exit 0
fi
"$llvm_bin/llvm-bolt" build/pgo/src/driver/tspp -instrument -instrumentation-file="$root/$profile/bolt.fdata" \
  -instrumentation-file-append-pid -o "$profile/tspp.instrumented" >/dev/null
train_projects "$profile/tspp.instrumented" "$@"
"$llvm_bin/merge-fdata" "$profile"/bolt.fdata.*.fdata >"$profile/bolt.fdata"
"$llvm_bin/llvm-bolt" build/pgo/src/driver/tspp -o build/pgo/tspp -data="$profile/bolt.fdata" \
  -reorder-blocks=ext-tsp -reorder-functions=cdsort -split-functions -split-all-cold -split-eh -icf=all \
  -use-gnu-stack >/dev/null
echo "pgo: built build/pgo/tspp" >&2

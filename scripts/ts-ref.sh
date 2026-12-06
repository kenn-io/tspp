#!/usr/bin/env bash
# Manages ts-ref/, the checkout of microsoft/TypeScript at the commit tspp ports.
#
#   scripts/ts-ref.sh setup            clone ts-ref/ (sparse) at the pin
#   scripts/ts-ref.sh verify           fail unless ts-ref/ is at the pin and unmodified
#   scripts/ts-ref.sh go-build <name>  build tools/oracle/<name>/main.go against ts-ref into build/oracle/
#
# The pin lives in cmake/Pin.cmake (override the file with TSPP_PIN_FILE).
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
pin_file=${TSPP_PIN_FILE:-$root/cmake/Pin.cmake}
ref=$root/ts-ref

pin_value() {
  sed -n "s/^set($1 \"\\(.*\\)\")$/\\1/p" "$pin_file"
}

commit=$(pin_value TSPP_TS_COMMIT)
if [[ -z $commit ]]; then
  echo "ts-ref.sh: no TSPP_TS_COMMIT in $pin_file" >&2
  exit 1
fi

sparse_paths=(tsc tools/scripts/tsc tools/scripts/gen packages/typescript/lib packages/typescript/schemas)

cmd_setup() {
  if [[ -d $ref ]]; then
    echo "ts-ref.sh: $ref exists; use verify" >&2
    exit 1
  fi
  git clone --filter=blob:none --sparse https://github.com/microsoft/TypeScript "$ref"
  git -C "$ref" sparse-checkout set "${sparse_paths[@]}"
  git -C "$ref" checkout --detach "$commit"
}

cmd_verify() {
  local head
  head=$(git -C "$ref" rev-parse HEAD)
  if [[ $head != "$commit" ]]; then
    echo "ts-ref.sh: ts-ref is at $head, but the pin is $commit" >&2
    exit 1
  fi
  if ! git -C "$ref" diff --quiet HEAD -- "${sparse_paths[@]}"; then
    echo "ts-ref.sh: ts-ref has local changes to tracked files" >&2
    exit 1
  fi
}

cmd_go_build() {
  local name=${1:?usage: ts-ref.sh go-build <oracle name>}
  local src=$root/tools/oracle/$name/main.go
  local cmd_dir=$ref/tsc/cmd/tspp-oracle-$name
  local bin=$root/build/oracle/tspp-oracle-$name
  # Skip the build when the binary is newer than its source and the pin, so concurrent gate runs share it.
  if [[ -x $bin && $bin -nt $src && $bin -nt $pin_file ]]; then
    return
  fi
  mkdir -p "$cmd_dir" "$root/build/oracle"
  cp "$src" "$cmd_dir/main.go"
  (cd "$ref/tsc" && GOTOOLCHAIN=auto GOWORK=off go build -o "$bin.tmp" "./cmd/tspp-oracle-$name")
  mv "$bin.tmp" "$bin"
}

case ${1:-} in
  setup) cmd_setup ;;
  verify) cmd_verify ;;
  go-build) cmd_go_build "${2:-}" ;;
  *)
    echo "usage: ts-ref.sh setup|verify|go-build <name>" >&2
    exit 2
    ;;
esac

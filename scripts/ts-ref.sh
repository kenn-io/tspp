#!/usr/bin/env bash
# Manages ts-ref/, the checkout of microsoft/TypeScript at the commit tspp ports.
#
#   scripts/ts-ref.sh setup            clone ts-ref/ (sparse) at the pin
#   scripts/ts-ref.sh verify           fail unless ts-ref/ is at the pin and unmodified
#   scripts/ts-ref.sh go-build <name>  build tools/oracle/<name>/*.go against ts-ref into build/oracle/
#   scripts/ts-ref.sh tsgo-build       build tsgo itself (ts-ref's cmd/tsc) at the pin into build/oracle/tsgo
#   scripts/ts-ref.sh gen-deps         install the one npm package tsgo's AST schema module imports (tinyexec), at the
#                                      version ts-ref's package-lock.json pins, into ts-ref/node_modules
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
  cmd_gen_deps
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
  local src_dir=$root/tools/oracle/$name
  local cmd_dir=$ref/tsc/cmd/tspp-oracle-$name
  local bin=$root/build/oracle/tspp-oracle-$name
  # Skip the build when the binary is newer than every source and the pin, so concurrent gate runs share it.
  local fresh=1 src
  for src in "$src_dir"/*.go "$pin_file"; do
    [[ -x $bin && $bin -nt $src ]] || fresh=0
  done
  if [[ $fresh -eq 1 ]]; then
    return
  fi
  rm -rf "$cmd_dir"
  mkdir -p "$cmd_dir" "$root/build/oracle"
  cp "$src_dir"/*.go "$cmd_dir/"
  # The parse oracle imports tsgo test packages that locate the repo through source paths, so no -trimpath.
  (cd "$ref/tsc" && GOFLAGS=-trimpath=false GOTOOLCHAIN=auto GOWORK=off go build -o "$bin.tmp" "./cmd/tspp-oracle-$name")
  mv "$bin.tmp" "$bin"
}

cmd_tsgo_build() {
  local bin=$root/build/oracle/tsgo
  # Skip the build when the binary is newer than the pin, so concurrent gate runs share it.
  if [[ -x $bin && $bin -nt $pin_file ]]; then
    return
  fi
  mkdir -p "$root/build/oracle"
  (cd "$ref/tsc" && GOTOOLCHAIN=auto GOWORK=off go build -o "$bin.tmp" ./cmd/tsc)
  mv "$bin.tmp" "$bin"
}

cmd_gen_deps() {
  local version integrity
  read -r version integrity < <(node -e '
    const { version, integrity } = require(process.argv[1]).packages["node_modules/tinyexec"];
    console.log(version, integrity);' "$ref/package-lock.json")
  if [[ -f $ref/node_modules/tinyexec/package.json ]] &&
    [[ $(node -p 'require(process.argv[1]).version' "$ref/node_modules/tinyexec/package.json") == "$version" ]]; then
    return
  fi
  (
    tmp=$(mktemp -d)
    trap 'rm -rf "$tmp"' EXIT
    # Without --prefix, npm looks for a project, and its .npmrc, in the directories above $tmp.
    (cd "$tmp" && npm pack --silent --prefix "$tmp" "tinyexec@$version" >/dev/null)
    actual=sha512-$(openssl dgst -sha512 -binary "$tmp"/tinyexec-*.tgz | openssl base64 -A)
    if [[ $actual != "$integrity" ]]; then
      echo "ts-ref.sh: tinyexec@$version has integrity $actual, but ts-ref's package-lock.json pins $integrity" >&2
      exit 1
    fi
    mkdir -p "$ref/node_modules/tinyexec"
    tar -xzf "$tmp"/tinyexec-*.tgz -C "$ref/node_modules/tinyexec" --strip-components=1
  )
}

case ${1:-} in
  setup) cmd_setup ;;
  verify) cmd_verify ;;
  go-build) cmd_go_build "${2:-}" ;;
  tsgo-build) cmd_tsgo_build ;;
  gen-deps) cmd_gen_deps ;;
  *)
    echo "usage: ts-ref.sh setup|verify|go-build <name>|gen-deps" >&2
    exit 2
    ;;
esac

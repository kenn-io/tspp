#!/usr/bin/env bash
# Runs tsgo's compiler and conformance tests through tspp-conformance and checks them against the ratchet in
# tools/conformance/passing.txt: every configuration listed there must still pass. Configurations that now pass but
# are not listed are counted; --update rewrites the list to the configurations that pass now.
#
# Usage: tools/conformance/run.sh [--build <dir>] [--update]
#   --build <dir>  CMake build directory holding tools/conformance/tspp-conformance (default: build/dev)
#   --update       rewrite tools/conformance/passing.txt
set -euo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd)
build=$root/build/dev
update=0
while [[ $# -gt 0 ]]; do
  case $1 in
    --build) build=$2; shift 2 ;;
    --update) update=1; shift ;;
    *) echo "usage: tools/conformance/run.sh [--build <dir>] [--update]" >&2; exit 2 ;;
  esac
done
cd "$root"
export LC_ALL=C
runner=$build/tools/conformance/tspp-conformance
[[ -x $runner ]] || { echo "conformance: $runner not built" >&2; exit 1; }
passing=tools/conformance/passing.txt

mkdir -p build/conformance
work=$(mktemp -d "$root/build/conformance/run.XXXXXX")
trap 'find "$work" -delete' EXIT
"$runner" --failures "$work/failures" >"$work/results"
sed -n 's/^PASS //p' "$work/results" >"$work/passing"

if ((update)); then
  cp "$work/passing" "$passing"
  echo "conformance: $(wc -l <"$passing") passing configurations written to $passing"
  exit 0
fi

# Configurations the ratchet lists that no longer pass.
comm -23 "$passing" "$work/passing" >"$work/regressed"
newly=$(comm -13 "$passing" "$work/passing" | wc -l)
if [[ -s $work/regressed ]]; then
  echo "conformance: $(wc -l <"$work/regressed") configurations in $passing no longer pass:" >&2
  head -20 "$work/regressed" >&2
  # The first regression's failure text, to start from.
  first=$(head -1 "$work/regressed")
  awk -v name="FAIL $first" '$0 == name { found = 1; next } /^(FAIL|PASS|SKIP) / { found = 0 } found' \
    "$work/failures" | head -20 >&2
  exit 1
fi
echo "conformance: $(wc -l <"$work/passing") configurations pass ($newly not yet in $passing; run with --update)"

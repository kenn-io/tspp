#!/usr/bin/env bash
# Runs tsgo's compiler and conformance tests through tspp-conformance and checks them against the ratchet in
# tools/conformance/passing.txt: every configuration listed there must still pass. Configurations that now pass but
# are not listed are counted; --update adds them.
#
# Usage: tools/conformance/run.sh [--build <dir>] [--store] [--update [--drop-regressions]]
#   --build <dir>        CMake build directory holding tools/conformance/tspp-conformance (default: build/dev)
#   --store              run with TS_TEST_USE_STORE=1 and exclude tools/conformance/store-order-allowlist.txt
#   --update             rewrite tools/conformance/passing.txt to the configurations that pass now, if every listed
#                        one still passes
#   --drop-regressions   with --update, also drop listed configurations that no longer pass (say why in the PR)
set -euo pipefail
usage() {
  echo "usage: tools/conformance/run.sh [--build <dir>] [--store] [--update [--drop-regressions]]" >&2
  exit 2
}
root=$(cd "$(dirname "$0")/../.." && pwd)
build=$root/build/dev
store=0
update=0
drop=0
while [[ $# -gt 0 ]]; do
  case $1 in
    --build)
      [[ $# -ge 2 ]] || usage
      build=$(realpath -m "$2")
      shift 2
      ;;
    --store) store=1; shift ;;
    --update) update=1; shift ;;
    --drop-regressions) drop=1; shift ;;
    *) usage ;;
  esac
done
((update || !drop)) || usage
((!(store && update))) || usage
cd "$root"
export LC_ALL=C
runner=$build/tools/conformance/tspp-conformance
[[ -x $runner ]] || { echo "conformance: $runner not built" >&2; exit 1; }
passing=tools/conformance/passing.txt
allowlist=tools/conformance/store-order-allowlist.txt

mkdir -p build/conformance
work=$(mktemp -d "$root/build/conformance/run.XXXXXX")
trap 'find "$work" -delete' EXIT
if ((store)); then
  sort -c "$allowlist" || { echo "conformance (--store): $allowlist is not sorted under LC_ALL=C" >&2; exit 1; }
  TS_TEST_USE_STORE=1 "$runner" --failures "$work/failures" >"$work/results"
  comm -23 "$passing" "$allowlist" >"$work/expected"
else
  "$runner" --failures "$work/failures" >"$work/results"
  cp "$passing" "$work/expected"
fi
sed -n 's/^PASS //p' "$work/results" >"$work/passing"

# Configurations the ratchet lists that no longer pass, and those that pass but are not listed.
comm -23 "$work/expected" "$work/passing" >"$work/regressed"
newly=$(comm -13 "$passing" "$work/passing" | wc -l)
regressed=$(wc -l <"$work/regressed")

if ((regressed && !(update && drop))); then
  echo "conformance: $regressed configurations in $passing no longer pass:" >&2
  head -20 "$work/regressed" >&2 || true
  # The first regression's result line and failure text, to start from.
  first=$(head -1 "$work/regressed")
  grep -F -x -e "FAIL $first" "$work/results" >&2 || grep -F -e "SKIP $first: " "$work/results" >&2 || true
  awk -v name="FAIL $first" '$0 == name { found = 1; next } /^(FAIL|PASS|SKIP) / { found = 0 } found' \
    "$work/failures" | head -20 >&2 || true
  exit 1
fi

if ((store)); then
  comm -12 "$allowlist" "$work/passing" >"$work/stale_allowlist"
  stale=$(wc -l <"$work/stale_allowlist")
  if ((stale)); then
    echo "conformance (--store): $stale allowlisted configurations in $allowlist now pass; remove them:" >&2
    head -20 "$work/stale_allowlist" >&2 || true
    exit 1
  fi
  echo "conformance (--store): $(wc -l <"$work/expected") expected passed (0 allowlisted passed, $newly not yet in $passing)"
  exit 0
fi
if ((update)); then
  cp "$work/passing" "$passing"
  echo "conformance: $passing now lists $(wc -l <"$passing") configurations ($newly added, $regressed dropped)"
  exit 0
fi
echo "conformance: $newly passes not yet in $passing; add them with --update"

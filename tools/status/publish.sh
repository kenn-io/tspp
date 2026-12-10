#!/usr/bin/env bash
# Render the tspp.kenn.io static site and copy it to DEST (an rsync destination).
# Arguments after DEST pass through to render.py (--failures, --summary, --label, --check-log, --bench-history, --site-url).
set -euo pipefail
dest=${1:?usage: tools/status/publish.sh DEST [render.py options]}
shift
root=$(cd "$(dirname "$0")/../.." && pwd)
git -C "$root" fetch --quiet origin main
out=$(mktemp -d)
trap 'rm -r "$out"' EXIT
python3 -B "$root/tools/status/render.py" "$@" --out "$out"
# rsync --delete replaces the published site with whatever is in $out, so sync only a complete render:
# a forwarded --out, --help or any other early exit would otherwise publish an empty directory.
for file in index.html architecture.html benchmarks.html status.html style.css icon.svg status.json; do
  if [[ ! -s $out/$file ]]; then
    echo "publish: render.py wrote no $file; not publishing" >&2
    exit 1
  fi
done
rsync -a --delete --chmod=D755,F644 "$out/" "$dest/"

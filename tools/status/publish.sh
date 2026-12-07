#!/usr/bin/env bash
# Render the status dashboard and copy it to DEST (an rsync destination such as host:/var/www/tspp).
# Arguments after DEST pass through to render.py (--failures, --summary, --label, --check-log, --bench-history).
set -euo pipefail
dest=${1:?usage: tools/status/publish.sh DEST [render.py options]}
shift
root=$(cd "$(dirname "$0")/../.." && pwd)
git -C "$root" fetch --quiet origin main
out=$(mktemp -d)
trap 'rm -r "$out"' EXIT
python3 -B "$root/tools/status/render.py" --out "$out" "$@"
rsync -a --delete --chmod=D755,F644 "$out/" "$dest/"

#!/usr/bin/env bash
# Run one checker benchmark round. The named scope admits only one round per user.
# Usage: bench/dashboard.sh [--tspp-root CHECKOUT] [--bench-dir BENCH] [--history history.jsonl]
#                           [--pgo-train TSCONFIG]...
# BENCH holds the tools (npm ci --prefix bench) and .work/{vscode,t3code} with dependencies installed.
# Additional .work checkouts with a root tsconfig.json are included automatically.
# tspp is built from CHECKOUT (default: this repo) with the release preset, or with scripts/pgo.sh when
# --pgo-train names training projects; keep those outside BENCH/.work so no measured project trains the build.
# render.py --bench-history reads the results.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
ulimit -c 0
exec systemd-run --user --scope --unit=tspp-dashboard-bench -p CPUQuota=1600% \
  -p MemoryMax=64G -p MemorySwapMax=0 \
  python3 -u "$here/dashboard.py" "$@"

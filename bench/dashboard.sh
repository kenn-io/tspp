#!/usr/bin/env bash
# Run one checker benchmark round. The named scope admits only one round per user.
# Usage: bench/dashboard.sh [--tspp-root CHECKOUT] [--bench-dir BENCH] [--history history.jsonl]
# BENCH holds the tools (npm ci --prefix bench) and .work/{vscode,t3code} with dependencies installed.
# Additional .work checkouts with a root tsconfig.json are included automatically.
# The release build uses CHECKOUT (default: this repo). render.py --bench-history reads the results.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
ulimit -c 0
exec systemd-run --user --scope --unit=tspp-dashboard-bench -p CPUQuota=1600% \
  python3 -u "$here/dashboard.py" "$@"

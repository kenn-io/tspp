#!/usr/bin/env bash
# Measures one parameter set: the serial reference, private stores and the shared store at 1, 2, 4, 8, 16 and 32
# threads, each configuration run ROUNDS times (default 5) in rotation as a fresh process. Prints, per configuration,
# medians with min-max of wall time, CPU (user + sys) and peak RSS, and the store's commit-lock wait, discarded work
# and last-round time; then, per thread count, the store's wall time over the private stores' in the same round.
# Pin and bound it from outside, for example:
#
#   systemd-run --user --scope -p CPUQuota=3200% taskset -c 96-127 bench/store/measure.sh bench/store/params/vscode.params
#
# Usage: bench/store/measure.sh <params> [store-sim]
set -euo pipefail
params=$1
sim=${2:-build/release/bench/store/store-sim}
rounds=${ROUNDS:-5}
configs=("serial 1")
for executor in private store; do
  for threads in 1 2 4 8 16 32; do
    configs+=("$executor $threads")
  done
done

results=$(mktemp)
trap 'rm -f "$results"' EXIT
for ((round = 0; round < rounds; round++)); do
  for config in "${configs[@]}"; do
    read -r executor threads <<<"$config"
    line=$(/usr/bin/time -f "rss=%M" "$sim" --params "$params" --executor "$executor" --threads "$threads" 2>&1)
    echo "$line" | tr '\n' ' ' >>"$results"
    echo >>"$results"
  done
done

python3 - "$results" <<'EOF'
import re, statistics, sys
rows = {}
for line in open(sys.argv[1]):
    f = dict(re.findall(r'(\w+)=([\w.]+)', line))
    if 'executor' not in f:
        continue
    key = (f['executor'], int(f['threads']))
    r = rows.setdefault(key, {'wall': [], 'cpu': [], 'rss': [], 'lock': [], 'discarded': [], 'last': [], 'digest': set()})
    r['wall'].append(float(f['wall']))
    r['cpu'].append(float(f['user']) + float(f['sys']))
    r['rss'].append(int(f['rss']) * 1024 / 1e9)  # time's %M is KiB
    r['lock'].append(float(f['lockWait']))
    r['discarded'].append(float(f['discarded']))
    r['last'].append(float(f['lastRound']))
    r['digest'].add(f['digest'])
def cell(values, fmt='%.2f'):
    return (fmt + ' (' + fmt + '-' + fmt + ')') % (statistics.median(values), min(values), max(values))
serial = rows.get(('serial', 1), {'digest': set()})['digest']
def report(digests):
    return 'same as serial' if digests == serial and len(digests) == 1 else 'differs: ' + ' '.join(sorted(digests))
print('| Executor | Threads | Wall, s | CPU, s | Peak RSS, GB | Lock wait, s | Discarded, s | Last round, s | Report |')
print('| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | --- |')
for (executor, threads), r in sorted(rows.items(), key=lambda kv: (['serial', 'private', 'store'].index(kv[0][0]), kv[0][1])):
    print('| %s | %d | %s | %s | %s | %.2f | %.2f | %.2f | %s |' % (
        executor, threads, cell(r['wall']), cell(r['cpu']), cell(r['rss']), statistics.median(r['lock']),
        statistics.median(r['discarded']), statistics.median(r['last']), report(r['digest'])))
# Each round runs every configuration once, so the i-th runs of two configurations share a round.
print()
print('| Threads | Store / private wall, same round |')
print('| ---: | ---: |')
for threads in sorted(t for e, t in rows if e == 'store'):
    if ('private', threads) in rows:
        ratios = [s / p for s, p in zip(rows[('store', threads)]['wall'], rows[('private', threads)]['wall'])]
        print('| %d | %s |' % (threads, cell(ratios, '%.3f')))
EOF

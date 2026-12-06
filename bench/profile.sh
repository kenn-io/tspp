#!/usr/bin/env bash
# Benchmark-led CPU (pprof) and syscall (strace) profiling harness for tspp and reference compilers.
#
# Usage:
#   bench/profile.sh cpu [--preset profile] [--hz 1000] [--top 30] [--out <file.pb>] [--cwd <dir>] [--quiet] -- <cmd...>
#   bench/profile.sh syscall [--preset profile] [--cwd <dir>] [--out <file>] [--quiet] -- <cmd...>
#   bench/profile.sh diff [--top 30] <before.pb> <after.pb>
#
# When the first token of <cmd...> is tspp, tspp-dump, or tspp-conformance, it resolves to
# build/<preset>/... and builds that target if it does not exist yet. Any other command path is run as-is,
# so `syscall` also profiles tsgo, tsrs, tsc-rs, or bun directly.
set -euo pipefail

root=$(cd "$(dirname "$0")/.." && pwd)
cleanup_files=()
cleanup_dirs=()
cleanup() {
  if ((${#cleanup_files[@]})); then
    rm -f "${cleanup_files[@]}"
  fi
  for d in "${cleanup_dirs[@]}"; do
    if [[ -d "$d" ]]; then
      find "$d" -delete 2>/dev/null || true
    fi
  done
}
trap cleanup EXIT

usage() {
  sed -n '2,11p' "$0" >&2
  exit 2
}

resolve_cmd() {
  local preset=$1
  local bin=$2
  local target=""
  local path=""
  case "$bin" in
    tspp)
      target="tspp"
      path="$root/build/$preset/src/driver/tspp"
      ;;
    tspp-dump)
      target="tspp-dump"
      path="$root/build/$preset/tools/dump/tspp-dump"
      ;;
    tspp-conformance)
      target="tspp-conformance"
      path="$root/build/$preset/tools/conformance/tspp-conformance"
      ;;
    *)
      printf '%s\n' "$bin"
      return 0
      ;;
  esac
  if [[ ! -x "$path" ]]; then
    echo "bench/profile.sh: building $target (preset=$preset)..." >&2
    cmake --preset "$preset" "$root" >&2
    cmake --build "$root/build/$preset" --target "$target" >&2
  fi
  printf '%s\n' "$path"
}

cmd_cpu() {
  local preset="profile"
  local hz="1000"
  local top="30"
  local out=""
  local cwd=""
  local quiet=0

  while (($# > 0)); do
    case "$1" in
      --preset) preset=$2; shift 2 ;;
      --hz) hz=$2; shift 2 ;;
      --top) top=$2; shift 2 ;;
      --out) out=$2; shift 2 ;;
      --cwd) cwd=$2; shift 2 ;;
      --quiet) quiet=1; shift ;;
      --) shift; break ;;
      -h|--help) usage ;;
      *) echo "bench/profile.sh cpu: unknown option '$1' (pass -- before the command)" >&2; usage ;;
    esac
  done
  (($# > 0)) || usage

  if [[ -n "$cwd" ]]; then
    if [[ ! -d "$cwd" ]] || ! (cd "$cwd" 2>/dev/null); then
      echo "bench/profile.sh cpu: cannot change directory to '$cwd'" >&2
      exit 2
    fi
  fi

  local bin
  bin=$(resolve_cmd "$preset" "$1")
  shift

  mkdir -p "$root/build/profiles"
  if [[ -z "$out" ]]; then
    out="$root/build/profiles/cpu-$(date +%Y%m%d-%H%M%S)-$$.pb"
  elif [[ "$out" != /* ]]; then
    out="$PWD/$out"
  fi
  mkdir -p "$(dirname "$out")"

  local tmp_dir
  tmp_dir=$(mktemp -d "$(dirname "$out")/.capture-XXXXXX")
  cleanup_dirs+=("$tmp_dir")
  local tmp_out="$tmp_dir/profile.pb"

  local timefile
  timefile=$(mktemp)
  cleanup_files+=("$timefile")

  local status=0
  (
    if [[ -n "$cwd" ]]; then
      cd "$cwd" || exit 126
    fi
    if ((quiet)); then
      TSPP_CPUPROFILE="$tmp_out" TSPP_CPUPROFILE_HZ="$hz" \
        /usr/bin/time -q -f 'wall=%es user=%Us sys=%Ss rss=%M KiB' -o "$timefile" \
        "$bin" "$@" >/dev/null
    else
      TSPP_CPUPROFILE="$tmp_out" TSPP_CPUPROFILE_HZ="$hz" \
        /usr/bin/time -q -f 'wall=%es user=%Us sys=%Ss rss=%M KiB' -o "$timefile" \
        "$bin" "$@"
    fi
  ) || status=$?

  echo "=== timing (exit=$status) ==="
  cat "$timefile"
  if [[ ! -s "$tmp_out" ]]; then
    echo "bench/profile.sh: command did not produce a profile (exit=$status)" >&2
    exit 1
  fi
  python3 "$root/bench/symbolize_pprof.py" "$tmp_out"
  mv -f "$tmp_out" "$out"
  echo "profile: $out"
  echo ""
  echo "=== pprof top (flat, top $top) ==="
  go tool pprof -symbolize=none -top -nodecount="$top" "$out"
  echo ""
  echo "=== pprof top (cumulative, top $top) ==="
  go tool pprof -symbolize=none -top -cum -nodecount="$top" "$out"
  echo ""
  echo "follow-up: go tool pprof -symbolize=none -list=<regex> $out"
  echo "           go tool pprof -symbolize=none -tree -nodecount=25 $out"
}

cmd_syscall() {
  local preset="profile"
  local cwd=""
  local out=""
  local quiet=0

  while (($# > 0)); do
    case "$1" in
      --preset) preset=$2; shift 2 ;;
      --cwd) cwd=$2; shift 2 ;;
      --out) out=$2; shift 2 ;;
      --quiet) quiet=1; shift ;;
      --) shift; break ;;
      -h|--help) usage ;;
      *) echo "bench/profile.sh syscall: unknown option '$1' (pass -- before the command)" >&2; usage ;;
    esac
  done
  (($# > 0)) || usage

  if [[ -n "$cwd" ]]; then
    if [[ ! -d "$cwd" ]] || ! (cd "$cwd" 2>/dev/null); then
      echo "bench/profile.sh syscall: cannot change directory to '$cwd'" >&2
      exit 2
    fi
  fi

  local bin
  bin=$(resolve_cmd "$preset" "$1")
  shift

  local tracefile
  tracefile=$(mktemp)
  local timefile
  timefile=$(mktemp)
  cleanup_files+=("$tracefile" "$timefile")

  local status=0
  (
    if [[ -n "$cwd" ]]; then
      cd "$cwd" || exit 126
    fi
    if ((quiet)); then
      /usr/bin/time -q -f 'wall=%es user=%Us sys=%Ss rss=%M KiB' -o "$timefile" \
        strace -f -c -S time -o "$tracefile" \
        "$bin" "$@" >/dev/null
    else
      /usr/bin/time -q -f 'wall=%es user=%Us sys=%Ss rss=%M KiB' -o "$timefile" \
        strace -f -c -S time -o "$tracefile" \
        "$bin" "$@"
    fi
  ) || status=$?

  echo "=== timing under strace (exit=$status) ==="
  cat "$timefile"
  if [[ ! -s "$tracefile" ]]; then
    echo "bench/profile.sh: strace did not produce a syscall summary (exit=$status)" >&2
    exit 1
  fi
  if [[ -n "$out" ]]; then
    mkdir -p "$(dirname "$out")"
    cp "$tracefile" "$out"
  fi
  echo ""
  echo "=== strace -f -c -S time ==="
  cat "$tracefile"
  if [[ -n "$out" ]]; then
    echo "saved: $out"
  fi
}

cmd_diff() {
  local top="30"
  while (($# > 0)); do
    case "$1" in
      --top) top=$2; shift 2 ;;
      -h|--help) usage ;;
      *) break ;;
    esac
  done
  (($# == 2)) || usage
  local base=$1
  local after=$2

  echo "=== pprof diff (flat, top $top): $base -> $after ==="
  go tool pprof -symbolize=none -top -nodecount="$top" -diff_base="$base" "$after"
  echo ""
  echo "=== pprof diff (cumulative, top $top): $base -> $after ==="
  go tool pprof -symbolize=none -top -cum -nodecount="$top" -diff_base="$base" "$after"
}

(($# >= 1)) || usage
sub=$1
shift
case "$sub" in
  cpu) cmd_cpu "$@" ;;
  syscall) cmd_syscall "$@" ;;
  diff) cmd_diff "$@" ;;
  *) usage ;;
esac

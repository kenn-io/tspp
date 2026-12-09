#!/usr/bin/env bash
# Set up public benchmark projects and pinned reference compilers for tspp.
#
# Usage: bench/setup.sh [--projects vscode,t3code] [--with-train] [--skip-tools] [--skip-projects]
#
# Reads pinned public GitHub repositories and commits from bench/projects.json,
# clones them shallowly into bench/.work/ (and optionally bench/.train/), and
# installs dependencies with --ignore-scripts so postinstall scripts do not run.
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd)
manifest=$here/projects.json
projects="vscode,t3code"
with_train=0
skip_tools=0
skip_projects=0

usage() {
  sed -n '2,8p' "$0" >&2
  exit 2
}

while (($# > 0)); do
  case "$1" in
    --projects)
      [[ $# -ge 2 ]] || usage
      projects=$2
      shift 2
      ;;
    --with-train)
      with_train=1
      shift
      ;;
    --skip-tools)
      skip_tools=1
      shift
      ;;
    --skip-projects)
      skip_projects=1
      shift
      ;;
    -h|--help)
      usage
      ;;
    *)
      echo "bench/setup.sh: unknown option '$1'" >&2
      usage
      ;;
  esac
done

command -v python3 >/dev/null || { echo "bench/setup.sh: python3 is required" >&2; exit 1; }
command -v git >/dev/null || { echo "bench/setup.sh: git is required" >&2; exit 1; }

if ((!skip_tools)); then
  command -v npm >/dev/null || { echo "bench/setup.sh: npm is required to install reference compilers" >&2; exit 1; }
  echo "==> Installing pinned reference compilers in bench/node_modules (npm ci)"
  npm ci --prefix "$here" --no-audit --no-fund
fi

setup_checkout() {
  local section=$1 name=$2 target_dir=$3
  local info
  info=$(python3 - "$manifest" "$section" "$name" <<'PY'
import json, shlex, sys
data = json.load(open(sys.argv[1]))
group = data.get(sys.argv[2], {})
if sys.argv[3] not in group:
    sys.exit(f"unknown {sys.argv[2]} entry: {sys.argv[3]}")
entry = group[sys.argv[3]]
print(shlex.quote(entry["repo"]))
print(shlex.quote(entry["commit"]))
print(shlex.quote(entry["config"]))
print(" ".join(shlex.quote(tok) for tok in entry["install"]))
PY
)
  local repo commit config install_cmd
  {
    read -r repo
    read -r commit
    read -r config
    read -r install_cmd
  } <<<"$info"
  eval "repo=$repo; commit=$commit; config=$config"

  echo "==> Preparing $section/$name ($commit) in $target_dir"
  local current=""
  if [[ -d "$target_dir/.git" ]]; then
    current=$(git -C "$target_dir" rev-parse HEAD 2>/dev/null || true)
  fi
  if [[ "$current" != "$commit" ]]; then
    mkdir -p "$target_dir"
    if [[ ! -d "$target_dir/.git" ]]; then
      git -C "$target_dir" init -q
    fi
    git -C "$target_dir" remote remove origin 2>/dev/null || true
    git -C "$target_dir" remote add origin "$repo"
    git -C "$target_dir" fetch --depth 1 origin "$commit"
    git -C "$target_dir" checkout --force --detach FETCH_HEAD
  else
    echo "    commit already checked out"
  fi

  local stamp_file="$target_dir/node_modules/.tspp-bench-installed"
  local lock_hash="none"
  for lockfile in "$target_dir/package-lock.json" "$target_dir/pnpm-lock.yaml"; do
    if [[ -f "$lockfile" ]]; then
      lock_hash=$(sha256sum "$lockfile" | awk '{print $1}')
      break
    fi
  done
  local expected_stamp="$commit $lock_hash"
  local installed_stamp=""
  if [[ -f "$stamp_file" ]]; then
    installed_stamp=$(cat "$stamp_file" 2>/dev/null || true)
  fi

  if [[ ! -d "$target_dir/node_modules" || "$installed_stamp" != "$expected_stamp" ]]; then
    local pkg_mgr
    pkg_mgr=$(eval "set -- $install_cmd; printf '%s' \"\$1\"")
    if ! command -v "$pkg_mgr" >/dev/null 2>&1; then
      if [[ "$pkg_mgr" == "pnpm" ]] && command -v corepack >/dev/null 2>&1; then
        echo "    pnpm not in PATH; trying corepack pnpm"
        install_cmd="corepack $install_cmd"
      else
        echo "bench/setup.sh: '$pkg_mgr' is required to install dependencies for $name" >&2
        exit 1
      fi
    fi
    echo "    installing dependencies: $install_cmd"
    rm -f "$stamp_file"
    (cd "$target_dir" && eval "$install_cmd")
    printf '%s\n' "$expected_stamp" >"$stamp_file"
  else
    echo "    dependencies up to date for $commit"
  fi

  if [[ ! -f "$target_dir/$config" ]]; then
    echo "bench/setup.sh: expected tsconfig missing: $target_dir/$config" >&2
    exit 1
  fi
}

if ((!skip_projects)); then
  IFS=',' read -ra names <<<"$projects"
  for name in "${names[@]}"; do
    [[ -n "$name" ]] || continue
    setup_checkout projects "$name" "$here/.work/$name"
  done
fi

if ((with_train)); then
  setup_checkout train typescript "$here/.train/typescript"
fi

echo ""
echo "Benchmark environment ready."
if ! command -v bun >/dev/null 2>&1; then
  echo "Note: 'bun' is not in PATH (optional; install Bun to include bun check in comparisons)."
fi
echo "Next: python3 bench/run.py --rounds 3"

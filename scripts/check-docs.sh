#!/usr/bin/env bash
# Check working-tree Markdown against HEAD locally or the PR base in CI. Run it with `mise run check-docs [base]`.
set -euo pipefail
cd "$(git rev-parse --show-toplevel)"
base=$(git rev-parse --verify --end-of-options "${1-HEAD}^{commit}")

# Keep Git failures visible and filenames intact, including embedded newlines.
paths=$(mktemp)
trap 'rm -f "$paths"' EXIT
git diff --name-only -z --no-renames --diff-filter=AMT "$base" -- '*.md' > "$paths"
files=()
while IFS= read -r -d '' path; do
    files+=("$path")
done < "$paths"
(( ${#files[@]} )) || exit 0

if ! kennlint frontmatter -changed "$base" -exclude CONTRIBUTING.md -- "${files[@]}"; then
    echo 'Check type, title, description and generated. For substantive edits, update generated.by and generated.at (UTC).' >&2
    echo 'See https://github.com/kenn-io/kit/blob/main/docs/adopting-docs.md' >&2
    exit 1
fi

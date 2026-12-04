#!/usr/bin/env bash
set -euo pipefail
cd "$(git rev-parse --show-toplevel)"

readonly required=23.1.5
formatter=${CLANG_FORMAT:-clang-format}
mode=${1:---check}

case "$mode" in
    --write | --check | --staged) ;;
    *) echo "Usage: $0 [--check|--write|--staged]" >&2; exit 2 ;;
esac

version=$("$formatter" --version 2>/dev/null || true)
if [[ " $version " != *" $required "* ]]; then
    echo "clang-format $required is required (found: ${version:-none}). Set CLANG_FORMAT to its path." >&2
    exit 1
fi

patterns=('*.c' '*.cc' '*.cpp' '*.cxx' '*.h' '*.hh' '*.hpp' '*.hxx' '*.inc' '*.inl' '*.ipp' ':(exclude)vendor/**')

# --staged checks what is about to be committed, not what is in the working tree.
if [[ "$mode" == --staged ]]; then
    status=0
    while IFS= read -r -d '' file; do
        git show ":$file" | "$formatter" --style=file --assume-filename="$file" --dry-run --Werror || {
            echo "unformatted: $file" >&2
            status=1
        }
    done < <(git diff --cached --name-only --diff-filter=ACMR -z -- "${patterns[@]}")
    if ((status)); then echo "Run: bash tools/format.sh --write, then stage the result." >&2; fi
    exit $status
fi

args=(--dry-run --Werror)
if [[ "$mode" == --write ]]; then args=(-i); fi

# Git omits ignored build products and does not descend into submodules.
git ls-files --cached --others --exclude-standard -z -- "${patterns[@]}" |
    while IFS= read -r -d '' file; do
        if [[ -f "$file" && ! -L "$file" ]]; then printf '%s\0' "$file"; fi
    done |
    xargs -0 -r "$formatter" --style=file "${args[@]}" --

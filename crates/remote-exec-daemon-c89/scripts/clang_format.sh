#!/bin/sh
set -eu

usage() {
    echo "usage: $0 check|format" >&2
    exit 2
}

if [ "$#" -ne 1 ]; then
    usage
fi

mode=$1
case "$mode" in
    check)
        set -- --dry-run --Werror
        ;;
    format)
        set -- -i
        ;;
    *)
        usage
        ;;
esac

: "${CLANG_FORMAT:=clang-format}"

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
project_root=$(CDPATH= cd -- "$script_dir/.." && pwd)
style="$project_root/.clang-format"

find "$project_root/include" "$project_root/src" "$project_root/tests" \
    "$project_root/tools/supervisor" \
    -type f \
    \( -name '*.c' -o -name '*.h' \) \
    -print0 |
    xargs -0 "$CLANG_FORMAT" "$@" "-style=file:$style"

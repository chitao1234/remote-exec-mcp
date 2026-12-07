#!/bin/sh
set -eu

if [ "$#" -lt 1 ]; then
    echo "usage: $0 <output> [content-lines...]" >&2
    exit 2
fi

output=$1
shift
mkdir -p "$(dirname "$output")"
temporary=$output.tmp.$$
trap 'rm -f "$temporary"' EXIT HUP INT TERM
if [ "$#" -eq 0 ]; then
    cat > "$temporary"
else
    printf '%s\n' "$@" > "$temporary"
fi
if cmp -s "$temporary" "$output"; then
    exit 0
fi
mv -f "$temporary" "$output"

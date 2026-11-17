#!/bin/sh
set -eu

if [ "$#" -lt 2 ]; then
    echo "usage: $0 <output-stamp> <linked-output> [link-input ...]" >&2
    exit 2
fi

output=$1
linked_output=$2
shift 2
mkdir -p "$(dirname "$output")"
temporary=$output.tmp.$$
trap 'rm -f "$temporary"' EXIT HUP INT TERM
printf '%s\n' "$@" > "$temporary"
if ! cmp -s "$temporary" "$output"; then
    # BSD make can compare timestamps with only second precision. Invalidate
    # this generated output on an actual configuration change, so even two
    # provider switches within one second cannot retain the previous binary.
    rm -f "$linked_output"
    mv "$temporary" "$output"
fi

#!/bin/sh
set -eu

if [ "$#" -ne 2 ]; then
    echo "usage: $0 <dependency-file> <object-target>" >&2
    exit 2
fi

dependency=$1
object=$2
temporary=$dependency.tmp.$$
trap 'rm -f "$temporary"' EXIT HUP INT TERM

# Older GCC -MMD emits only the object basename and has no -MT option. Keep
# its dependency/phony rules intact and bind the first rule to the real object.
REX_DEP_TARGET=$object awk '
    NR == 1 {
        colon = index($0, ":")
        if (colon == 0)
            exit 1
        print ENVIRON["REX_DEP_TARGET"] substr($0, colon)
        next
    }
    { print }
    END { if (NR == 0) exit 1 }
' "$dependency" > "$temporary"
mv -f "$temporary" "$dependency"

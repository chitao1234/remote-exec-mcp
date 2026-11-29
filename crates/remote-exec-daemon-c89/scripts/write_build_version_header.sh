#!/bin/sh
set -eu

if [ "$#" -ne 1 ]; then
    echo "usage: $0 <output-header>" >&2
    exit 2
fi

output=$1
script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
project_dir=$(CDPATH= cd -- "$script_dir/../../.." && pwd)
cargo_toml=$project_dir/Cargo.toml

version=$(awk '
    /^\[workspace\.package\]/ { in_section = 1; next }
    /^\[/ { in_section = 0 }
    in_section && /^version[[:space:]]*=/ {
        line = $0
        sub(/^[^=]*=[[:space:]]*"/, "", line)
        sub(/".*$/, "", line)
        print line
        exit
    }
' "$cargo_toml")
if [ -z "$version" ]; then
    echo "cannot read workspace version from $cargo_toml" >&2
    exit 1
fi

revision=$(git -C "$project_dir" rev-parse --short=12 HEAD 2>/dev/null || :)
build_date=$(date -u +%Y%m%d)
case "$revision" in
    ''|*[!0-9a-fA-F]*) metadata="+c89.$build_date" ;;
    *) metadata="+c89.g$revision.$build_date" ;;
esac

mkdir -p "$(dirname -- "$output")"
temporary=$output.tmp.$$
trap 'rm -f "$temporary"' EXIT HUP INT TERM
printf '#ifndef REX_BUILD_VERSION_H\n#define REX_BUILD_VERSION_H\n\n#define REX_BUILD_VERSION "%s%s"\n\n#endif\n' \
    "$version" "$metadata" > "$temporary"

# Preserve the timestamp when the content is unchanged so dependents are not
# rebuilt on every make invocation.
if cmp -s "$temporary" "$output"; then
    rm -f "$temporary"
    exit 0
fi
mv -f "$temporary" "$output"

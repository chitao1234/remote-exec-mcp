#!/bin/sh
set -eu

build_dir=$1
shift
stamp=$build_dir/build.config
mkdir -p "$build_dir"
temporary=$stamp.tmp.$$
trap 'rm -f "$temporary"' EXIT HUP INT TERM
printf '%s\n' "$@" > "$temporary"

if [ ! -f "$stamp" ]; then
    if [ -d "$build_dir/obj" ]; then
        printf '%s\n' "Existing build outputs in $build_dir have no build configuration. Use a new BUILD_DIR or clean this directory." >&2
        exit 1
    fi
    (set -C; cat "$temporary" > "$stamp") 2>/dev/null || :
fi
if ! cmp -s "$temporary" "$stamp"; then
    printf '%s\n' "Build configuration differs in $build_dir. Use a new BUILD_DIR or clean this directory." >&2
    exit 1
fi

#!/bin/sh
set -eu

usage() {
    echo "usage: $0 MAP BUNDLE FIXTURE_DIR NAMES_FILE" >&2
    exit 2
}

[ "$#" -eq 4 ] || usage

map=$1
bundle=$2
fixture_dir=$3
names_file=$4

rm -rf "$bundle/$fixture_dir" "$bundle/$names_file"
mkdir -p "$bundle/$fixture_dir"

while IFS='|' read -r logical physical source; do
    [ -n "$logical" ] || continue
    mkdir -p "$(dirname "$bundle/$physical")"
    cp "$source" "$bundle/$physical"
done < "$map"

awk -F'|' '{print $1 "|" $2}' "$map" > "$bundle/$names_file"

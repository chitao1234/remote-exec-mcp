#!/bin/sh
set -eu

usage() {
    echo "usage: $0 --output FILE --source LOGICAL=DIR [--source LOGICAL=DIR ...]" >&2
    exit 2
}

output=
tmp_sources=${TMPDIR:-/tmp}/bundle83-sources.$$
tmp_entries=${TMPDIR:-/tmp}/bundle83-entries.$$
tmp_sorted=${TMPDIR:-/tmp}/bundle83-sorted.$$
tmp_output=${TMPDIR:-/tmp}/bundle83-output.$$
trap 'rm -f "$tmp_sources" "$tmp_entries" "$tmp_sorted" "$tmp_output"' EXIT HUP INT TERM

: > "$tmp_sources"
: > "$tmp_entries"

while [ "$#" -gt 0 ]; do
    case "$1" in
        --output)
            [ "$#" -ge 2 ] || usage
            output=$2
            shift 2
            ;;
        --source)
            [ "$#" -ge 2 ] || usage
            printf '%s\n' "$2" >> "$tmp_sources"
            shift 2
            ;;
        *)
            usage
            ;;
    esac
done

[ -n "$output" ] || usage
[ -s "$tmp_sources" ] || usage

while IFS= read -r source; do
    [ -n "$source" ] || continue
    prefix=${source%%=*}
    directory=${source#*=}
    if [ ! -d "$directory" ]; then
        echo "bundle83: missing fixture directory: $directory" >&2
        exit 1
    fi
    find "$directory" -type f -print | while IFS= read -r file; do
        relative=${file#"$directory"/}
        printf '%s/%s|%s\n' "$prefix" "$relative" "$file" >> "$tmp_entries"
    done
done < "$tmp_sources"

LC_ALL=C sort "$tmp_entries" > "$tmp_sorted"

serial=0
: > "$tmp_output"
while IFS='|' read -r logical source; do
    serial=$((serial + 1))
    if [ "$serial" -gt 9999999 ]; then
        echo "bundle83: fixture namespace exhausted" >&2
        exit 1
    fi
    printf '%s|FX/F%07d|%s\n' "$logical" "$serial" "$source" >> "$tmp_output"
done < "$tmp_sorted"

mv "$tmp_output" "$output"

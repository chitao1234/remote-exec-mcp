#!/bin/sh
set -eu

if [ "$#" -ne 1 ]; then
    echo "usage: $0 BUNDLE_DIR" >&2
    exit 2
fi

bundle=$1
failed=0

valid_component() {
    awk -v name="$1" 'BEGIN {
        if (name ~ /\./) {
            count = split(name, parts, ".")
            if (count != 2) exit 1
            base = parts[1]
            ext = parts[2]
        } else {
            base = name
            ext = ""
        }
        if (length(base) < 1 || length(base) > 8) exit 1
        if (base !~ /^[A-Za-z0-9_-]+$/) exit 1
        if (ext != "") {
            if (length(ext) < 1 || length(ext) > 3) exit 1
            if (ext !~ /^[A-Za-z0-9]+$/) exit 1
        }
        upper = toupper(base)
        if (upper == "CON" || upper == "PRN" || upper == "AUX" || upper == "NUL") exit 1
        if (upper ~ /^(COM|LPT)[1-9]$/) exit 1
    }'
}

while IFS= read -r path; do
    relative=${path#"$bundle"/}
    old_ifs=$IFS
    IFS=/
    set -- $relative
    IFS=$old_ifs
    for component do
        if ! valid_component "$component"; then
            echo "bundle83: invalid 8.3 component: $relative ($component)" >&2
            failed=1
        fi
    done
done <<EOF
$(find "$bundle" -mindepth 1 -print)
EOF

names_file="$bundle/NAMES.TXT"
if [ ! -f "$names_file" ]; then
    echo "bundle83: missing NAMES.TXT" >&2
    exit 1
fi

while IFS='|' read -r logical physical; do
    [ -n "$logical" ] || continue
    if [ ! -f "$bundle/$physical" ]; then
        echo "bundle83: missing mapped fixture: $physical" >&2
        failed=1
    fi
done < "$names_file"

exit "$failed"

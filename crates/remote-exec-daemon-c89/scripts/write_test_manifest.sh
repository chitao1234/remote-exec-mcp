#!/bin/sh
set -eu

if [ "$#" -ne 3 ]; then
    echo "usage: $0 <output> <posix|os2> <suite-list>" >&2
    exit 2
fi

output=$1
platform=$2
input=$3
case "$platform" in
    posix|fake) prefix=./; suffix=; config=./daemon-c89.example.ini ;;
    os2) prefix=; suffix=.exe; config= ;;
    *) echo "unsupported manifest platform: $platform" >&2; exit 2 ;;
esac

mkdir -p "$(dirname "$output")"
temporary=$output.manifest.$$
trap 'rm -f "$temporary"' EXIT HUP INT TERM
awk -v platform="$platform" -v prefix="$prefix" -v suffix="$suffix" -v config="$config" '
    /^[ \t]*(#|$)/ { next }
    {
        if (NF < 3 || ($1 != "all" && $1 != "posix" && $1 != "os2")) {
            print "invalid suite row at line " NR > "/dev/stderr"
            exit 1
        }
        if ($1 != "all" && $1 != platform)
            next
        name = $2
        command = prefix $3 suffix
        if (seen[name]++) {
            print "duplicate suite: " name > "/dev/stderr"
            exit 1
        }
        $1 = $2 = $3 = ""
        sub(/^[ \t]+/, "")
        gsub(/@SELF_CONFIG@/, config)
        sub(/[ \t]+$/, "")
        print name " " command ($0 == "" ? "" : " " $0)
    }
' "$input" > "$temporary"
script_dir=$(CDPATH= cd -- "$(dirname "$0")" && pwd)
sh "$script_dir/write_if_changed.sh" "$output" < "$temporary"

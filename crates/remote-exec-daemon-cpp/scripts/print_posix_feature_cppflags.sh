#!/bin/sh
set -eu

: "${HOST_CXX:=c++}"
: "${PROBE_CPPFLAGS:=}"
: "${PROBE_CXXFLAGS:=-std=c++11 -O2 -Wall -Wextra -pthread}"
: "${PROBE_LDFLAGS:=}"
: "${PROBE_LDLIBS:=}"

tmp_dir=${TMPDIR:-/tmp}/remote-exec-cpp-feature-cppflags.$$
source=$tmp_dir/probe.cpp
object=$tmp_dir/probe.o
mkdir -p "$tmp_dir"
trap 'rm -rf "$tmp_dir"' EXIT HUP INT TERM

cat > "$source" <<'EOF'
#include <netdb.h>

int main() {
    char host[NI_MAXHOST];
    char service[NI_MAXSERV];
    host[0] = '\0';
    service[0] = '\0';
    return host[0] + service[0];
}
EOF

feature_flags=
for flags in "" "-D_DEFAULT_SOURCE"; do
    if $HOST_CXX $PROBE_CPPFLAGS $flags $PROBE_CXXFLAGS -c -o "$object" "$source" >/dev/null 2>&1; then
        feature_flags=$flags
        break
    fi
done

# Verify the ABI with the same interfaces used by file metadata and storage.
# These programs are linked but never executed, including during cross builds.
probe_abi() {
    abi_source=$1
    shift
    $HOST_CXX $PROBE_CPPFLAGS $feature_flags "$@" $PROBE_CXXFLAGS \
        -o "$tmp_dir/probe" "$abi_source" $PROBE_LDFLAGS $PROBE_LDLIBS >/dev/null 2>&1
}

offset_source=$tmp_dir/offset.cpp
cat > "$offset_source" <<'EOF'
#include <stdio.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
static_assert(sizeof(off_t) >= 8, "64-bit file offsets required by this probe");
static_assert(sizeof(((struct stat*)0)->st_size) >= 8, "stat must expose 64-bit file sizes");
int main() {
    struct stat info;
    return stat(".", &info) + fstat(-1, &info) + ftruncate(-1, 0) + (lseek(-1, 0, SEEK_SET) < 0);
}
EOF
offset_flags=
if ! probe_abi "$offset_source" && probe_abi "$offset_source" -D_FILE_OFFSET_BITS=64; then
    offset_flags=-D_FILE_OFFSET_BITS=64
fi

time_source=$tmp_dir/time.cpp
cat > "$time_source" <<'EOF'
#include <sys/stat.h>
#include <time.h>
static_assert(sizeof(time_t) >= 8, "64-bit time required by this probe");
static_assert(sizeof(((struct stat*)0)->st_mtime) >= 8, "stat must expose 64-bit timestamps");
int main() {
    struct stat info;
    return stat(".", &info) + (time(0) == (time_t)-1);
}
EOF
time_flags=
if ! probe_abi "$time_source" $offset_flags; then
    if probe_abi "$time_source" $offset_flags -D_TIME_BITS=64; then
        time_flags=-D_TIME_BITS=64
    elif [ -z "$offset_flags" ] \
        && probe_abi "$time_source" -D_FILE_OFFSET_BITS=64 -D_TIME_BITS=64 \
        && probe_abi "$offset_source" -D_FILE_OFFSET_BITS=64 -D_TIME_BITS=64; then
        offset_flags=-D_FILE_OFFSET_BITS=64
        time_flags=-D_TIME_BITS=64
    fi
fi

printf '%s\n' "$feature_flags $offset_flags $time_flags"

#!/bin/sh
set -eu

provider=${1:?TLS provider must be mbedtls or polarssl}
case "$provider" in
    mbedtls|polarssl) ;;
    *) echo "unsupported TLS probe provider '$provider'" >&2; exit 1 ;;
esac
if [ -n "${PROBE_ROOT:-}" ]; then
    if [ ! -f "$PROBE_ROOT/include/$provider/ssl.h" ]; then
        echo "$provider TLS headers not found under the selected root '$PROBE_ROOT'" >&2
        exit 1
    fi
fi
: "${HOST_CXX:=c++}"
: "${PROBE_CPPFLAGS:=}"
: "${PROBE_CXXFLAGS:=-std=c++11 -O2 -Wall -Wextra -pthread}"
: "${PROBE_LDFLAGS:=}"
: "${PROBE_LDLIBS:=}"

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
tmp_dir=$(mktemp -d "${TMPDIR:-/tmp}/remote-exec-cpp-$provider.XXXXXXXX")
trap 'rm -rf "$tmp_dir"' EXIT HUP INT TERM

# Preserve compiler/linker diagnostics for an explicitly selected provider.
# Probe by compilation and linking only, including for Windows cross builds.
if ! $HOST_CXX $PROBE_CPPFLAGS $PROBE_CXXFLAGS \
    -o "$tmp_dir/probe" "$script_dir/probe_mbedtls.cpp" \
    $PROBE_LDFLAGS $PROBE_LDLIBS; then
    echo "$provider TLS capability probe failed; check the selected headers, crypto/threading configuration and libraries" >&2
    exit 1
fi

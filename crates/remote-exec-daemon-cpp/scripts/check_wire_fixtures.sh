#!/bin/sh
set -eu

: "${CXX:=c++}"
: "${CXXFLAGS:=-std=c++11 -Wall -Wextra -Werror}"
: "${MAKE:=make}"

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
project_root=$(CDPATH= cd -- "$script_dir/.." && pwd)
tmp_dir=$(mktemp -d)
trap 'rm -rf "$tmp_dir"' EXIT INT TERM

# Use the same inventory and source lists as local checks and test bundles.
"$MAKE" -C "$project_root" \
    BUILD_DIR="$tmp_dir" HOST_CXX="$CXX" \
    PROD_CXXFLAGS="$CXXFLAGS" TEST_CXXFLAGS="$CXXFLAGS" \
    TLS=off TEXT_ENCODING=off \
    test-host-wire-codecs test-host-id-tlv-extensions

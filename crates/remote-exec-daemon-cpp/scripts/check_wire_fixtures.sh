#!/bin/sh
set -eu

: "${CXX:=c++}"
: "${CXXFLAGS:=-std=c++11 -Wall -Wextra -Werror}"

script_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
project_root=$(CDPATH= cd -- "$script_dir/.." && pwd)
repo_root=$(CDPATH= cd -- "$project_root/../.." && pwd)
fixture_dir="$repo_root/crates/remote-exec-proto/tests/fixtures"

tmp_dir=$(mktemp -d)
trap 'rm -rf "$tmp_dir"' EXIT INT TERM

# shellcheck disable=SC2086
"$CXX" $CXXFLAGS \
    -I "$project_root/include" \
    -I "$project_root/third_party" \
    "$project_root/src/generated/wire_codecs.cpp" \
    "$project_root/src/mux/envelope.cpp" \
    "$project_root/tests/generated_wire_smoke.cpp" \
    -o "$tmp_dir/wire_smoke"

"$tmp_dir/wire_smoke" "$fixture_dir"

# Keep open binary extension values on the same Rust/C++ fixture gate.
# shellcheck disable=SC2086
"$CXX" $CXXFLAGS \
    -I "$project_root/include" \
    -I "$project_root/third_party" \
    -I "$project_root/tests" \
    "$project_root/tests/test_id_tlv_extensions.cpp" \
    -o "$tmp_dir/extensions_smoke"

"$tmp_dir/extensions_smoke" "$fixture_dir/extension_vectors.txt"

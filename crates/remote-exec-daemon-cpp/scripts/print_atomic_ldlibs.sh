#!/bin/sh
set -eu

: "${HOST_CXX:=c++}"
: "${PROBE_CPPFLAGS:=}"
: "${PROBE_CXXFLAGS:=-std=c++11 -O2}"
: "${PROBE_LDFLAGS:=}"
: "${PROBE_LDLIBS:=}"
: "${PROBE_ATOMIC_LDLIBS:=-latomic}"

tmp_dir=${TMPDIR:-/tmp}/remote-exec-cpp-atomic-libs.$$
source=$tmp_dir/probe.cpp
binary=$tmp_dir/probe
mkdir -p "$tmp_dir"
trap 'rm -rf "$tmp_dir"' EXIT HUP INT TERM

cat > "$source" <<'EOF'
#include <atomic>
#include <cstdint>

std::atomic<std::uint64_t> value(1U);

extern "C" std::uint64_t atomic_link_probe(std::uint64_t input) {
    const std::uint64_t previous = value.fetch_add(input);
    std::uint64_t expected = previous;
    value.compare_exchange_strong(expected, previous + 1U);
    return value.exchange(previous + 2U);
}

int main(int argc, char**) {
    value.store(static_cast<std::uint64_t>(argc));
    return static_cast<int>(atomic_link_probe(1U) + value.load());
}
EOF

link_probe() {
    extra_libs=$1
    # Intentional word splitting allows callers to pass the same flag lists
    # used by the real build rules.
    # shellcheck disable=SC2086
    $HOST_CXX $PROBE_CPPFLAGS $PROBE_CXXFLAGS -o "$binary" "$source" \
        $PROBE_LDFLAGS $PROBE_LDLIBS $extra_libs >/dev/null 2>&1
}

if link_probe ""; then
    printf '\n'
elif link_probe "$PROBE_ATOMIC_LDLIBS"; then
    printf '%s\n' "$PROBE_ATOMIC_LDLIBS"
else
    # Let the final daemon/test link produce the useful diagnostic.
    printf '\n'
fi

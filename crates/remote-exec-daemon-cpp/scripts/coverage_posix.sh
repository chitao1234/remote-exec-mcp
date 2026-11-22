#!/usr/bin/env bash
set -euo pipefail

if [[ ${1:-} == --help || $# -gt 1 ]]; then
    printf 'Usage: %s [output-parent-directory]\n' "${0##*/}"
    if [[ $# -gt 1 ]]; then
        exit 2
    fi
    exit 0
fi

export LC_ALL=C
unset GCOV_PREFIX GCOV_PREFIX_STRIP
project_dir=$(cd -- "$(dirname -- "$0")/.." && pwd -P)
output_parent=${1:-"$project_dir/build/coverage-posix"}
cxx=${HOST_CXX:-g++}
gcov_tool=${GCOV:-gcov}
jobs=${COVERAGE_JOBS:-$(getconf _NPROCESSORS_ONLN)}

for program in "$cxx" "$gcov_tool" make lcov genhtml; do
    if ! command -v "$program" >/dev/null; then
        printf 'Missing coverage dependency: %s\n' "$program" >&2
        exit 1
    fi
done
gcov_merge=$("$cxx" -print-prog-name=gcov-tool)
if ! command -v "$gcov_merge" >/dev/null; then
    printf 'Missing coverage dependency: %s\n' "$gcov_merge" >&2
    exit 1
fi

mkdir -p -- "$output_parent"
output_parent=$(cd -- "$output_parent" && pwd -P)
run_dir=$(mktemp -d "$output_parent/run.XXXXXXXX")
build_dir="$run_dir/build"
bundle_dir="$run_dir/bundle"
reports="$run_dir/reports"
mkdir "$reports"
printf 'Coverage run: %s\n' "$run_dir"

# Compile common sources with the same test hooks in both coverage binaries.
# LCOV branch IDs depend on the compiler graph, including conditional code.
flags='-std=c++11 -O0 -g --coverage -fprofile-update=atomic -fprofile-dir=%q{CPP_BUNDLE_GCOV_DIR}/%p -Wall -Wextra -DREMOTE_EXEC_CPP_TESTING'
{
    printf 'Commit: '
    git -C "$project_dir" rev-parse HEAD
    printf 'Build: POSIX, TLS=openssl, TEXT_ENCODING=on\n'
    printf 'Flags: %s\n' "$flags"
    "$cxx" --version
    "$gcov_tool" --version
    "$gcov_merge" --version
    lcov --version
} >"$reports/build-info.txt"

if ! make -C "$project_dir" -j"$jobs" BUILD_DIR="$build_dir" TEST_BUNDLE_DIR="$bundle_dir" \
    HOST_CXX="$cxx" OPENSSL_BUILD_TAG=coverage TLS=openssl TEXT_ENCODING=on \
    PROD_CXXFLAGS="$flags" TEST_CXXFLAGS="$flags" test-bundle-posix \
    >"$reports/build.log" 2>&1; then
    tail -n 40 "$reports/build.log" >&2
    exit 1
fi
if ! grep -Fq -- '-fprofile-dir=%q{CPP_BUNDLE_GCOV_DIR}/%p' "$reports/build.log"; then
    printf 'The coverage profile directory flag was not applied to the build.\n' >&2
    exit 1
fi

# Forked children can inherit counters, so retain LCOV's conservative handling
# when a source line has both non-zero and unexecuted basic-block counts.
# Capture the two builds independently, including objects with no run counters.
lcov_options=(--config-file /dev/null --branch-coverage --function-coverage)
capture_options=(--gcov-tool "$gcov_tool" --base-directory "$project_dir"
    --rc geninfo_unexecuted_blocks=1 --include "$project_dir/src/*")
for variant in test prod; do
    object_dir="$build_dir/obj/host-$variant-openssl-coverage-textenc/src"
    variant_capture=("${capture_options[@]}")
    if [[ $variant == test ]]; then
        variant_capture+=(--ignore-errors unused --exclude "$project_dir/src/generated/*")
    fi
    lcov "${lcov_options[@]}" "${variant_capture[@]}" --capture --initial \
        --directory "$object_dir" --output-file "$run_dir/$variant.initial.info"
done

(
    cd "$bundle_dir"
    export CPP_BUNDLE_GCOV_DIR="$run_dir/counters"
    export GCOV_ERROR_FILE="$reports/gcov-errors.log" GCOV_EXIT_AT_ERROR=1
    ./run-tests
) 2>&1 | tee "$reports/tests.log"
if [[ -s "$reports/gcov-errors.log" ]]; then
    cat "$reports/gcov-errors.log" >&2
    exit 1
fi
if grep -Fq 'libgcov profiling error:' "$reports/tests.log"; then
    printf 'The test bundle reported a gcov counter write/merge failure.\n' >&2
    exit 1
fi

# Forked tests can dump counters from multiple processes for the same object.
# Merge their separate profiles offline, then put the data beside the notes.
shopt -s nullglob
profiles=("$run_dir"/counters/*/)
if ((${#profiles[@]} == 0)); then
    printf 'The test bundle wrote no coverage counters.\n' >&2
    exit 1
fi
if ! find "$run_dir/counters" -path '*/tests/test_mux_connection.gcda' -print -quit | grep -q .; then
    printf 'The mux-connection test produced no isolated coverage counter.\n' >&2
    exit 1
fi
{
    for profile in "${profiles[@]}"; do
        count=$(find "$profile" -name '*.gcda' -type f | wc -l)
        printf '%s %s\n' "${profile%/}" "$count"
    done
} >"$reports/process-profiles.txt"
merged=${profiles[0]%/}
for profile in "${profiles[@]:1}"; do
    next=$(mktemp -d "$run_dir/merge.XXXXXXXX")
    "$gcov_merge" merge "$merged" "$profile" --output "$next"
    if [[ $merged == "$run_dir"/merge.* ]]; then
        find "$merged" -depth -delete
    fi
    merged=$next
done
cp -R "$merged$build_dir/obj/." "$build_dir/obj/"

for variant in test prod; do
    object_dir="$build_dir/obj/host-$variant-openssl-coverage-textenc/src"
    variant_capture=("${capture_options[@]}")
    if [[ $variant == test ]]; then
        variant_capture+=(--ignore-errors unused --exclude "$project_dir/src/generated/*")
    fi
    lcov "${lcov_options[@]}" "${variant_capture[@]}" --capture \
        --directory "$object_dir" --output-file "$run_dir/$variant.run.info"
    lcov "${lcov_options[@]}" --add-tracefile "$run_dir/$variant.initial.info" \
        --add-tracefile "$run_dir/$variant.run.info" --output-file "$reports/$variant.info"
done

lcov "${lcov_options[@]}" --add-tracefile "$reports/test.info" \
    --add-tracefile "$reports/prod.info" --output-file "$reports/combined.info"
genhtml "${lcov_options[@]}" --prefix "$project_dir" --title "C++ POSIX bundle" \
    --output-directory "$reports/combined" "$reports/combined.info"

{
    printf 'Combined coverage from test and executable runs\n'
    lcov "${lcov_options[@]}" --summary "$reports/combined.info"
} 2>&1 | tee "$reports/summary.txt"
printf 'Coverage reports: %s\n' "$reports"

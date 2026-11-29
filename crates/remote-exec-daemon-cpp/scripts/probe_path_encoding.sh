#!/bin/sh
set -eu

case ${1:-} in
    cppflags|ldlibs) mode=$1 ;;
    *) echo "usage: $0 cppflags|ldlibs" >&2; exit 2 ;;
esac

: "${CXX:=c++}"
: "${PROBE_CPPFLAGS:=}"
: "${PROBE_CXXFLAGS:=-std=c++11 -O2}"
: "${PROBE_LDFLAGS:=}"
: "${PROBE_LDLIBS:=}"
: "${PROBE_ICONV_CPPFLAGS:=}"

task_dir=${TMPDIR:-/tmp}/remote-exec-cpp-path-encoding.$$
mkdir -p "$task_dir"
trap 'rm -rf "$task_dir"' EXIT HUP INT TERM
source=$task_dir/probe.cpp
binary=$task_dir/probe

# Include the actual header: GNU libiconv can map the public names to its
# libiconv_* exports. All probes link but never execute, including cross builds.
cat > "$source" <<'EOF'
#include <iconv.h>
int main(int argc, char** argv) {
    iconv_t converter = iconv_open("UTF-8", argc > 1 ? argv[1] : "UTF-8");
    const size_t converted = iconv(converter, nullptr, nullptr, nullptr, nullptr);
    return iconv_close(converter) + (converted == static_cast<size_t>(-1));
}
EOF

link_probe() {
    extra_flags=$1
    extra_libs=$2
    # The flag lists intentionally follow the splitting used by make recipes.
    # shellcheck disable=SC2086
    $CXX $PROBE_CPPFLAGS $PROBE_ICONV_CPPFLAGS $extra_flags $PROBE_CXXFLAGS \
        -o "$binary" "$source" $PROBE_LDFLAGS $PROBE_LDLIBS $extra_libs >/dev/null 2>&1
}

iconv_found=false
iconv_libs=
if [ "${PROBE_ICONV_LDLIBS+x}" = x ]; then
    if link_probe "" "$PROBE_ICONV_LDLIBS"; then
        iconv_found=true
        iconv_libs=$PROBE_ICONV_LDLIBS
    fi
else
    for candidate in "" "-liconv" "-liconv -lcharset"; do
        if link_probe "" "$candidate"; then
            iconv_found=true
            iconv_libs=$candidate
            break
        fi
    done
fi

if [ "$mode" = ldlibs ]; then
    printf '%s\n' "$iconv_libs"
    exit 0
fi

flags=
if [ "$iconv_found" = true ]; then
    flags=-DREMOTE_EXEC_CPP_HAS_POSIX_ICONV
fi

cat > "$source" <<'EOF'
#include <locale.h>
#include <langinfo.h>
int main() {
    locale_t locale = newlocale(LC_CTYPE_MASK, "", static_cast<locale_t>(nullptr));
    const char* codeset = nl_langinfo_l(CODESET, locale);
    const int result = codeset == nullptr;
    freelocale(locale);
    return result;
}
EOF
for locale_flags in "" "-D_GNU_SOURCE"; do
    if link_probe "$locale_flags" ""; then
        flags="$flags $locale_flags -DREMOTE_EXEC_CPP_HAS_POSIX_LOCALE_CODESET"
        break
    fi
done
printf '%s\n' "$flags"

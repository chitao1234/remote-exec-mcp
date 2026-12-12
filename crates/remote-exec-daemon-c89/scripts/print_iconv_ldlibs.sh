#!/bin/sh
set -eu

probe_dir=${TMPDIR:-/tmp}/rex-c89-iconv-$$
(umask 077 && mkdir "$probe_dir")
trap 'rm -rf "$probe_dir"' 0
trap 'exit 1' HUP INT TERM
cat > "$probe_dir/iconv.c" <<'EOF'
#include <stddef.h>
#include <iconv.h>
int main(void)
{
    iconv_t handle = iconv_open("UTF-8", "UTF-8");
    if (handle == (iconv_t)-1)
        return 1;
    (void)iconv(handle, NULL, NULL, NULL, NULL);
    return iconv_close(handle);
}
EOF

# Only link the probe, so cross builds never run a target executable. If libc
# cannot satisfy it, let the actual build diagnose a missing external library.
if ${CC:-cc} ${PROBE_CFLAGS:-} -o "$probe_dir/iconv" "$probe_dir/iconv.c" >/dev/null 2>&1; then
    exit 0
fi
printf '%s\n' '-liconv'

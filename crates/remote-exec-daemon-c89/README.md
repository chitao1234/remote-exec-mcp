# remote-exec-daemon-c89

C89-with-extensions remote-exec daemon for OS/2 32-bit and POSIX.

- OS/2: OpenWatcom v2 + OS/2 Toolkit, cross-built on Linux.
- POSIX: development/test only; tested on Linux.

## Build and test

```sh
make test              # Linux tests
make TARGET=os2        # OS/2 cross-build
make dist-os2-tests    # OS/2 test bundle
```

POSIX build requirements: a C compiler, make, POSIX threads, and iconv headers
and functions. The build uses libc's iconv when available, otherwise links
`-liconv`. For an installation outside the compiler's default search paths:

```sh
make ICONV_CPPFLAGS=-I/opt/libiconv/include \
     ICONV_LDLIBS='-L/opt/libiconv/lib -liconv'
```

An explicit `ICONV_LDLIBS` value overrides library detection, including an empty
value when iconv is supplied by the compiler's default libraries.

## Run

```sh
./build/remote-exec-daemon-c89 config/daemon-c89.example.ini
```

Configuration: `config/daemon-c89.example.ini`.
In reverse mode, `reverse_route` selects the broker target and defaults to
`target`, which remains the daemon's advertised name. Set it when the broker's
target name differs.

## Scope

Reverse and direct modes, exec with replay/resume, file transfer, the read,
write, and edit file tools, and apply_patch. Connections use plain TCP, so use
the daemon only on a trusted network.
No TLS, PTY, forwarding, transcript, or sandbox.

`apply_patch` accepts the Codex patch format (add, delete, update, move, hunk
context, and `*** End of File`). It is enabled by default and can be disabled
with `allow_apply_patch = false`. Patch input is bounded by
`max_envelope_bytes` (1 MiB by default) and by a 4 MiB hard limit; each target
file is bounded to 4 MiB. Line matching supports exact, right-trimmed, and
trimmed comparisons; Unicode-normalized matching is not implemented. Patch
actions are applied in order, earlier updates remain after a later failure, and
the error carries the updated paths. Add and move create missing parent
directories. An explicit `encoding` applies to every file in the patch; the
default is strict UTF-8 with no detection. Files without a final newline are
normalized to end with one when patched, matching the host patch engine.

File tools use UTF-8 for requests and replies. The optional `encoding` field
selects the file's source encoding for read, output encoding for write, and both
source and output encoding for edit. Omitting it uses strict UTF-8. There is no
encoding detection, including BOM-based selection. BOM characters already in
content are preserved; writes do not add a BOM automatically.

Conversions use OS/2 ULS or the POSIX system `iconv` implementation. Native names
such as `IBM-950` are accepted when supported by that backend. Common names also
have platform mappings: on OS/2, `gb2312`, `gbk`, and `gb18030` select `IBM-1381`;
`shift_jis`/`cp932` select `IBM-943`; `big5` selects `IBM-950`;
`windows-1252` selects `IBM-1252`. UTF-16LE and UTF-16BE are supported;
`utf-16` means little endian. The `ascii` and `us-ascii` aliases retain their
existing UTF-8 meaning. Available encodings and character mappings depend on
the target system; OS/2 stateful EBCDIC converters are unsupported. Unknown
encodings report `bad_request` with reason `unsupported_text_encoding`.
Malformed input and unrepresentable characters fail without replacement or
transliteration.

OS/2 filenames are converted separately to the native codepage. Relative file
paths use the configured `workdir`, or the daemon's current directory when it
is unset. Write and edit update files directly; an I/O failure or interrupted
operation can leave partial content. Edit checks that replacement text can be
encoded before opening the file for output. Missing parent directories are not
created. A fixed-encoding write replaces old bytes without decoding them.

Daemon protocol 7.0 through 7.3 are negotiated per connection. Protocol 7.1
adds destination symlink follow/replace behavior for transfers; OS/2 paths use
the same options, with no native symlink entries exposed by this backend.
Protocol 7.3 adds explicit file-tool encodings and the non-PTY interrupt RPC.

Optional OS/2 debugger: `make supervisor`; see `tools/supervisor/README.md`.

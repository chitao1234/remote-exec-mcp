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

Linux test requirements: a C compiler, make, and POSIX threads.

## Run

```sh
./build/remote-exec-daemon-c89 config/daemon-c89.example.ini
```

Configuration: `config/daemon-c89.example.ini`.

## Scope

Reverse and direct modes, exec with replay/resume, file transfer, and the read,
write, and edit file tools. Plain TCP.
No TLS, PTY, forwarding, apply_patch, transcript, or sandbox.

File tools use strict UTF-8 content on both platforms. OS/2 filenames are
converted separately to the native codepage. Relative file paths use the
configured `workdir`, or the daemon's current directory when it is unset.
Write and edit update files directly; an I/O failure or interrupted operation
can leave partial content. Missing parent directories are not created.
Optional legacy file-encoding autodetection is not supported.

Daemon protocol 7.0 and 7.1 are negotiated per connection. Protocol 7.1 adds
destination symlink follow/replace behavior for transfers; OS/2 paths use the
same options, with no native symlink entries exposed by this backend.

Optional OS/2 debugger: `make supervisor`; see `tools/supervisor/README.md`.

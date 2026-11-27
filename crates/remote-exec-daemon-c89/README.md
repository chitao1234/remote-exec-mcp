# remote-exec-daemon-c89

A third, independent daemon implementation in **C89 with extensions**, targeting
OpenWatcom v2 on **OS/2 32-bit**. The existing Rust and C++ daemons are not
modified.

Status: **M0 scaffold**. There is no protocol implementation yet. `spawn` and
stdin return `unsupported`; the fake port exists so the core can be exercised on
Linux.

The implementation plan is
[`docs-untracked/c89-os2-mini-daemon-plan-2026-11-27.md`](../../docs-untracked/c89-os2-mini-daemon-plan-2026-11-27.md)
(untracked by design).

## Scope (v1)

- Reverse connection to the broker, plain TCP, exec-only.
- Stream merged stdout/stderr, accept stdin, report exit status, stop/release.
- Advertise `supports_exec=true`; every other capability is false.
- No TLS, replay/transcript, file/patch/image/transfer/forward, PTY, or encoding
  detection.

## Layout

```
include/rex/        public headers; no OS types
src/core/           buffers, blocks, config, errors, logging, core loop
src/main.c          entry point
src/port/fake/      in-memory port for Linux tests
src/port/os2/       OS/2 port (M5: pipes, helper, threads, sockets)
config/             example configuration
```

## Build and run

Linux test build (fake port):

```sh
make test
# or
make
./build/remote-exec-daemon-c89 --self-test config/daemon-c89.example.ini
```

OS/2 32-bit build with the Linux-hosted OpenWatcom v2:

```sh
make TARGET=os2
# with a non-default installation
make TARGET=os2 WATCOM=/opt/openwatcom-v2
```

The Makefile exports `WATCOM` and a `LIB` path containing
`lib386` and `lib386/os2`, and links with `system os2v2` + `lib os2386`.

On OS/2, run the self-test:

```bat
remote-exec-daemon-c89.exe --self-test config\daemon-c89.example.ini
```

## Notes

- C89 source style; `unsigned __int64`/`long long`, `snprintf`, and `//` are
  allowed where the target compiler accepts them.
- `FD_SETSIZE` is 64 on OS/2, which is one reason v1 is reverse-only.
- The OS/2 port uses one helper process per spawn (`EXEC_OVERLAY`) so the
  daemon's process-wide stdio is never modified.
- Build output goes to `BUILD_DIR` (default `build/`).

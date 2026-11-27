# remote-exec-daemon-c89

A third, independent daemon implementation in **C89 with extensions**, targeting
OpenWatcom v2 on **OS/2 32-bit**. The existing Rust and C++ daemons are not
modified.

Status: **M2 complete**. The wire layer (types, ID-TLV codecs, message kinds,
envelope) is generated from `contract/` by `xtask`. The sans-I/O yamux state
machine covers stream open/close, flow control, ping, reset, and malformed
input. A POSIX C peer exchanges envelope-framed streams with the Rust
`remote-exec-mux` wrapper in both directions. Spawn/stdin still return
`unsupported`; the POSIX backend lets the core run on Linux, and the fake
backend is a unit-test double.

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
include/rex/generated/  generated contract, message, and wire-type headers
src/core/           buffers, blocks, config, errors, logging, core loop
src/wire/           wire runtime and envelope
src/mux/            sans-I/O yamux state machine
src/generated/      generated message table and ID-TLV codecs
src/main.c          entry point
src/port/posix/     explicit POSIX backend (development/CI)
src/port/fake/      in-memory unit-test double
src/port/os2/       OS/2 backend (M5: pipes, helper, threads, sockets)
tests/              wire tests
config/             example configuration
```

## Build and run

Linux build and tests (POSIX backend + wire tests):

```sh
make test
# or
make TARGET=posix
./build/remote-exec-daemon-c89 --self-test config/daemon-c89.example.ini
make test-wire
make test-yamux
```

The yamux wire format is also checked against the Rust `remote-exec-mux`
wrapper in both directions. Build the C peer, then run the ignored Rust test:

```sh
make test-yamux-peer
cargo test -p remote-exec-daemon --test yamux_c89_interop -- --ignored
```

The fake backend is available as a deterministic unit-test double:

```sh
make TARGET=fake
./build/remote-exec-daemon-c89-fake --self-test config/daemon-c89.example.ini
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
- The core owns yamux state; socket I/O and framing live in the port/session
  layers, so the state machine is testable without a network.
- The OS/2 backend uses one helper process per spawn (`EXEC_OVERLAY`) so the
  daemon's process-wide stdio is never modified.
- `include/rex/generated/` and `src/generated/` are produced by
  `cargo run -p xtask -- gen`; do not edit them by hand. `gen --check` guards
  drift.
- Build output goes to `BUILD_DIR` (default `build/`).

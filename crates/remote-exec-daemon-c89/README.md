# remote-exec-daemon-c89

A C89-with-extensions daemon implementation targeting OpenWatcom v2 on
**OS/2 32-bit**.

Implemented today:

- Generated contract, message-kind, and ID-TLV headers/codecs.
- Wire runtime and envelope codec.
- Sans-I/O yamux state machine.
- Reverse-mode registration, Hello/Welcome, and Activate/Activated.
- Exec start, output streaming, exit status, non-PTY stdin polls/interrupts,
  stop, and release over the reverse connection (POSIX and OS/2 backends).
- POSIX, fake, and OS/2 port implementations.

The POSIX backend forks a shell per exec with dedicated reader, writer, and
waiter threads. The OS/2 backend starts the same binary in a private
`--spawn-helper` mode; the helper owns anonymous pipes, starts the shell, and
forwards its exit status. This avoids changing the daemon's standard handles.

## Layout

```
include/rex/            public headers; no OS types
include/rex/generated/  generated contract, message, and wire-type headers
src/core/               buffers, blocks, config, errors, logging, core loop
src/wire/               wire runtime and envelope
src/mux/                sans-I/O yamux state machine
src/net/                POSIX/OS2 TCP transport
src/runtime/            reverse-mode registration and handshake loop
src/generated/          generated message table and ID-TLV codecs
src/main.c              entry point
src/port/posix/         POSIX backend (development/CI)
src/port/fake/          in-memory unit-test double
src/port/os2/           OS/2 backend
tests/                  unit tests and the generic reverse-broker peer
config/                 example configuration
```

## Build and run

Linux build and tests:

```sh
make test
# or
make TARGET=posix
./build/remote-exec-daemon-c89 --self-test config/daemon-c89.example.ini
make test-core
make test-wire
make test-yamux
make test-peer
```

`make test` runs `build/run-tests`, a small runner that reads
`tests/posix-tests.txt`, starts each test through the platform port, and
reports the duration and exit status. Logs go to `run-tests-logs` under TMP and
the failing tail is printed. The same runner is built for OS/2.

The peer test is a generic reverse-broker peer that uses the platform port and
net layers. It starts the daemon on loopback and checks exec output/exit,
config and request `workdir` precedence, config and request shell selection,
non-PTY input handling, interrupt, stop, release, request timeouts, large
output, concurrent sessions, spawn failures, session limits, and peer-close
shutdown without needing Rust. On OS/2 it also covers the UTF-8 input/output
round trip, invalid UTF-8 rejection, raw-byte output conversion, the child
locale, and slash-normalized workdirs.

Run the daemon against a broker's reverse listener:

```sh
./build/remote-exec-daemon-c89 config/daemon-c89.example.ini
```

The first positional argument is the configuration file; without
`--self-test` the daemon runs normally. `--self-test [config]` only runs the
smoke test, and no arguments print usage.

Exec requests may carry `workdir` and `shell`. When a request omits them the
daemon applies `workdir` and `default_shell` from its configuration, and when
those are empty the request workdir falls back to the daemon's inherited
current directory while the shell falls back to the platform default
(`/bin/sh` on POSIX, `COMSPEC` or `cmd.exe` on OS/2).

The reverse health check is an ignored broker test:

```sh
cargo test -p remote-exec-broker --test mcp_c89_daemon_reverse -- --ignored
```

The yamux wire format is also checked against the Rust `remote-exec-mux`
wrapper in both directions. Build the C yamux peer, then run the ignored Rust
test:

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
# with non-default installations
make TARGET=os2 WATCOM=/opt/openwatcom-v2 OS2TK=/opt/os2tk45
```

The OS/2 build uses the OS/2 Toolkit 4.5 headers and classic TCP/IP import
libraries:

- `OS2TK` defaults to `/opt/os2tk45`.
- Headers come from `$(OS2TK)/h` with `TCPV40HDRS`, `BSD_SELECT`, and
  `INCL_NOPMAPI`. They are staged under `build/os2tk-h` with include
  separators normalized for the Linux-hosted compiler.
- Link libraries are `$(OS2TK)/lib/so32dll.lib`,
  `$(OS2TK)/lib/tcp32dll.lib`, and `$(OS2TK)/lib/libconv.lib`; the last one
  requires `UCONV.DLL` at runtime.
- The C runtime remains OpenWatcom's `os2386`; the C library is not taken
  from the toolkit.

This selects the old socket entry points, the old `sockaddr_in` layout, the
old `fd_set`, and the old `bsdselect` ABI.

On OS/2, run the self-test:

```bat
remote-exec-daemon-c89.exe --self-test config\daemon-c89.example.ini
```

### OS/2 test bundle

Build the complete self-contained bundle on Linux (OpenWatcom v2 required):

```sh
make dist-os2-tests
```

Copy `build/os2-tests/` to the OS/2 machine and run it there:

```bat
run-tests.exe
```

The bundle contains the daemon, the C unit tests, the generic peer, and the
`run-tests.exe` runner with its `tests.txt` list. Nothing is compiled on OS/2;
no Rust, cargo, make, or compiler is needed. The runner prints one line per
test with the duration and exit status, captures output in
`%TMP%\run-tests-logs`, and returns 0 only when every test passes. Use
`cmd /c run-tests.exe` for a non-interactive child shell. The peer reads the
daemon path from its own location and writes its temporary daemon config under
`TMP`, so the bundle does not need a writable installation directory. Report
the command's exit code and output when a test fails.

### OS/2 supervising debugger

The optional debugger is built and bundled separately:

```sh
make supervisor
make dist-os2-supervisor
```

See `tools/supervisor/README.md` for usage, output and its own tests.

## Current limitations

- No TLS, replay/transcript, file/patch/image/transfer/forwarding, or PTY.
  Without PTY support, `write_stdin` accepts only empty polls and interrupt
  command spellings, matching the other daemon backends.
- OS/2 exec output is converted from the child process code page to UTF-8.
  If code-page decoding fails, the stream falls back to UTF-8 sanitization.
  Spawned children receive a UTF-8 locale (`LANG`, `LC_CTYPE`, `LC_ALL`) for
  kLIBC/libcn programs. Commands, workdirs, and shell paths from the broker
  and from the config's `workdir`/`default_shell` are converted from UTF-8 to
  the process code page, so keep non-ASCII config values in UTF-8. kLIBC shell
  command-line handling is not implemented yet.

## Notes

- C89 source style; `unsigned __int64`/`long long`, `snprintf`, and `//` are
  allowed where the target compiler accepts them.
- `FD_SETSIZE` is 64 on OS/2 32-bit.
- The core owns yamux state; socket I/O and framing live in the port/session
  layers, so the state machine is testable without a network.
- `include/rex/generated/` and `src/generated/` are produced by
  `cargo run -p xtask -- gen`; do not edit them by hand. `gen --check` guards
  drift.
- Build output goes to `BUILD_DIR` (default `build/`).

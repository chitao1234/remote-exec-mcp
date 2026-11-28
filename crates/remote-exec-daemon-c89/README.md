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

Reverse mode, exec only, plain TCP. No TLS, PTY, replay, transfer, or sandbox.

Optional OS/2 debugger: `make supervisor`; see `tools/supervisor/README.md`.

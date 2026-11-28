# OS/2 supervising debugger

`supervisor.exe` is an optional debugging tool for OS/2 programs.  It starts a
target under `EXEC_TRACE`, connects with `DosDebug`, and on a fatal exception
writes the exception report, the thread context and every thread stack before
terminating the target with `DBG_C_Term`.  It does not use daemon sources and
is not part of the daemon bundle.

`XCPT_GUARD_PAGE_VIOLATION` is not fatal: first and last chance notifications
are passed back with `XCPT_CONTINUE_SEARCH` so the system can grow the stack.
The daemon's in-process crash handler is independent of this tool.

## Build

On the Linux host with OpenWatcom v2 and the OS/2 Toolkit:

```sh
make supervisor
```

Output: `build/os2-supervisor/supervisor.exe`.

## Run

```bat
supervisor.exe [--log-dir <dir>] program.exe [args...]
```

Output defaults to `%TMP%\C89DBG.LOG` and `%TMP%\C89DBG.BIN`.  Use
`--log-dir` or set `C89DBG_DIR` to choose another existing directory.
`C89DBG.BIN` is the raw memory image; use `C89DBG.LOG` for the ranges and the
report.

## Tests

Host-side helper tests:

```sh
make test-supervisor
```

OS/2 integration bundle:

```sh
make dist-os2-supervisor
```

Copy `build/os2-supervisor/` to OS/2 and run:

```bat
supervisor-test.exe
```

The test runs the supervisor on `supervisor-probe.exe` (a deliberate null
write) and checks that `C89DBG.LOG` contains the access violation, the
exception header and a stack dump.

## Limits

A debugger sees guard page faults before the system's sparse-stack growth.
The supervisor passes first and last chance notifications back to the system;
programs that need deep stack growth may still stall under the debugger.  The
daemon itself does not need the supervisor and should be tested without it.

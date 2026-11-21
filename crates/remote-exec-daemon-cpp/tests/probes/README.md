# NT 3.1 exec probes

These are standalone diagnostic tools for investigating Windows compatibility.
They are separate from the regression suite and are not run by `check-windows`.

Build from the C++ daemon directory with the selected NT 3.1 runtime toolchain:

```sh
make -j4 probes-windows-nt31 TLS=off \
  WINDOWS_CROSS_CXX=/opt/msvcrt20-gcc-15.2.0-win32/bin/i686-w64-mingw32-g++ \
  BUILD_DIR=build-nt31-msvcrt20
```

Copy only `nt31api.exe` and `nt31exec.exe` from
`build-nt31-msvcrt20/probes/nt31-ws1/` to a writable directory on the target.
Both executables have short 8.3 names and subsystem version 3.10. No running
daemon, broker, network connection, or daemon configuration is needed.

Run in an NT command prompt and keep both output files:

```bat
nt31api.exe >api.txt 2>&1
nt31exec.exe >exec.txt 2>&1
```

`nt31api` v4 reports API availability, named-pipe reads, and cancellation through
both `CancelIo` and `NtCancelIoFile`. Cancellation must complete while the writer
remains open. It also prints the executable path and compares native ANSI/Unicode
process creation with an explicit application path versus command-line discovery,
both with and without `CREATE_NO_WINDOW`. Its child writes via Win32 and CRT APIs.

To run only the remaining checks after a v3 result:

```bat
nt31api.exe --remaining >api4.txt 2>&1
```

These cover pending `GetOverlappedResult(FALSE)`, cross-thread cancellation event
delivery, data completed before cancellation, `SearchPathA/W` for shell names,
and the actual NT command processor's `/D`, `/S`, `/C` and quoting behavior.
Command output is collected while the child runs, so error/usage text cannot
block the child on a full pipe. Comparison cases may intentionally fail on an
older command processor; retain every command line, exit code and output.
A final `FAIL` and exit code 1 mean at least one probed API or comparison case
failed. This can be expected on an older system and does not by itself mean the
daemon is broken: compare the individual cases, particularly native cancellation
and explicit versus implicit executable selection.

`nt31exec` links the daemon's actual environment, replay, process, and output
decoding implementations. It checks each stage separately and prints full C++
exception messages/nested exceptions. A native fault prints its exception code,
address, parameters, faulting thread, module offset and x86 registers. Startup
prints `BOOT v2` markers using native `WriteFile` before formatted CRT output,
so a failure in watchdog setup can be distinguished from the first output call.
Both probes flush output after each stage and have a
20-second watchdog; exit code 124 means a stage blocked.

To isolate a failure or override automatic shell selection:

```bat
nt31exec.exe env
nt31exec.exe replay
nt31exec.exe environment-socket cmd.exe
nt31exec.exe builtin cmd.exe
nt31exec.exe external cmd.exe
nt31exec.exe blocking cmd.exe
nt31exec.exe cancel cmd.exe
```

The probes run only their own short-lived children. The replay check creates
and removes a temporary file in the current directory. Missing optional APIs
are reported even if the remaining native checks succeed; preserve the full
output, including successful stages and the final summary.

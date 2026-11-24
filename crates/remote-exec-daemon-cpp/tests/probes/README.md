# Windows diagnostic probes

These standalone tools support targeted checks on older Windows systems. They
are separate from the regression suite and are not run by `check-windows`.

Build the NT 3.1 set with the selected 32-bit toolchain:

```sh
make -j4 probes-windows-nt31 TLS=off \
  BUILD_DIR=build-nt31-probes
```

This uses `i686-w64-mingw32-g++` from `PATH`. For a compiler outside `PATH`,
set `WINDOWS_CROSS_CXX_X86=/path/to/i686-w64-mingw32-g++`.

Copy the short-named executables from `build-nt31-probes/probes/nt31-ws1/` to the
target. They do not need a running daemon or broker.

- `nt31mem.exe` reports the system memory totals returned by
  `GlobalMemoryStatus`.
- `nt31ctx.exe --list` lists processes and available working-set/commit data.
  `nt31ctx.exe --pid <id>` also samples that process's modules and thread
  contexts; it briefly suspends each selected thread while reading its context.
- `nt31enc.exe` reports code-page metadata and native `MultiByteToWideChar`
  results for representative single-byte, multibyte, and UTF-8 inputs.
- `sockperf.exe <host> <port> [send-buffer [nodelay]]` sends 4 MiB to a raw TCP
  sink and reports elapsed time. It measures the network path without daemon
  framing or file-transfer work.

For example, save memory and process snapshots from a command prompt:

```bat
nt31mem.exe >mem.txt 2>&1
nt31ctx.exe --list >ctx.txt 2>&1
```

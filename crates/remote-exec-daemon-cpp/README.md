# remote-exec-daemon-cpp

`remote-exec-daemon-cpp` is the C++11 daemon for `remote-exec-mcp`, with POSIX,
GNU Windows, and MSVC builds. It provides commands, PTYs where available,
patching, images, file tools, transfers, and TCP/UDP forwarding.

This guide covers building and running the C++ daemon. See the repository
[README](../../README.md) for broker setup and common tool workflows.

## Quick start

All builds require a C++11 compiler. From this directory, build and test the
native POSIX path, then run with a copy of the example configuration:

```sh
make all-posix
make check-posix
build/remote-exec-daemon-cpp config/daemon-cpp.example.ini
```

Transcript sink support is excluded by default. To save broker output on this
daemon when it backs the broker's `local` relay, build with `TRANSCRIPT_SINK=on`
and configure `exec_output_dir`. GNU make, BSD make, and NMAKE accept this option.
Without a daemon sink, the broker saves output locally. Exec and reconnect replay
work in either build.

The example starts a plain TCP listener. Set an existing `default_workdir`,
choose the listener address, and configure TLS for connections across untrusted
networks. The [example config](config/daemon-cpp.example.ini) documents all
settings and defaults.

From the repository root:

```sh
make -C crates/remote-exec-daemon-cpp check-posix
crates/remote-exec-daemon-cpp/build/remote-exec-daemon-cpp \
  crates/remote-exec-daemon-cpp/config/daemon-cpp.example.ini
```

On macOS, GNU Make 3.81 and Apple Clang from the Xcode Command Line Tools are
supported. Set `MACOSX_DEPLOYMENT_TARGET` when building for an older release.

## Configuration

The daemon reads a flat `key=value` file with no INI sections. A direct listener
uses these settings:

```ini
target = builder-cpp
listen_host = 0.0.0.0
listen_port = 8181
default_workdir = /work
```

For mutual TLS, use a TLS-enabled build, set `transport = tls`, and provide
`tls_cert_pem`, `tls_key_pem`, and `tls_ca_pem`. Configure matching credentials
and an `https://` address on the broker. Plain TCP uses `transport = http` and
requires `allow_insecure_http = true` on the broker target.

Reverse mode replaces the direct listener. Set `connection_mode = reverse`
and the broker/transport settings in the example config. Plain reverse mode
requires `reverse_allow_insecure_http = true`. Ordered alternative broker
addresses use semicolon-separated `host:port` entries; bracket IPv6 literals.

Use the example config for shell selection, path translation, sandbox policy,
text encoding, timeouts, and resource limits. Path rules narrow filesystem
operations and command starting directories; they do not confine arbitrary
commands or restrict forwarding networks.

On POSIX, filename encoding follows the daemon's startup locale when system
iconv is available; C/POSIX locales keep UTF-8 paths. Set
`posix_filename_encoding` when the service locale does not describe the stored
filenames. Configuration and MCP paths use UTF-8. File contents and shell
command text have separate encoding semantics. Filenames that cannot be
converted without loss return an error. If locale detection or system conversion
is unavailable, automatic selection keeps UTF-8; explicitly selecting an
unsupported encoding fails at startup.

## Build paths

GNU make defaults to native POSIX. BSD make supports POSIX; NMAKE supports
native and XP-compatible MSVC builds. An XP-compatible build needs both a
C++11-capable toolset and libraries that can run on XP.

| Path | Build/check command | Notes |
| --- | --- | --- |
| Native POSIX | `make check-posix` | Uses the host C++ compiler. |
| BSD make POSIX | `bmake check-posix` | POSIX-only entry point. |
| GNU Windows XP (x86) | `make check-windows-xp` | Winsock 2, Unicode Win32 APIs. |
| GNU Windows XP (x64) | `make check-windows-x64` | NT-family x64 target. |
| GNU Windows 2000 | `make check-windows-2000` | Winsock 2, Unicode Win32 APIs. |
| GNU NT 3.x/NT 4.0 | `make check-windows-nt31-ws1`, `make check-windows-nt3x-ws1`, or `make check-windows-nt4-ws1` | Winsock 1.1 compatibility paths. |
| GNU Windows 9x/Me | `make check-windows-9x-ws1-ansi` or `make check-windows-9x-ws2-ansi` | x86 ANSI Win32 paths. |
| MSVC native | `nmake /f NMakefile check-msvc-native` | Run from a Visual Studio developer prompt. |
| MSVC XP-compatible x86 | `nmake /f NMakefile check-msvc-xp` | Requires an XP-capable C++11 toolset, such as `v141_xp`. |
| MSVC XP-compatible x64 | `nmake /f NMakefile check-msvc-xp-x64` | Run from an x64 developer prompt. |

GNU aliases also cover NT 4.0 Winsock 2, ANSI NT 4.0, XP ANSI, and native GNU
Windows. Corresponding `all-*` targets build without running tests. For custom
combinations, set `WINDOWS_ARCH`, `WINDOWS_WINVER`, `WINDOWS_FAMILY`,
`WINDOWS_CHAR_API`, or `WINDOWS_WINSOCK_VERSION`.

The default `BUILD_DIR` is `build`. The daemon, `apply_patch` and test
executables use fixed filenames within that directory. Windows executables
have the `.exe` extension.

Use a separate `BUILD_DIR` for each toolchain or build configuration, including
different TLS providers, SDKs, and compiler flags. Each of these commands can
be repeated incrementally with the same options.

Set `CXX` to select a compiler and `LDFLAGS` to override the default linker
flags for GNU make or BSD make. `AR` selects the GNU WinPTY archiver when
needed.

```sh
make BUILD_DIR=build-aarch64 CXX=aarch64-linux-gnu-g++ TLS=off test-bundle-posix
make BUILD_DIR=build-xp all-windows-xp TLS=off
make BUILD_DIR=build-2k all-windows-2000 TLS=off
```

To reuse an existing build directory for a different configuration, run
`make clean BUILD_DIR=...` or `nmake /f NMakefile clean BUILD_DIR=...` first.
Clean removes the entire directory, including any dependencies prepared there.

## TLS builds

Select a provider at build time:

| Selector | Supported libraries | Dependency preparation default |
| --- | --- | --- |
| `TLS=openssl` | OpenSSL 1.0.2+, LibreSSL 2.5.0+, or POSIX BoringSSL from commit `e4706906` (2016-09-21) onward | OpenSSL 3.5.7; XP profile uses 1.1.1w. |
| `TLS=mbedtls` | Mbed TLS 2.0.0+ | 3.6.8; XP profile uses 2.28.10. |
| `TLS=polarssl` | PolarSSL/Mbed TLS 1.3 family, minimum 1.3.6 | PolarSSL 1.3.9. |
| `TLS=wolfssl` | wolfSSL 3.3.3+ | External installation. |
| `TLS=off` | Explicit plain transport | No TLS dependency. |

`TLS=auto` detects an OpenSSL-compatible library on POSIX, selects OpenSSL for
XP and newer GNU/MSVC paths, and disables TLS for older Windows paths. It does
not fall back to Mbed TLS, PolarSSL, or wolfSSL. TLS connections require TLS 1.2 or newer
and mutual certificate authentication in both direct and reverse mode.

### OpenSSL, LibreSSL, and BoringSSL

Prepare a dependency when a suitable system installation is unavailable:

```sh
make prepare-openssl
make BUILD_DIR=build-openssl TLS=openssl OPENSSL_ROOT="$PWD/build/deps/openssl-3.5.7"

make prepare-openssl-xp OPENSSL_DEPS_DIR="$PWD/build/deps-mingw-xp"
make all-windows-xp \
  OPENSSL_ROOT="$PWD/build/deps-mingw-xp/openssl-1.1.1w"
```

For compatibility builds requiring OpenSSL 1.0.x:

```sh
make prepare-openssl-xp-1.0.x OPENSSL_DEPS_DIR="$PWD/build/deps-mingw-xp"
make all-windows-xp \
  OPENSSL_ROOT="$PWD/build/deps-mingw-xp/openssl-1.0.2u"
```

Use an existing OpenSSL, LibreSSL, or BoringSSL installation with `OPENSSL_ROOT`,
`OPENSSL_CPPFLAGS`, and `OPENSSL_LDLIBS`. `TLS=openssl` selects any of these
supported API-compatible libraries.

### Mbed TLS and PolarSSL

```sh
make prepare-mbedtls MBEDTLS_JOBS=4
make BUILD_DIR=build-mbedtls-3 TLS=mbedtls MBEDTLS_ROOT="$PWD/build/deps/mbedtls-3.6.8"

make prepare-mbedtls MBEDTLS_VERSION=2.28.10 MBEDTLS_JOBS=4
make BUILD_DIR=build-mbedtls-2 TLS=mbedtls MBEDTLS_ROOT="$PWD/build/deps/mbedtls-2.28.10"

make prepare-polarssl POLARSSL_JOBS=4
make BUILD_DIR=build-polarssl TLS=polarssl POLARSSL_ROOT="$PWD/build/deps/polarssl-1.3.9"
```

Use `TLS=polarssl` for Mbed TLS 1.3.22 as well. For an existing dependency, set
`MBEDTLS_ROOT`, `MBEDTLS_CPPFLAGS`, and `MBEDTLS_LDLIBS`, or the corresponding
`POLARSSL_*` variables. Custom library layouts or Windows dependencies may need
explicit `*_LDLIBS` including system libraries.

The prepare targets require CMake and a C compiler. For a version without a
pinned archive, supply its `*_VERSION`, `*_SHA256`, and `*_URL`. Use `*_ARCHIVE`
or `*_SOURCE_CACHE_DIR` for offline preparation. For Mbed TLS 4, use the complete
official release bundle; automatically generated GitHub source snapshots lack
required components and generated files. Legacy 1.3 dependencies use GPL-2.0;
installed license files are under `share/licenses`.

GNU make provides XP cross-preparation profiles for Mbed TLS 2.28 and the
legacy 1.3 family:

```sh
make prepare-mbedtls-xp MBEDTLS_DEPS_DIR="$PWD/build/deps-mbedtls-xp"
make BUILD_DIR=build-xp-mbedtls all-windows-xp TLS=mbedtls \
  MBEDTLS_ROOT="$PWD/build/deps-mbedtls-xp/mbedtls-2.28.10"

make prepare-polarssl-xp POLARSSL_DEPS_DIR="$PWD/build/deps-polarssl-xp"
make BUILD_DIR=build-xp-polarssl all-windows-xp TLS=polarssl \
  POLARSSL_ROOT="$PWD/build/deps-polarssl-xp/polarssl-1.3.9"
```

A legacy Windows daemon target also requires TLS libraries built for that OS.
The XP preparation profiles reject newer Mbed TLS families that require newer
Windows APIs. Validate legacy deployments on the intended Windows release;
Wine checks alone do not establish OS compatibility.

GNU and BSD make accept the same provider flags. NMAKE requires MSVC-built
libraries, for example:

```bat
nmake /f NMakefile BUILD_DIR=build-msvc-mbedtls check-msvc-xp TLS=mbedtls MBEDTLS_ROOT=C:\deps\mbedtls-2.28.10
```

### wolfSSL

Select `TLS=wolfssl` with a wolfSSL installation that includes TLS 1.2,
threading, ECC, AES-GCM, supported curves, SNI, and the OpenSSL extra APIs.
Keep X.509 key usage checks enabled. With the 3.3.3 Autotools build, use
`--enable-ecc --enable-aesgcm --enable-supportedcurves --enable-sni
--enable-opensslextra`. When building that release with a recent GCC, add
`-fcommon` to the dependency's C flags.

```sh
make BUILD_DIR=build-wolfssl TLS=wolfssl WOLFSSL_ROOT=/path/to/wolfssl
bmake BUILD_DIR=build-bsd-wolfssl TLS=wolfssl WOLFSSL_ROOT=/path/to/wolfssl
make BUILD_DIR=build-xp-wolfssl all-windows-xp TLS=wolfssl WOLFSSL_ROOT=/path/to/xp/wolfssl
```

For NMAKE, supply a wolfSSL library built with MSVC for the selected Windows
target.

```bat
nmake /f NMakefile BUILD_DIR=build-msvc-wolfssl all-msvc-native TLS=wolfssl WOLFSSL_ROOT=C:\deps\wolfssl
```

Use `WOLFSSL_CPPFLAGS` and `WOLFSSL_LDLIBS` for custom installations. Keep
separate build directories for custom libraries. A library built with
`WOLFSSL_USER_SETTINGS` needs that define and the matching `user_settings.h`
on the include path. Windows builds need a dependency targeting the same
architecture and OS as the daemon.

In reverse mode, the broker certificate needs a DNS or IP SAN matching
`reverse_tls_server_name`. For wolfSSL builds with a fixed-size TLS 1.3
ticket nonce, the reverse connection uses TLS 1.2 for interoperability
with rustls. Check the wolfSSL license for your distribution of the linked
daemon. The 3.3.3 sources are GPL-2.0-or-later and wolfSSL also offers a
commercial license.

### Older libraries and certificates

Unpatched PolarSSL releases before 1.3.20 can fail to negotiate ECDSA
identities with modern peers. Use an RSA certificate bundle for the broker and
daemon, including the CA; the [certificate guide](../remote-exec-admin/README.md)
has the generation command. The prepared PolarSSL 1.3.9 includes the
[compatibility patch](patches/polarssl-1.3.9-signature-pairs.patch) for the default
ECDSA keys. Apply that patch and rebuild when using an external 1.3.9 library
with ECDSA, or use RSA. The upstream fix is present from 1.3.20 onward.

Mbed TLS releases before 2.6 have the same practical ECDSA limitation. Their
TLS 1.2 signature-algorithm handling is incomplete, so modern peers such as
rustls can reject an ECDSA identity during the handshake. Use an RSA
certificate bundle, or Mbed TLS 2.6 or newer, for ECDSA peers.

Generate certificates with `remote-exec-admin certs` to include the required
owner identities. Externally issued identity certificates use URI SANs
`remote-exec://remote-exec.invalid/broker/<id>` or
`remote-exec://remote-exec.invalid/daemon/<id>`, in addition to endpoint DNS/IP
SANs. The `<id>` must be a lowercase, hyphenated UUID. Certificates with non-UUID
IDs or the former `urn:remote-exec:...` identity SANs must be reissued before
using an ID policy. Preserve an existing UUID owner ID and update exact
certificate pins when replacing certificates. Do not keep the old URN as an
additional SAN: LibreSSL 3.5.x rejects those authority-less URIs even when a
valid new principal SAN is also present.

## Text encoding

Text tools and `apply_patch` require UTF-8 by default. Set
`experimental_apply_patch_target_encoding_autodetect = true` to detect an
existing file's encoding and preserve it when writing changes. Supported
encodings include UTF-8/UTF-16, Shift_JIS, EUC-JP, ISO-2022-JP, GB18030
(including GBK and GB2312), Big5, EUC-KR, Windows-1250 through Windows-1258,
ISO-8859-2 through ISO-8859-16, KOI8-R/U, Macintosh, and IBM866.

Detection is statistical and can misidentify short files. Byte round-trip
checks reject lossy conversion but cannot prove the detected encoding is
correct. An edit introducing an unrepresentable character fails with
`file_write_failed` instead of substituting a replacement character.

Build without detection/conversion support with:

```sh
make check-posix TEXT_ENCODING=off
```

`TEXT_ENCODING` accepts `auto` (default, enabled), `on`, and `off` on GNU, BSD,
and NMAKE paths. Without the feature, non-UTF-8 files fail to decode and the
runtime autodetection setting has no effect.

## Separate build and test machines

Use test bundles to build on one machine and run on another without a source
checkout or compiler. The bundle includes the daemon, patch CLI, tests,
fixtures, and required runtime companions such as `winpty-agent.exe`.

```sh
make test-bundle-posix
bmake test-bundle-posix

# Cross-build and stage without invoking Wine.
make BUILD_DIR=build-xp test-bundle-windows-xp TLS=off
make BUILD_DIR=build-x64 test-bundle-windows-x64 TLS=off
```

From the matching Visual Studio developer prompt:

```bat
nmake /f NMakefile BUILD_DIR=build-msvc test-bundle-msvc-native TLS=off
nmake /f NMakefile BUILD_DIR=build-msvc-xp test-bundle-msvc-xp TLS=off
nmake /f NMakefile BUILD_DIR=build-msvc-x64 test-bundle-msvc-xp-x64 TLS=off
```

Each command prints its bundle directory, normally `BUILD_DIR/bundle` or
`BUILD_DIR/bundle83` for the GNU 8.3 naming profile. Copy the whole
directory, preserving layout and POSIX executable permissions. On the target:

```sh
./run-tests
./run-tests --list
./run-tests mux wire-codecs
```

```bat
run-tests.exe
run-tests.exe --list
run-tests.exe mux wire-codecs
```

To choose a staging directory:

```sh
make BUILD_DIR=build-xp test-bundle-windows-xp TLS=off TEST_BUNDLE_DIR=/staging/cpp-xp-tests
```

```bat
nmake /f NMakefile BUILD_DIR=build-msvc-xp test-bundle-msvc-xp TLS=off TEST_BUNDLE_DIR=C:\staging\cpp-xp-tests
```

Use a fresh or variant-specific custom destination; `make clean` does not remove
it. The target must match the built OS/architecture and provide any dynamically
linked dependencies. Prepared TLS dependencies are static by default. POSIX
bundles need `sh` for the patch CLI test.

## Platform and usage notes

- Windows startup and crash errors return without system error dialogs. On
  Windows 9x/Me, `COMMAND.COM` does not preserve this setting for programs it
  starts, so those programs can still display error dialogs.
- POSIX PTYs require platform support; Windows PTYs require a usable WinPTY.
  Without one, the daemon reports PTY support as unavailable. Request `tty=true`
  when an interactive command requires a PTY.
- Windows `default_shell`, `COMSPEC`, and per-command `shell` accept executable
  names or paths. Cmd, COMMAND.COM, PowerShell, and Bash retain their argument
  conventions; other executables receive `/C` and the command as one argument.
- A Windows stdin write exceeding `stdin_write_timeout_ms` terminates that
  command session. Set the timeout in the daemon config if the workflow needs
  a different bound.
- Windows 9x/Me cannot reliably report redirected-pipe EOF; command completion
  uses a bounded final output drain.
- Image support is PNG, JPEG, and WebP passthrough without resizing. Transfer
  compression is unavailable in the C++ daemon.
- Logs go to stderr. `REMOTE_EXEC_LOG` takes precedence over `RUST_LOG` when its
  value is valid. An explicitly empty value disables logging. Set either
  variable to `trace`, `debug`, `info`, `warn`, `error`, `off`, or a
  comma-separated filter such as
  `warn,remote_exec_daemon=debug`. C++ also accepts its
  `remote_exec_daemon_cpp`/`daemon_cpp` target names and the legacy
  `remote_exec_daemon_xp`/`daemon_xp` names.

For session recovery, partial changes, forwarding behavior, and security
boundaries, see the [main usage notes](../../README.md#behavior-to-know).

## Testing

Use the `check-*` command for the selected build path. It builds and runs local
tests and stages the test bundle. A focused native mux check is:

```sh
make test-host-mux-connection
```

Set `TEST_RUNNER` to prefix test invocations with a runner. GNU Windows tests
default to Wine on non-Windows hosts. For cross-tests that launch other target
executables, run the bundle on the target or use an environment that can also
run those child executables. See [AGENTS.md](../../AGENTS.md) for
repository-wide checks and cross-crate tests. The Makefiles are the reference
for available targets; the example config is the reference for daemon settings.

# remote-exec-daemon-cpp

`remote-exec-daemon-cpp` is the C++11 daemon for `remote-exec-mcp`. It speaks
the broker-daemon yamux protocol over TLS or an explicit plain transport and
supports POSIX, GNU Windows, and MSVC builds.

The repository root [README](../../README.md) documents the complete
`remote-exec-mcp` system. This file covers the C++ daemon's build and runtime
workflow.

## Reactor status

The daemon uses a readiness-driven reactor with non-blocking sockets and a
fixed-size blocking pool. Loop shards own their sockets and all protocol state;
blocking filesystem, transfer, transcript, process, DNS, and connect work is
posted to the pool and returns to the owning loop. Process output and tunnel
expiry are timer-driven; no per-connection, per-stream, or TLS pump threads are
created.

The production entrypoint serves one protocol on every supported mode:

- yamux control, RPC, transfer, and forwarding streams;
- `target-info`, `exec/start`, and `exec/write` RPC;
- `file/read`, `file/write`, and `file/edit` RPC;
- `image/read` and `patch/apply` RPC;
- TCP and UDP port forwarding via yamux forward streams;
- direct and reverse mode over TLS or an explicit plain transport.

`target-info` advertises the reactor's actual capabilities. The build uses one
reactor entrypoint for every supported mode. File transfer and port forwarding
both run on yamux streams.

The reactor core bounds connection count, uses timers instead of polling ticks,
and shards `select()` sets on Winsock 1.1 so `max_connections` is not limited by
`FD_SETSIZE`.

## Capabilities

The table describes the wire capabilities the daemon provides.

| Area | Support |
| --- | --- |
| Commands | Shell execution, live sessions, and stdin polling/writes. |
| PTY | POSIX PTYs when available; Windows PTYs when vendored `winpty` is enabled and usable. |
| Patching | Codex-style `apply_patch`; the complete patch is parsed before any write, then valid actions run sequentially. Actions are not transactional across the whole patch. |
| Images | PNG, JPEG, and WebP passthrough without resizing. `detail` is accepted for protocol compatibility and has no effect. |
| Transfers | Regular files, directory trees, and multi-source transfers over yamux with destination-owned placement. Transfer compression is not implemented. |
| Port forwarding | Yamux TCP/UDP forwarding, including listener retention, reconnect re-registration, and resource limits. |
| Hidden file tools | `read`, `write`, and `edit` with shared semantics and wire error codes. |
| Text encoding | Optional. When built in and enabled in config, text tools decode and re-encode legacy encodings instead of requiring UTF-8. |

Windows commands are detached from the daemon console so a command waiting
for console input does not block the daemon. On Windows 9x/Me, exited commands
finish after a bounded drain of final output even when their redirected pipes
do not report EOF.

Exec calls and stdin polls keep waiting within their remaining `yield_time_ms`
budget when a process has exited but final output has not finished draining.
They report completion once both process exit and output completion are observed.

TLS builds support direct and reverse mutual TLS. The TLS backend is selected
when compiling the daemon; see [TLS builds](#tls-builds) for the available families. An explicit plain transport is available for
isolated networks; it carries yamux without additional authentication.

## Text encoding

By default the file tools and `apply_patch` require UTF-8, exactly as before.
Setting `experimental_apply_patch_target_encoding_autodetect = true` lets them
decode a target file's existing encoding and write the result back in that same
encoding, so a read/modify/write cycle leaves the surrounding bytes alone.

Detection covers UTF-8 with or without a byte-order mark, UTF-16LE/BE with or
without a byte-order mark, and Shift_JIS, EUC-JP, GB18030 (which also decodes
GBK and GB2312), Big5, EUC-KR, and the single-byte code pages Windows-1250
through Windows-1258, ISO-8859-2 through ISO-8859-16, KOI8-R, KOI8-U, Macintosh,
and IBM866.

Two properties are worth knowing before enabling it:

- Detection is statistical, so a very short file may be identified incorrectly.
  Every decoded file is re-encoded and compared against the original bytes
  before it is accepted, so a wrong guess is reported as a decode failure rather
  than silently rewriting the file. Files that are clearly binary are refused on
  the same path.
- An edit that introduces a character the detected encoding cannot represent
  (for example an emoji in a Shift_JIS file) fails with `file_write_failed`
  instead of substituting a replacement character.

The feature can also be left out of the binary entirely. Build with
`TEXT_ENCODING=off` to omit the detector and the conversion tables:

```sh
make check-posix TEXT_ENCODING=off
```

Without it, non-UTF-8 files report a decode failure and the setting has no
effect. `TEXT_ENCODING` accepts `auto` (the default, feature enabled), `on`, and
`off`, and applies to the GNU, BSD, and NMAKE build paths.

## Quick start

From this directory, build and test the native POSIX path:

```sh
make check-posix
```

On macOS these commands work with the GNU Make 3.81 and Apple Clang supplied
by the Xcode Command Line Tools. Feature probes respect the compiler's macOS
deployment target, so an SDK declaration for a newer API does not enable calls
that are unavailable on the target OS. Set `MACOSX_DEPLOYMENT_TARGET` when
building for an older macOS release. Target metadata reports `macos`, with
`aarch64` for native Apple Silicon builds and `x86_64` for Intel builds.

Run the daemon with the example configuration:

```sh
build/remote-exec-daemon-cpp config/daemon-cpp.example.ini
```

The configured `default_workdir` must already exist when the daemon starts.
The example file is the canonical configuration reference; copy it and set
the target name, listener, work directory, and transport credentials.

From the repository root, the equivalent commands are:

```sh
make -C crates/remote-exec-daemon-cpp check-posix
crates/remote-exec-daemon-cpp/build/remote-exec-daemon-cpp \
  crates/remote-exec-daemon-cpp/config/daemon-cpp.example.ini
```

GNU make, BSD make, and NMAKE embed the Git revision and UTC build date in
`daemon_version`, reported by health, target-info, and the broker's target
metadata. The version format is `0.2.0+g<short-commit>.<YYYYMMDD>`. Git uses
at least 12 hexadecimal characters for the commit. Builds without Git metadata
use `0.2.0+<YYYYMMDD>`. Incremental C++ builds refresh this metadata when HEAD
or the UTC date changes; uncommitted changes do not add a `dirty` marker.
NMAKE uses Windows PowerShell to generate the build metadata.

## Configuration

The daemon accepts an INI-style file. The minimum direct-listener shape is:

```ini
target = builder-cpp
listen_host = 0.0.0.0
listen_port = 8181
default_workdir = /work

# Optional policy switches; both default to true.
# allow_exec = false
# allow_apply_patch = false

```

For TLS, set `transport = tls` and provide the daemon certificate, private key,
and CA paths. The broker target must use `https://`, with matching client
credentials. For a plain transport, leave TLS disabled and set
`allow_insecure_http = true` on the broker target.

Reverse mode is exclusive with a direct listener. Set `connection_mode=reverse`
and the broker connection and transport settings shown in
`config/daemon-cpp.example.ini`. Reverse TLS requires a TLS-enabled build;
plain reverse mode requires `reverse_allow_insecure_http = true`.
Ordered reverse failover candidates can be set with
`reverse_broker_alternative_addresses`, a semicolon-separated list of
`host:port` values. Bracket IPv6 literals.

Optional settings cover:

- `default_shell`, `allow_login_shell`, and Windows `windows_posix_root` for
  command execution and single-slash POSIX path translation;
- `max_connections` (socket capacity, 256 by default), `io_threads` (minimum
  reactor shards), and `blocking_workers` (blocking file, transfer, transcript,
  process, DNS, and connect work; 16 by default);
- request, session, transfer, forwarding, yield-time limits,
  `stdin_write_timeout_ms` (30 seconds by default), and `request_timeout_ms`
  (5 minutes by default for bounded RPC handlers);
- static `sandbox_*_allow` and `sandbox_*_deny` path rules.

On Winsock 1.1 a `select()` set holds at most `FD_SETSIZE` sockets, so the
reactor automatically creates enough shards for `max_connections` plus the
listener and wakeup socket. `io_threads` can raise that minimum; it never
reduces it below what the configured connection limit requires.

Omitted allow lists permit all paths for that access class. An explicitly empty
allow list (`allow = []`) denies all paths. Deny rules override either choice.
The sandbox applies to resolved operation paths and is not a general filesystem
race-safety guarantee.

## Build paths

All supported builds use C++11. The default GNU make target is native POSIX.
BSD make provides the POSIX path; NMAKE provides native and XP-compatible MSVC
paths.

| Path | Build/check command | Notes |
| --- | --- | --- |
| Native POSIX | `make check-posix` | Uses the host C++ compiler. |
| BSD make POSIX | `bmake check-posix` | POSIX-only entry point. |
| GNU Windows XP (x86) | `make check-windows-xp` | Winsock 2, Unicode Win32 APIs. |
| GNU Windows XP (x64) | `make check-windows-x64` | NT-family x64 target. |
| GNU Windows 2000 | `make check-windows-2000` | Winsock 2, Unicode Win32 APIs. |
| GNU NT 3.x/NT 4.0 | `make check-windows-nt31-ws1`, `make check-windows-nt3x-ws1`, or `make check-windows-nt4-ws1` | Winsock 1.1 compatibility paths. `nt31-ws1` imports the unsuffixed NT 3.1 environment block. |
| GNU Windows 9x/Me | `make check-windows-9x-ws1-ansi` or `make check-windows-9x-ws2-ansi` | x86 ANSI Win32 paths. |
| MSVC native | `nmake /f NMakefile check-msvc-native` | Run from a Visual Studio developer prompt. |
| MSVC XP-compatible x86 | `nmake /f NMakefile check-msvc-xp` | Requires an XP-capable C++11 toolset, such as `v141_xp`. |
| MSVC XP-compatible x64 | `nmake /f NMakefile check-msvc-xp-x64` | Run from an x64 developer prompt. |

GNU Windows aliases also exist for NT 4.0 Winsock 2, ANSI NT 4.0, XP ANSI,
Windows-native GNU, and the corresponding `all-*` build targets. Set
`WINDOWS_ARCH`, `WINDOWS_WINVER`, `WINDOWS_FAMILY`,
`WINDOWS_CHAR_API`, or `WINDOWS_WINSOCK_VERSION` when selecting a custom GNU
compatibility combination. `WINDOWS_TEST_RUNNER=wine` is the default for GNU
cross-tests on non-Windows hosts.

Build outputs are under `build/`. GNU binaries are named for their selected
Windows/TLS variant. MSVC binaries are under `build/msvc-native`,
`build/msvc-xp`, or `build/msvc-xp-x64`. Each daemon build also produces the
standalone `apply_patch` CLI for that variant.

## Separate build and test machines

The build targets can stage a relocatable test-bundle directory without
running target binaries. This lets a compiler machine produce the daemon,
`apply_patch`, the test executables, runtime companions such as
`winpty-agent.exe`, and all test fixtures, then lets a different compatible
machine run that exact payload without a source checkout, Make/NMAKE, or a C++
compiler.

Create a bundle on the build machine:

```sh
# Native POSIX, with GNU make or BSD make.
make test-bundle-posix
bmake test-bundle-posix

# Cross-compiled GNU Windows variants; no Wine execution occurs here.
make test-bundle-windows-xp TLS=off
make test-bundle-windows-x64 TLS=off
```

For MSVC, use the equivalent target from the matching developer prompt:

```bat
nmake /f NMakefile test-bundle-msvc-native TLS=off
nmake /f NMakefile test-bundle-msvc-xp TLS=off
nmake /f NMakefile test-bundle-msvc-xp-x64 TLS=off
```

Each command prints its bundle directory under `build/test-bundles/`. Copy that
whole directory to the execution machine, preserving its layout and executable
permissions. A tar archive is a convenient way to preserve POSIX permissions.
On the execution machine, run all tests, list them, or select individual tests:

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

Set `TEST_BUNDLE_DIR` to stage directly into an artifact-collection directory:

```sh
make test-bundle-windows-xp TLS=off TEST_BUNDLE_DIR=/staging/cpp-xp-tests
```

```bat
nmake /f NMakefile test-bundle-msvc-xp TLS=off TEST_BUNDLE_DIR=C:\staging\cpp-xp-tests
```

Use a fresh or variant-specific destination when overriding the directory; a
custom destination is not removed by `make clean`.

The runner changes to its own directory before reading `tests.txt`, so the
bundle can be unpacked anywhere and launched by path from another working
directory. POSIX bundles use `sh` for the `apply-patch-cli` test. The execution
machine must match the built OS/architecture compatibility target and provide
any dynamically linked libraries selected by custom compiler or TLS flags.
The repository's prepared TLS dependencies are static by default.

The existing `check-posix`, `check-windows-*`, and `check-msvc-*` targets remain
the local build-and-test entry points and also validate the corresponding
bundle workflow. Existing focused test targets remain available for
source-tree development.

## TLS builds

`TLS=auto` is the default:

- POSIX enables TLS when it detects OpenSSL 1.0.2 or newer, LibreSSL 2.5.0 or
  newer, or BoringSSL at commit `e4706906` (2016-09-21) or newer;
- Windows XP and newer GNU/MSVC paths resolve `auto` to OpenSSL;
- older Windows compatibility paths resolve `auto` to TLS off.

Use `TLS=off` when an explicit plain transport is intentional. Select a backend
explicitly with `TLS=openssl`, `TLS=mbedtls`, or `TLS=polarssl`. `auto` retains
the OpenSSL selection above; it does not fall back between backend families.
All TLS backends require TLS 1.2 or newer and preserve the same certificate,
identity, and exact leaf-pin configuration.

For an OpenSSL build without a system installation, prepare the dependency and
pass its install directory:

```sh
make prepare-openssl
make TLS=openssl OPENSSL_ROOT="$PWD/build/deps/openssl-3.5.7"

make prepare-openssl-xp OPENSSL_DEPS_DIR="$PWD/build/deps-mingw-xp"
make all-windows-xp \
  OPENSSL_ROOT="$PWD/build/deps-mingw-xp/openssl-1.1.1w"
```

Use an existing OpenSSL, LibreSSL, or BoringSSL installation with `OPENSSL_ROOT`,
`OPENSSL_CPPFLAGS`, and `OPENSSL_LDLIBS`. `TLS=openssl` selects any of those
supported API-compatible libraries. OpenSSL 1.0.x remains available for legacy
compatibility paths.

Principal certificates use URI SANs of the form
`remote-exec://remote-exec.invalid/broker/<id>` or
`remote-exec://remote-exec.invalid/daemon/<id>`. The fixed authority marks
principal URIs; connections still verify their configured DNS name or IP
address separately. IDs use ASCII letters, digits, `-`, `_`,
`.`, and `~`; an ID must be nonempty and cannot be exactly `.` or `..`.

Certificates carrying the former `urn:remote-exec:...` principals must be
reissued before enabling an ID policy with this version. Update exact leaf
certificate pins when replacing certificates. Do not retain the old URN as
an additional SAN: LibreSSL 3.5.x rejects those authority-less URIs during
native certificate verification, even when another principal SAN is present.

The additional selectors separate the modern and legacy Mbed TLS API families:

| Selector | Header/API family | Pinned dependency preparation versions |
| --- | --- | --- |
| `mbedtls` | `mbedtls/`, version 2.28 or newer | 3.6.8 by default; 2.28.10 and 4.3.0 also have pinned archives |
| `polarssl` | `polarssl/`, version 1.3.6 or newer in the 1.3 family | PolarSSL 1.3.9 by default; 1.3.6 and Mbed TLS 1.3.22 also have pinned archives |

The product rename in 1.3.10 did not change the legacy API family. Use
`TLS=polarssl` for Mbed TLS 1.3.22 as well. These are source/API families;
platform support also depends on how the native dependency was built. The
Linux build and mTLS interoperability checks cover Mbed TLS 2.28.10, 3.6.8,
4.3.0, PolarSSL 1.3.9, and Mbed TLS 1.3.22, as well as system Mbed TLS 2.28.8.
They include both listen and reverse connections to the Rust broker with the
project's generated certificates and private keys. Additional RSA identity
checks cover both directions with unpatched PolarSSL 1.3.6 and 1.3.9.

The prepared PolarSSL 1.3.9 includes a small TLS 1.2 signature/hash-pair fix:
it chooses a hash offered for the actual signature type instead of mixing RSA
and ECDSA offers. External unpatched libraries are accepted. Releases before
1.3.20 can fail to negotiate ECDSA identities with modern peers; use RSA
identity certificates for both the broker and daemon as a workaround. The
daemon logs this compatibility warning once at TLS initialization. For 1.3.9,
applying [`polarssl-1.3.9-signature-pairs.patch`](patches/polarssl-1.3.9-signature-pairs.patch)
and rebuilding the library also supports the project's default ECDSA keys.
The upstream fix is present from 1.3.20 onward.

The supported floor is 1.3.6 because it provides native certificate key-usage
and extended-key-usage validation. Earlier 1.3 releases lack those checks;
1.2 also predates the PK/ECDHE/ECDSA APIs used by this backend.
The legacy 1.3 backend uses ECDHE ECDSA/RSA with AES-128-GCM and SHA-256;
its client-certificate request supports a single transcript hash, so this
profile keeps P-256 client authentication compatible with modern peers.

```sh
make prepare-mbedtls MBEDTLS_JOBS=4
make TLS=mbedtls MBEDTLS_ROOT="$PWD/build/deps/mbedtls-3.6.8"

make prepare-mbedtls MBEDTLS_VERSION=2.28.10 MBEDTLS_JOBS=4
make TLS=mbedtls MBEDTLS_ROOT="$PWD/build/deps/mbedtls-2.28.10"

make prepare-polarssl POLARSSL_JOBS=4
make TLS=polarssl POLARSSL_ROOT="$PWD/build/deps/polarssl-1.3.9"
```

Use `MBEDTLS_ROOT`, `MBEDTLS_CPPFLAGS`, and `MBEDTLS_LDLIBS`, or the corresponding
`POLARSSL_*` variables, for an existing dependency. The compile/link capability
probe reports missing modules or libraries for an explicitly selected backend;
it never executes a cross-compiled program. A custom library search layout or
Windows entropy backend may need an explicit `*_LDLIBS`, including its system
libraries. GNU and BSD object directories include the dependency root's final
path component. Set `MBEDTLS_BUILD_TAG` or `POLARSSL_BUILD_TAG` to distinguish
other custom configurations; use an explicit tag on NMAKE, whose default is
`system`.

The prepare targets require CMake and a C compiler. They verify pinned archive
checksums and enable threading in the upstream default crypto configuration.
For another version, supply its `*_SHA256` and `*_URL`. An existing `*_ARCHIVE`
or `*_SOURCE_CACHE_DIR` supports offline preparation. Legacy 1.3 preparation
uses pinned upstream tag snapshots carrying the GPL-2.0 license; dependency
license files are retained under the installation's `share/licenses` directory.
Use the complete official Mbed TLS 4 release bundle, which includes
TF-PSA-Crypto and generated files;
GitHub's automatically generated source snapshots are incomplete.

GNU make also provides XP cross-preparation profiles for Mbed TLS 2.28 and the
legacy 1.3 API, using alternate Windows threading and the native CryptoAPI
entropy implementation:

```sh
make prepare-mbedtls-xp MBEDTLS_DEPS_DIR="$PWD/build/deps-mbedtls-xp"
make all-windows-xp TLS=mbedtls \
  MBEDTLS_ROOT="$PWD/build/deps-mbedtls-xp/mbedtls-2.28.10"

make prepare-polarssl-xp POLARSSL_DEPS_DIR="$PWD/build/deps-polarssl-xp"
make all-windows-xp TLS=polarssl \
  POLARSSL_ROOT="$PWD/build/deps-polarssl-xp/polarssl-1.3.9"
```

A legacy Windows daemon build does not make a newer TLS dependency compatible
with that OS. The XP preparation profile rejects newer API families whose
native entropy implementation requires newer Windows APIs. The XP profiles
for Mbed TLS 2.28.10, PolarSSL 1.3.9, and Mbed TLS 1.3.22 have passed MinGW
cross-builds, the Windows test suite under Wine, and mTLS interoperability with
the Rust broker. Validate on the intended Windows release; Wine does not
establish compatibility with a real XP, NT 3.x, or Windows 9x installation.
Unpatched PolarSSL 1.3.6 has also passed the XP build/Wine checks and both
connection directions with RSA identities.

GNU and BSD make accept the same explicit provider flags. NMAKE accepts the
same selectors and roots with MSVC-built libraries, for example:

```bat
nmake /f NMakefile check-msvc-xp TLS=mbedtls MBEDTLS_ROOT=C:\deps\mbedtls-2.28.10 MBEDTLS_BUILD_TAG=mbedtls-2.28.10
```

## Runtime notes

- Windows `default_shell`, `COMSPEC`, and per-command `shell` accept arbitrary
  executable names and paths. The operating system resolves or rejects the
  executable at launch. Cmd, COMMAND.COM, PowerShell, and Bash retain their
  argument conventions; other executables receive `/C` and the command as one
  argument.
- POSIX non-PTY command output merges stdout and stderr in emitted order. Use
  `tty=true` for interactive commands that need later stdin writes.
- POSIX login shells run with `-l`. On macOS, `bash` and the `sh` shipped as
  Bash load their profiles this way for noninteractive commands.
- POSIX child environments drop inherited `LANG` and every `LC_*` override,
  then apply the locale plan. macOS uses `LANG=C` with a UTF-8 `LC_CTYPE`
  because `C.UTF-8` is absent there; other systems prefer `C.UTF-8` when it
  exists.
- Windows non-PTY commands run detached from the daemon's console while their
  standard streams remain connected to daemon-owned pipes. A stdin pipe write
  that exceeds `stdin_write_timeout_ms` terminates and retires the session so
  the request and daemon shutdown cannot remain blocked indefinitely.
- Console detachment does not provide a PTY. Windows builds without a usable
  WinPTY advertise `supports_pty = false`.
- Transfers and patch actions are non-transactional: a later failure can leave
  earlier filesystem changes in place. Transfer overwrite modes are `fail`,
  `merge`, and `replace`.
- A broker-daemon transport drop can preserve the forward and future listen-side
  traffic after reconnect. Active TCP streams and UDP peer connector state are
  not preserved.
- Broker-owned `session_id` and `forward_id` values do not survive broker
  restart. Daemon restart drops daemon-local sessions and forwards.
- Logs go to stderr. Set `REMOTE_EXEC_LOG=debug` while investigating a failure.

## Testing

Run the focused POSIX check before broader repository checks:

```sh
make check-posix
```

Useful additional checks are:

```sh
make check-windows-xp
make check-windows-x64
make test-host-mux-connection
bmake check-posix
```

On non-Windows hosts, GNU Windows tests use `WINDOWS_TEST_RUNNER` (normally
Wine). The `test-bundle-windows-*` targets only build and stage the payload;
they do not invoke Wine. Run the MSVC checks from the appropriate Visual Studio
developer prompt.

For the complete repository quality gate and cross-crate integration tests, see
the root [README](../../README.md). The Makefiles are the source of truth for
available targets and compatibility aliases; the example config is the source
of truth for all daemon settings.

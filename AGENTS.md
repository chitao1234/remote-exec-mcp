# AGENTS.md

## Scope

These instructions apply to the entire `remote-exec-mcp` workspace.
Files under `docs/` are historical planning and audit context unless a task
explicitly requests maintenance there.

The compatibility boundary is the MCP interface, broker-daemon protocol,
operator-facing configuration, and maintained user documentation. Rust crate
APIs and C++ source/header structure are internal and may be refactored.

## Documentation Boundaries

Keep each document focused on its reader:

- Root `README.md`: project overview, programs and tools, getting started,
  common CLI examples, configuration entry points, and essential usage/security
  boundaries. Keep detailed settings in config examples and inputs in schemas
  and CLI help.
- C++ daemon `README.md`: build and installation commands, dependency selection,
  platform requirements, startup, and compatibility issues with actionable
  workarounds. Preserve useful instructions for older libraries and operating
  systems. Exclude reactor architecture, internal protocol routes, algorithms,
  patch explanations, and lists of past validation results.
- Root `AGENTS.md`: repository-wide constraints, component responsibilities,
  change guidance, and validation requirements. Keep implementation-specific
  ownership, locking, state transitions, and bug explanations near the code and
  its regression tests. Do not add a global rule for each individual fix.
- `skills/using-remote-exec-mcp/SKILL.md`: operating an already-deployed service.
  Include tool selection, essential inputs, public result/error interpretation,
  and actions needed to avoid replacement, exposure, or leaving resources open.
  Schemas and CLI help remain the field reference. Exclude deployment/config,
  repository internals, transport/storage mechanics, and maintainer procedures.

Ordinary fixes do not require README or skill edits. Update user documentation
when a task changes a supported workflow, configuration meaning, compatibility,
or public semantics. Do not add wire fields, internal timing/defaults, or audit
history to the root README. Do not move removed material into another document
without a concrete need.

## Project and Component Map

This Rust 2024 workspace provides a remote-first MCP server with Rust, C++11,
and C89 daemons. The C++ daemon supports POSIX and Windows, including legacy
Windows. The smaller C89 daemon supports OS/2 and POSIX. See the
[C++ guide](crates/remote-exec-daemon-cpp/README.md) and
[C89 guide](crates/remote-exec-daemon-c89/README.md) for OS/toolchain combinations.
Keep daemon API compatibility separate from compiler runtime and vendored PTY
compatibility when changing legacy Windows code.

| Component | Responsibility |
| --- | --- |
| `crates/remote-exec-broker/` | MCP server, CLI/client, target routing, public IDs, session/forward records. |
| `crates/remote-exec-host/` | Shared host execution, files, patch, images, transfer, forwarding, paths, sandbox enforcement. |
| `crates/remote-exec-daemon/` | Rust daemon configuration, transport, and host-runtime integration. |
| `crates/remote-exec-daemon-cpp/` | C++11 daemon, GNU/BSD/NMAKE builds, native platform support. |
| `crates/remote-exec-daemon-c89/` | C89 daemon for OS/2 and POSIX with a smaller supported feature set. |
| `crates/remote-exec-mux/` | Shared Rust transport and framing. |
| `crates/remote-exec-proto/` | MCP schemas, wire types, errors, and configuration types. |
| `crates/remote-exec-admin/`, `crates/remote-exec-pki/` | Certificate/bootstrap CLI and shared PKI helpers. |
| `contract/`, `xtask/` | Protocol/store declarations and code generation. |
| `configs/*.example.toml`, C++ `config/daemon-cpp.example.ini`, C89 `config/daemon-c89.example.ini` | Canonical operator configuration references. |
| `yamux/`, `portable-pty/`, `winptyrs/` | Maintained transport/PTY dependencies. |

Avoid broad abstraction layers unless the supported platform split needs them.

## Architecture Rules

- The broker owns opaque MCP-visible `session_id` and `forward_id` namespaces.
  Keep target selection explicit and isolate every target's resources; never
  expose daemon-local IDs or stream internals as public IDs.
- A broker's targets must refer to distinct daemon identities; aliases to the
  same daemon are unsupported. Verify identity before activation and preserve
  normal retry recovery from identity/availability failures. Unreachable targets
  must not prevent broker startup.
- `remote_list_targets` is broker-local and cache-based. Do not probe at read
  time; report cached metadata and advertised capabilities truthfully.
- Choosing a target grants broad access, optionally narrowed by static path
  allow/deny policy. Do not add interactive approval or sandbox-escalation flows.
- Preserve broker-host `local` semantics: `[local]` enables exec, stdin, patch,
  and images. Transfers and forwarding may use broker-host `local` without that
  section. `host_sandbox` governs filesystem access, not forwarding networks.
  Preserve remote relay selection through `local = "<target>"`.
- Use yamux for daemon traffic. Keep Rust and C++ behavior aligned at the MCP
  and daemon-protocol boundaries; advertise capability differences.
- Give each resource and lifecycle one authoritative owner. Public snapshots,
  archives, and transport ledgers must not become parallel sources of truth.
  Publish source terminal results once and keep them immutable.
- Resource capacity and cleanup belong to the actual resource owner. Queuing a
  release, transport FIN, caller cancellation, or expiring a history record does
  not establish physical cleanup. Retain cleanup responsibility until it ends;
  finished history consumes no live quota.
- Keep output EOF, process exit, and physical source release distinct. Drive
  output by readiness/exit events. Explicit abandonment and expiry must stop
  owned reads/work without depending on normal EOF.
- Keep Rust Unix exec pipe capture and PTY I/O on cancellable native readiness
  until the applicable Tokio/Mio rearm fixes are verified. Tokio 1.54 fixes
  child stdio ([#8042](https://github.com/tokio-rs/tokio/issues/8042)), while
  raw descriptor readiness via `AsyncFd` has a separate poll-selector issue
  ([#8620](https://github.com/tokio-rs/tokio/issues/8620)). Verify repeated I/O
  after `WouldBlock` with Mio's poll selector before switching either path.
- Keep C++ protocol state and descriptor teardown on their owning event loop.
  Workers hand results back to that loop; actual backends retain responsibility
  for accepted work and cleanup, including cancellation or pool saturation.
- Separate connection liveness from disconnected-owner retention. Reconnect may
  resume retained resources, but stale callbacks must not affect a later owner.
  Restore saved exec sessions using verified identity; temporary unavailability
  or unverified metadata alone does not establish permanent loss.
- Forward reconnect may restore future listen-side traffic while the daemon
  remains alive; active TCP streams and UDP peer state are not preserved. Keep
  terminal outcomes observable and report unconfirmed remote cleanup truthfully.
- Internal protocol changes may simplify a bad design or meet a concrete need.
  Update both Rust endpoints, C++, and compatibility tests together; avoid
  compatibility churn without a reason.

## Change Guidance

Follow the behavior across its owners rather than changing every component for
its own sake:

- MCP surface changes: schemas in `remote-exec-proto/src/public.rs` and `public/`,
  broker registration/handlers, client formatting, and CLI exposure as applicable.
  Include MCP/broker behavior tests, not only daemon internals.
- Daemon contract changes: shared wire types, broker `src/daemon_client/` and
  `src/daemon_link.rs`, Rust daemon mux handlers, relevant host logic, and C++.
  Preserve error codes used for retry, normalization, or caller decisions.
- Exec, transfer, forwarding, or sandbox changes: trace broker routing through
  the Rust host/daemon and C++ implementations. Check capability reporting and
  the corresponding behavior tests on both sides.
- Certificate/bootstrap changes: update admin/PKI behavior and the affected
  configuration or certificate workflow documentation.
- Configuration changes: update the relevant example. README and skill changes
  follow their content boundaries above.

Rust wire types define payloads; `contract/id_tlv.toml` declares stable field
IDs and evolution, `contract/contract.toml` declares messages/RPC pairs, and
`contract/stores.toml` declares private disk layouts. After changing these,
run `cargo run -p xtask -- gen` and include generated outputs. Validate with
`cargo run -p xtask -- gen --check`. Keep JSON fixture codecs in test builds and
independent byte vectors/malformed-input tests alongside generated adapters.

## Testing Expectations

Run targeted tests before broader checks. Reuse existing test support before
adding helpers:

- Broker: `crates/remote-exec-broker/tests/support/`.
- Rust daemon: `crates/remote-exec-daemon/tests/support/`.
- Cross-crate Rust: `crates/remote-exec-test-support/`.
- C++: shared headers under `crates/remote-exec-daemon-cpp/tests/`.

Helpers used by multiple files belong in that shared home. `#[allow(dead_code)]`
is acceptable for shared Rust helpers used by another test target.

C++ tests must support both native and `dos83` filename profiles on every OS.
Use `test_fs::path` and `test_fs::name_string()` to adapt fixture names dynamically,
including names embedded in patches, commands, RPC requests, and expected results.
Keep those names consistent with the physical fixture paths; do not hardcode
short-name aliases or add OS-specific filename substitutions.

Select Rust suites with `cargo test -p <crate> --test <suite>`. Examples:

```sh
cargo test -p remote-exec-daemon --test exec_rpc
cargo test -p remote-exec-daemon --test mux_transfer
cargo test -p remote-exec-broker --test mcp_exec
cargo test -p remote-exec-broker --test multi_target
```

Cross-language integration suites use explicit `--ignored`. The broker suites
require a built C++ daemon; TLS cases need a TLS-enabled build:

```sh
cargo test -p remote-exec-broker --test mcp_cpp_daemon_tools -- --ignored
cargo test -p remote-exec-broker --test mcp_cpp_daemon_transfer -- --ignored
cargo test -p remote-exec-broker --test mcp_forward_ports_cpp -- --ignored
cargo test -p remote-exec-broker --test mcp_tls -- --ignored
cargo test -p remote-exec-daemon --test mux_interop -- --ignored
```

For C++, use `make -C crates/remote-exec-daemon-cpp check-posix` or
`test-host-mux-connection` for focused mux coverage. The C++ guide has dependency
preparation and GNU/BSD/NMAKE platform commands. Keep those build entry points
aligned. Use Wine when relevant and available.

For C89, run `make -C crates/remote-exec-daemon-c89 test` for the POSIX test
suite and `make -C crates/remote-exec-daemon-c89 TARGET=posix format-check` for
formatting. Use the C89 guide for OS/2 cross-build commands.

For cross-cutting implementation or MCP behavior changes, finish with:

```sh
cargo test --workspace
cargo fmt --all --check
cargo clippy --workspace --all-targets --all-features -- -D warnings
crates/remote-exec-daemon-cpp/scripts/clang_format.sh check
crates/remote-exec-daemon-c89/scripts/clang_format.sh check
```

Also run relevant C++ checks when touching C++ code. For Windows behavior,
validate affected Windows Rust code with a local Windows target; useful gates
from Linux are:

```sh
cargo check --workspace --all-targets --all-features --target x86_64-pc-windows-gnu
cargo clippy --workspace --all-targets --all-features --target x86_64-pc-windows-gnu -- -D warnings
cargo build --workspace --all-targets --all-features --target x86_64-pc-windows-gnu
```

Before every commit, `cargo fmt --all --check` must pass. If a formatting issue
is found after committing, fix it in a separate formatting commit. Format C++
sources, headers, and tests with
`crates/remote-exec-daemon-cpp/scripts/clang_format.sh format` before committing
those changes; its `check` mode must pass. Format C89 sources, headers, tests,
and generated C files with
`crates/remote-exec-daemon-c89/scripts/clang_format.sh format`; its `check` mode
must pass.

## Editing Notes

- Commit each completed change after appropriate validation, before starting
  another task. Include only changes belonging to the task.
- Keep build output, generated certificates/private keys, and ad hoc test
  artifacts out of Git. Generated protocol/store source belongs in its change.
- `Cargo.lock` is tracked; change it only when dependency changes require it.
- Do not rewrite historical `docs/` files unless explicitly requested.
- Public behavior changes require appropriate MCP/broker tests. Update user
  documentation only when its supported workflows, configuration, compatibility,
  or public semantics change.

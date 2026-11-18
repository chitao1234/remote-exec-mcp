# AGENTS.md

## Scope

These instructions apply to the entire `remote-exec-mcp` workspace.

Everything under `docs/` is historical planning and audit context unless a task
explicitly asks for docs maintenance there. The most important external-facing
contracts are the MCP tool schemas/interfaces and operator-facing configuration
and documentation maintained in:

- `README.md`
- `AGENTS.md`
- `configs/*.example.toml`
- `skills/using-remote-exec-mcp/SKILL.md`
- MCP schemas in `crates/remote-exec-proto/src/public.rs` and
  `crates/remote-exec-proto/src/public/`

Rust crate APIs and C++ daemon source/header structure in this workspace are
internal implementation details. For both daemons, the daemon protocol,
MCP-visible behavior, operator-facing configuration, and maintained external
documentation are the compatibility boundary. Nothing else in source code is
guaranteed to be stable unless a task explicitly changes that assumption.

## README Content Boundary

The root `README.md` is a project overview and getting-started guide. Keep it
focused on what the project does, the main programs and tools, basic setup and
CLI examples, configuration entry points, and essential usage and security
boundaries.

Do not add protocol messages, wire fields, internal algorithms, retry or
reconnect timing, cache or persistence mechanics, exhaustive defaults, platform
implementation details, audit history, or long build/test matrices to the root
README. Ordinary fixes and implementation changes do not require README edits.
Update it only when the overview, setup, or a common usage workflow changes.

Keep setting details in config examples, tool inputs in schemas and CLI help,
platform build instructions in the component guide, and implementation details
in source comments or maintainer instructions. Link to those sources from the
README instead of duplicating them. Do not move deleted README details into
another document without a concrete need.

## Skill Content Boundary

`skills/using-remote-exec-mcp/SKILL.md` is for a user or agent operating an
already-deployed `remote-exec-mcp` service. Assume the connection and targets
are available. Include a detail only when it changes what that caller should do:

- which public MCP tool or CLI command to choose
- which public input to send, especially when syntax or path rules are
  non-obvious
- how to interpret a public result, capability, warning, or error
- which action to take next in a common workflow or after a partial failure
- how to avoid a caller-visible risk such as unintended replacement, exposure,
  or leaving a live session or forward open

Keep the skill concise and task-oriented. Prefer selection guidance, essential
examples, and non-obvious behavioral semantics over exhaustive schema copies.
Treat the public tool schemas and CLI help as the canonical field reference.

Do not put the following in the skill unless the user must act on it while
performing a normal tool or CLI workflow:

- deployment, bootstrap, certificate, listener, service, or broker/daemon
  configuration instructions
- repository layout, crate or module ownership, RPC routes, protocol internals,
  or implementation algorithms
- cache, probe, retry, buffering, compression, transport, or process-supervision
  mechanics
- implementation-specific details, build matrices, or platform internals;
  prefer advertised capabilities and public errors when callers can use those
- maintainer testing, release, debugging, or log-correlation procedures
- historical compatibility details or internal switches that a normal caller
  does not select

Document excluded material in config examples, component guides, source
comments, or maintainer instructions as appropriate. Keep root README updates
within the content boundary above. For optional tools, teach the caller how to
use them when exposed, but keep the configuration that exposes them outside the
skill.

## Project Overview

This repository is a Rust 2024 workspace for a remote-first MCP server that
exposes Codex-style local-system tools across configured Linux, macOS, and
Windows targets. It ships a Rust daemon and a C++11 daemon, each with native
POSIX and Windows build paths. The GNU make matrix separates the Win32 API
floor from the Winsock version and Windows family macros, covering a Winsock 1
path tested on Windows NT 3.51 and Windows NT 4.0, an NT 4.0 Winsock 2 path,
Windows 2000 and Windows XP combinations, and an ANSI Win32 API Winsock 1.1
and Winsock 2 path tested on Windows 95 and Windows 98 SE. In this repository,
"Windows XP-compatible" means a toolchain and binary target that can both
compile the C++ daemon as C++11 and target Windows XP.

For legacy Windows compatibility work, keep daemon-owned Win32 API usage
separate from compiler target libraries and vendored `winpty` compatibility
concerns. The root README should summarize platform support; detailed build
paths and compatibility notes belong in the C++ daemon guide.

The default MCP tool surface is:

- `remote_list_targets`
- `remote_exec_command`
- `remote_write_stdin`
- `remote_apply_patch`
- `remote_view_image`
- `remote_transfer_files`
- `remote_forward_ports`
- default-hidden `remote_read`, `remote_write`, and `remote_edit` when explicitly enabled in broker
  config

Set broker `prepend_tool_names = false` only when compatibility with legacy
unprefixed MCP tool names is required.

The architecture is intentionally split:

- `remote-exec-broker`: MCP server over stdio or streamable HTTP. It
  validates `target`, routes calls, owns MCP-visible `session_id` and
  `forward_id` namespaces, and hosts the `remote-exec` CLI client
  implementation.
- `remote-exec-host`: shared Rust host runtime used by the Rust daemon and
  broker-host `local` behavior. It owns transport-neutral exec, patch, text
  file, image, transfer, path, sandbox, and port-forward host logic.
- `remote-exec-daemon`: per-machine Rust daemon. It serves yamux control, RPC,
  transfer, and forwarding streams over mTLS by default or an explicit plain
  transport, with command sessions, patching, text file reads/writes/edits,
  image reads, streamed transfer, and sandbox checks.
- `remote-exec-daemon-cpp`: C++11 daemon. It implements the broker-daemon
  yamux protocol and supports optional OpenSSL or LibreSSL mTLS, POSIX
  BoringSSL mTLS, mbedTLS and PolarSSL providers, an explicit plain transport,
  and native POSIX and Windows builds.
- `remote-exec-proto`: shared MCP tool schemas, broker-daemon RPC payloads,
  sandbox configuration types, and port-forward protocol types.
- `remote-exec-admin`: operator CLI for certificate/bootstrap workflows.
- `remote-exec-pki`: reusable certificate generation, manifest, and secure
  private-key write helpers.

Avoid broad new abstraction layers unless the existing Linux, Windows, POSIX
C++11, and Windows-compatibility C++11 split actually needs them.

## Workspace Map

- `Cargo.toml`: Rust workspace manifest and shared dependency versions.
- `crates/remote-exec-broker/src/main.rs`: broker MCP server entrypoint.
- `crates/remote-exec-broker/src/bin/remote_exec.rs`: `remote-exec` CLI.
- `crates/remote-exec-broker/src/mcp_server.rs`: MCP tool registration and
  stdio/HTTP serving.
- `crates/remote-exec-broker/src/client.rs`: CLI/client-side tool invocation.
- `crates/remote-exec-broker/src/tools/`: MCP tool handlers.
- `crates/remote-exec-broker/src/port_forward/`: broker-owned forward store,
  mux supervision, reconnect state, and limits.
- `crates/remote-exec-broker/tests/`: MCP/broker, CLI, transfer, TLS, plain
  transport, port-forward, and multi-target coverage.
- `crates/remote-exec-host/src/`: shared host runtime.
- `crates/remote-exec-host/src/exec/`: host-local command/session backends.
- `crates/remote-exec-host/src/transfer/`: streamed transfer source/destination
  logic, root planning, and the yamux transfer protocol.
- `crates/remote-exec-host/src/file.rs`: host-local hidden file tool logic.
- `crates/remote-exec-daemon/src/`: Rust daemon config, TLS, mux serving, and
  RPC handler glue around `remote-exec-host`.
- `crates/remote-exec-daemon/tests/`: Rust daemon RPC coverage.
- `crates/remote-exec-daemon-cpp/`: C++ daemon source and headers, config
  example, GNU/BSD/NMAKE build files, and C++ tests.
- `crates/remote-exec-proto/src/public.rs`: MCP tool arguments and results.
- `crates/remote-exec-proto/src/rpc.rs` and `src/rpc/`: broker-daemon RPC
  request/response and typed error contracts.
- `crates/remote-exec-proto/src/port_forward.rs`: forward endpoint normalization
  and protocol helpers.
- `crates/remote-exec-host/src/host_path.rs` and `src/path_policy.rs`: endpoint
  path resolution and native path syntax.
- `crates/remote-exec-proto/src/sandbox.rs`: shared allow/deny configuration types;
  compilation and enforcement belong to `remote-exec-host/src/sandbox.rs`.
- `crates/remote-exec-admin/src/`: certificate/bootstrap CLI.
- `crates/remote-exec-pki/src/`: PKI generation and manifest helpers.
- `configs/*.example.toml`: canonical Rust broker/daemon config examples.
- `tests/support/`: shared test support outside a single crate.
- `portable-pty/` and `winptyrs/`: vendored/local PTY support crates.
- `yamux/`: maintained yamux fork for native probes, stream cancellation, and
  connection scheduling. Its README records the upstream baseline and local
  changes; transport integration tests live in `crates/remote-exec-mux/tests/`.

## Architecture Rules

- Preserve broker-owned MCP-visible ID namespaces. MCP-visible `session_id` and
  `forward_id` values are opaque broker runtime tokens. Never expose
  daemon-local process IDs, daemon-local session IDs, stream IDs, or tunnel
  internals through the MCP API.
- Keep target selection explicit for machine-local operations. Broker-side
  validation and routing are part of the MCP interface contract.
- Maintain per-target isolation. A session, file operation, or forward created
  for one target must not be usable as another target.
- A broker's targets must refer to distinct daemon identities. Aliases pointing
  two targets at the same daemon are unsupported. Check verified identity before
  activating a candidate; ordinary reconnects retain the target's identity
  binding, and identity conflicts remain recoverable through normal retry.
- Keep `remote_list_targets` broker-local and cache-based. It must not probe daemons at
  read time. It should report current cached daemon metadata truthfully,
  including exec, patch, PTY, file-tool, image, and port-forward capability
  flags.
- Preserve startup tolerance for unreachable targets. Broker startup may
  succeed with temporarily unavailable daemons; identity and availability are
  verified before the first forwarded call.
- Preserve the trust model: choosing a target grants broad access on that
  machine, optionally narrowed only by static allow/deny sandbox config for
  path-based operations. Do not add interactive approval or sandbox-escalation
  flows unless the task explicitly changes the security model.
- Preserve broker-host `local` semantics:
  - `[local]` enables `target: "local"` for `remote_exec_command`, `remote_write_stdin`,
    `remote_apply_patch`, and `remote_view_image`.
  - `remote_transfer_files` may use broker-host filesystem access with
    `target: "local"` even when `[local]` is omitted.
  - `remote_forward_ports` may use broker-host network access with side `"local"` even
    when `[local]` is omitted.
  - Broker `host_sandbox` applies to broker-host filesystem access, not to
    `remote_forward_ports` network access.
- Use yamux forwarding. The legacy v4 port tunnel is removed; do not
  reintroduce it.
- Keep `remote_forward_ports` state authoritative in its runtime. Public `phase`
  is a snapshot of that lifecycle and its actual relay resources. Do not restore
  parallel `status`, per-side health, or unused Draining/Degraded states.
- Retain finished forward outcomes after resources are released. The first MCP
  result that publishes a terminal snapshot starts a fixed 60-second retention;
  subsequent reads do not extend it. Finished records consume no live quota and
  do not prevent connection rotation.
- Finish a closing forward only after its local relay resources actually end.
  Closed confirms remote removal; an unconfirmed remote release is a retained
  failure with cleanup responsibility owned by the target connection runtime.
  History expiry and caller cancellation must not discard that responsibility.
- Forwarding reconnect preserves the forward and future listen-side traffic when
  only broker-daemon transport is lost and the daemon stays alive. Active TCP
  streams and UDP per-peer connector state are not preserved.
- Detached forward listeners use `broker_disconnect_ttl_seconds` for retention.
  Reconnecting the broker owner cancels owner expiry; only registering a retained
  forward again cancels that listener's detached expiry. Unclaimed listeners
  still expire after a broker restart that loses its in-memory forward IDs.
- Keep Rust and C++ daemon behavior aligned for MCP behavior and the
  broker-daemon protocol. Report capability differences through target metadata
  or documented errors.
- Keep C++ mux protocol state and descriptor teardown on the owning event loop.
  Blocking jobs must not retain or lock `MuxSession`; post value results back to
  its loop before locking the weak session. Transfer backends own their actual
  file cleanup through worker completion, including cancellation and a full pool.
- Keep disconnected broker resource retention separate from connection liveness.
  The daemon retains the same broker owner's resources for one hour by default,
  then evicts what remains through the actual resource owners. Reconnection
  before expiry resumes that owner; callbacks from an expired owner cannot act
  on resources belonging to a later owner with the same principal.
- Keep exec output driven by output, process-exit and transport readiness events.
  Output EOF is separate from process exit, and source session capacity is freed
  only after owned process, capture and control work has actually ended. Do not
  restore per-session output scanners or worker threads waiting for control locks.
- Keep daemon exec ownership and capacity authoritative in the physical source
  registry: Rust host SessionStore and C++ ExecService. Apply global and per-owner
  limits there, including pending creation; do not mirror exec owners or live
  counts in the transport ownership ledger. Creation interests protect startup
  cleanup and capacity eviction, and ordinary access does not complete Takeover.
- Keep exec source terminal results immutable and publish them once from the
  source owner. Broker session records own captured results and caller delivery;
  views and archives consume that typed result instead of maintaining parallel
  finished/status/exit/error fields. Replay read failures do not overwrite an
  already committed process result.
- Reconcile a restored exec archive with its broker record before publishing a
  view. Distinguish removed endpoints from endpoints whose identities are still
  unverified; an empty identity cache does not prove that a source disappeared.
- Own and join broker exec runtimes and transcript managers together. Closing
  the broker stops those observers while retaining resumable daemon sources;
  closing a work group must also stop admission of derived work under its lock.
- Keep exec output completion separate from source release. Output streams end
  after their terminal event; an accepted release remains owned until actual
  resource cleanup and source registry removal. Transport FIN, caller fetch,
  and a missing authorization entry do not prove resources were released.
- Explicit exec abandonment and owner expiry must cancel physical output reads
  and join their workers without requiring EOF or a successful terminal. Normal
  capture still waits for the source's real output completion.
- Do not churn the broker-daemon protocol casually. It is internal to this
  workspace and may be changed when the old protocol is badly designed,
  insufficient for a new requirement, or clearly increasing maintenance risk,
  but such changes should update the Rust broker, Rust daemon, C++ daemon, and
  compatibility tests together.

## Change Guidance

Protocol generation has three declaration boundaries:

- Rust wire types define payload shapes; `contract/id_tlv.toml` defines their
  stable field IDs, presence, enum values and minor evolution.
- `contract/contract.toml` defines message IDs, payload associations and ordinary
  RPC request/response pairs. Use the generated descriptors at typed message
  boundaries; keep stream ownership and scheduling in the runtime.
- `contract/stores.toml` defines each private disk layout independently of the
  live protocol. Its generated record codecs preserve unknown fields and the
  declared immutable raw payloads; file transactions and semantic validation
  remain with the store owner.

Run `cargo run -p xtask -- gen` after changing these declarations and include the
generated outputs. `cargo run -p xtask -- gen --check` checks both production
codecs and generated test adapters. JSON fixture codecs belong to test builds.
Keep independent byte vectors and malformed-input tests alongside generated
adapters.

When changing MCP tool arguments, result fields, validation, text output, or
structured-content behavior, update these together:

- `crates/remote-exec-proto/src/public.rs`
- `crates/remote-exec-broker/src/mcp_server.rs`
- `crates/remote-exec-broker/src/client.rs`
- `crates/remote-exec-broker/src/tools/registry.rs`
- the relevant broker tool handler under `crates/remote-exec-broker/src/tools/`
- `crates/remote-exec-broker/src/bin/remote_exec.rs` when the CLI surface should
  expose the behavior
- Rust daemon RPC routes/handlers when daemon behavior changes
- `crates/remote-exec-daemon-cpp` for behavior or broker-daemon protocol
  changes
- `configs/*.example.toml` when configuration changes; update `README.md` only
  within its content boundary above, and
  `skills/using-remote-exec-mcp/SKILL.md` only when the change affects a normal
  caller's tool or CLI workflow under its content boundary above
- MCP/broker tests, not only daemon internals

When changing broker-daemon RPC contracts:

- update `crates/remote-exec-proto/src/rpc.rs` or `src/rpc/`
- update `crates/remote-exec-broker/src/daemon_client.rs`
- update Rust daemon mux route/handler paths
- update `remote-exec-host` if the host runtime owns the behavior
- update `remote-exec-daemon-cpp` for RPC implemented by the C++ daemon
- keep typed RPC error codes stable where retry, normalization, or tests depend
  on them
- protocol changes are allowed when they simplify a bad design or satisfy a new
  requirement, but avoid compatibility churn without a concrete reason

When changing `remote_forward_ports`:

- update `crates/remote-exec-proto/src/public.rs`
- update `crates/remote-exec-proto/src/port_forward.rs`
- update `crates/remote-exec-broker/src/tools/port_forward.rs`
- update `crates/remote-exec-broker/src/port_forward/`
- update `crates/remote-exec-host/src/port_forward/`
- update `crates/remote-exec-daemon/src/mux/` for daemon-side forwarding
- update `crates/remote-exec-daemon-cpp/include/mux/` and
  `crates/remote-exec-daemon-cpp/src/mux/` for C++ daemon forwarding behavior
- update broker, daemon, C++ tests, and config examples; update README and skill
  content only when their respective content boundaries above call for it

When changing transfer behavior or capability reporting:

- update `crates/remote-exec-broker/src/tools/transfer.rs` and `stream.rs`
- update `crates/remote-exec-broker/src/tools/targets.rs` if metadata changes
- update `crates/remote-exec-host/src/transfer/`
- update `crates/remote-exec-daemon/src/mux/transfer.rs`
- update `crates/remote-exec-daemon-cpp/src/mux/mux_session.*` and
  `crates/remote-exec-daemon-cpp/src/transfer/transfer_stream.*`
- update config comments and transfer tests; update the C++ guide for platform
  workflow changes, and README and skill content within their boundaries above

When changing sandbox behavior:

- update `crates/remote-exec-proto/src/sandbox.rs`
- update broker `host_sandbox` config/enforcement
- update Rust daemon sandbox config/enforcement
- update C++ daemon sandbox config/enforcement
- update config examples; update README only within its content boundary above

When changing certificate/bootstrap behavior:

- update `crates/remote-exec-admin`
- update `crates/remote-exec-pki`
- update config examples; update README when the TLS/bootstrap workflow changes

## Testing Expectations

Run targeted tests for the area changed before broader checks.

Keep test support code shared, not copy-pasted. Recurring slop in this
codebase has been per-file reimplementations of helpers that already live
in a shared home. Before adding a test helper, check these first:

- Rust broker tests: `crates/remote-exec-broker/tests/support/` (fixtures,
  spawners, stub daemons, the shared `tunnel_drop_proxy` module)
- Rust daemon tests: `crates/remote-exec-daemon/tests/support/`
- Cross-crate Rust test helpers: `crates/remote-exec-test-support/`
- C++ tests: `crates/remote-exec-daemon-cpp/tests/` shared headers
  (`test_assert.h`, `test_filesystem.h`,
  `test_contract_fixtures.h`, `test_tar_helpers.h`)

A helper used by more than one test file belongs in the shared home for
that side, not duplicated per file. `#[allow(dead_code)]` on shared
helpers is acceptable when another test target uses them.

Focused Rust commands:

- `cargo test -p remote-exec-daemon --test exec_rpc`
- `cargo test -p remote-exec-daemon --test patch_rpc`
- `cargo test -p remote-exec-daemon --test image_rpc`
- `cargo test -p remote-exec-daemon --test mux_transfer`
- `cargo test -p remote-exec-daemon --test mux_forward`
- `cargo test -p remote-exec-daemon --test mux_interop -- --ignored` (POSIX C++ client)
- `cargo test -p remote-exec-daemon --test health`
- `cargo test -p remote-exec-broker --test mcp_exec`
- `cargo test -p remote-exec-broker --test mcp_assets`
- `cargo test -p remote-exec-broker --test mcp_transfer`
- `cargo test -p remote-exec-broker --test mcp_rust_daemon_transfer`
- `cargo test -p remote-exec-broker --test mcp_cpp_daemon_tools -- --ignored`
- `cargo test -p remote-exec-broker --test mcp_cpp_daemon_transfer -- --ignored`
- `cargo test -p remote-exec-broker --test mcp_forward_limits`
- `cargo test -p remote-exec-broker --test mcp_forward_ports_cpp -- --ignored`
- `cargo test -p remote-exec-broker --test mcp_cli`
- `cargo test -p remote-exec-broker --test mcp_http`
- `cargo test -p remote-exec-broker --test mcp_tls -- --ignored` (TLS-enabled C++ daemon)
- `cargo test -p remote-exec-broker --test multi_target -- --nocapture`
- `cargo test -p remote-exec-admin --test dev_init`
- `cargo test -p remote-exec-admin --test certs_issue`
- `cargo test -p remote-exec-pki --test dev_init_bundle`

Focused C++ commands:

- `make -C crates/remote-exec-daemon-cpp check-posix`
- `make -C crates/remote-exec-daemon-cpp test-host-mux-connection`
- `make -C crates/remote-exec-daemon-cpp prepare-openssl-xp OPENSSL_DEPS_DIR="$PWD/crates/remote-exec-daemon-cpp/build/deps-mingw-xp"`
- `make -C crates/remote-exec-daemon-cpp check-windows-xp OPENSSL_ROOT="$PWD/crates/remote-exec-daemon-cpp/build/deps-mingw-xp/openssl-1.1.1w"`
- `make -C crates/remote-exec-daemon-cpp prepare-openssl-xp-1.0.x OPENSSL_DEPS_DIR="$PWD/crates/remote-exec-daemon-cpp/build/deps-mingw-xp"` when an OpenSSL 1.0.x compatibility build is required
- `bmake -C crates/remote-exec-daemon-cpp check-posix` when validating the BSD
  make path
- `nmake /f crates\remote-exec-daemon-cpp\NMakefile check-msvc-xp` from an x86
  Visual Studio developer prompt with an XP-capable C++11 toolset

Useful Windows cross-target compile gates from Linux:

- `cargo check --workspace --all-targets --all-features --target x86_64-pc-windows-gnu`
- `cargo clippy --workspace --all-targets --all-features --target x86_64-pc-windows-gnu -- -D warnings`
- `cargo build --workspace --all-targets --all-features --target x86_64-pc-windows-gnu`

Do test under wine if that is needed and wine is available.

For cross-cutting or MCP/user-facing behavior changes, finish with this quality
gate:

- `cargo test --workspace`
- `cargo fmt --all --check`
- `cargo clippy --workspace --all-targets --all-features -- -D warnings`
- `crates/remote-exec-daemon-cpp/scripts/clang_format.sh check`
- relevant C++ checks for touched C++ code

Before any commit, `cargo fmt --all --check` must pass. If a formatting problem
is discovered only after a commit, add a separate format-correcting commit
rather than folding unrelated formatting changes into a later commit.

C++ daemon sources, headers, and tests are formatted with the root
`.clang-format`. Run
`crates/remote-exec-daemon-cpp/scripts/clang_format.sh format` before
committing C++ changes, and expect
`crates/remote-exec-daemon-cpp/scripts/clang_format.sh check` to pass in CI.

## Editing Notes

- Commit each completed change after appropriate validation, before moving on
  to another task. Include only changes belonging to the task.
- Keep generated artifacts out of the repo. Do not commit `target/`,
  `crates/remote-exec-daemon-cpp/build/`, generated certificates, private keys,
  or ad hoc test output.
- `Cargo.lock` is tracked. Update it only when dependency changes require it.
- Do not rewrite historical files under `docs/` unless the task explicitly asks
  for historical-doc maintenance.
- If user-facing behavior changes, include or update MCP/broker behavior tests
  and docs in the same change.
- For C++ daemon work, keep the GNU make, BSD make, and NMAKE entry points
  aligned for shared build paths. BSD make is POSIX-only.
- For Windows behavior, verify Windows-only Rust code with an appropriate local
  Windows target when CI failure risk is plausible.

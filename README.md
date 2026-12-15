# remote-exec-mcp

`remote-exec-mcp` lets agents run Codex-style system tools on configured Linux,
macOS, and Windows machines through one MCP server. Choose a target to run
commands, apply patches, view images, transfer files, or forward TCP/UDP ports.

The tool interface is influenced by [Codex](https://github.com/openai/codex).
This project provides its own broker and daemons.

## How It Works

Agents connect to a broker over MCP stdio or streamable HTTP. The broker routes
operations to a daemon on each remote machine. It can also expose its own host
or a selected remote machine as the logical `local` endpoint.

The Rust and C++ daemons provide the broad feature set. The C++ daemon supports
POSIX systems and both modern and legacy Windows, including Windows 95/98,
NT 3.x/4.0, and XP. The smaller C89 daemon supports OS/2 and POSIX with a
limited feature set. Platform-specific build instructions are in the
[C++ daemon guide](crates/remote-exec-daemon-cpp/README.md) and
[C89 daemon guide](crates/remote-exec-daemon-c89/README.md).

| Program | Purpose |
| --- | --- |
| `remote-exec-broker` | MCP server and target configuration. |
| `remote-exec-daemon` | Rust daemon for each remote machine. |
| `remote-exec-daemon-cpp` | C++11 daemon with native POSIX and Windows builds. |
| `remote-exec-daemon-c89` | Small C89 daemon for OS/2 and POSIX. |
| `remote-exec` | CLI for invoking tools through a broker. |
| `remote-exec-admin` | Certificate and bootstrap utilities. |
| `apply_patch` | Standalone local patch CLI. |

## Tools

| MCP tool | Purpose |
| --- | --- |
| `remote_list_targets` | List configured targets, health, and capabilities. |
| `remote_exec_command` | Start a command on one target. |
| `remote_write_stdin` | Send input to or fetch output from a command session. |
| `remote_apply_patch` | Apply a Codex-style patch on one target. |
| `remote_view_image` | Read an image from one target. |
| `remote_transfer_files` | Copy files or directory trees between endpoints. |
| `remote_forward_ports` | Open, list, or close TCP/UDP forwards. |

Optional `remote_read`, `remote_write`, and `remote_edit` text tools can be
exposed through `[tools.file]` in the broker config. Tool names have a `remote_`
prefix by default; `prepend_tool_names = false` enables unprefixed names.

See the [tool and CLI usage guide](skills/using-remote-exec-mcp/SKILL.md) for
agent workflows. Tool schemas and CLI `--help` describe individual inputs.

## Quick Start

Rust builds require Rust 1.85.0 or newer:

```bash
cargo build --workspace --release
```

The Rust executables are under `target/release/`. Make them available on your
PATH, or replace the program names below with their paths under `target/release/`.

Start with the [broker example](configs/broker.example.toml) and
[Rust daemon example](configs/daemon.example.toml). Generate development TLS
certificates and configuration snippets for a target:

```bash
remote-exec-admin certs dev-init \
  --out-dir ./remote-exec-certs \
  --target builder-a
```

Apply the generated snippets to your configs, set the target's reachable
address, and choose existing work directories. When connecting by a different
hostname or IP, include it with `--san`; see
`remote-exec-admin certs dev-init --help` for certificate options.

Start the daemon on the target and the broker on the machine serving MCP:

```bash
remote-exec-daemon configs/daemon.example.toml
remote-exec-broker configs/broker.example.toml
```

Upgrade the broker and daemons together using matching releases or revisions.

The broker serves MCP over stdio by default. Configure your MCP client to launch
it with the broker config path as its argument.

Check the configured targets through the CLI:

```bash
remote-exec --broker-config configs/broker.example.toml list-targets
```

For the C++ daemon on a POSIX host:

```bash
make -C crates/remote-exec-daemon-cpp all-posix
crates/remote-exec-daemon-cpp/build/remote-exec-daemon-cpp \
  crates/remote-exec-daemon-cpp/config/daemon-cpp.example.ini
```

Use the [C++ daemon guide](crates/remote-exec-daemon-cpp/README.md) for TLS
libraries and Windows builds. The [C89 daemon guide](crates/remote-exec-daemon-c89/README.md)
covers its build requirements and supported feature set.

## Configuration

The example configs document available settings and defaults:

| File | Configuration |
| --- | --- |
| [broker.example.toml](configs/broker.example.toml) | MCP transport, targets, TLS, `local`, tools, and broker limits. |
| [daemon.example.toml](configs/daemon.example.toml) | Rust daemon connection, work directory, shell, sandbox, and resource limits. |
| [daemon-cpp.example.ini](crates/remote-exec-daemon-cpp/config/daemon-cpp.example.ini) | C++ daemon settings and platform options. |
| [daemon-c89.example.ini](crates/remote-exec-daemon-c89/config/daemon-c89.example.ini) | C89 daemon settings for OS/2 and POSIX. |

The Rust and C++ daemons support direct connections and reverse mode, with
alternative addresses for failover. The C89 daemon supports direct and reverse
modes. Temporarily unreachable targets do not prevent broker startup.

Use the generated certificate snippets to configure mutual TLS with the Rust
and C++ daemons. The C89 daemon supports plain TCP only. Plain transport
requires explicit opt-in in the broker and has no connection authentication or
encryption.

`default_workdir` must exist before starting the daemon or embedded local
runtime. Use paths native to each machine, such as `/srv/work` on Linux,
`/Users/you/work` on macOS, or `C:/work` on Windows.

Keep broker and daemon identity and state settings when restarting an existing
installation. Session mappings and saved output can then be reused where the
underlying daemon session remains available.

### The `local` Endpoint

| Broker configuration | Meaning of `local` |
| --- | --- |
| `[local]` | Run tools on the broker host. |
| `local = "builder-a"` | Run tools through the selected remote daemon, including transfers and forwarding. |
| Neither | Broker-host access is available for transfers and forwarding only. |

The two configuration forms are mutually exclusive. In relay mode, the selected
remote is exposed as `local` instead of its configured name. Returned paths
refer to that endpoint's filesystem.

### Streamable HTTP

To use a running broker from multiple clients, configure its MCP listener:

```toml
[mcp]
transport = "streamable_http"
listen = "127.0.0.1:8787"
path = "/mcp"
```

The CLI can then connect with
`--broker-url http://127.0.0.1:8787/mcp`.

## CLI Examples

Run a command:

```bash
remote-exec --broker-config configs/broker.example.toml \
  exec builder-a --workdir /srv/project 'cargo test'
```

Copy a file:

```bash
remote-exec --broker-config configs/broker.example.toml \
  cp -p /tmp/source.txt builder-a:/tmp/dest.txt
```

Forward a local port to a remote service:

```bash
remote-exec --broker-url http://127.0.0.1:8787/mcp \
  forward-ports open \
  --listen-side local \
  --connect-side builder-a \
  --forward tcp:127.0.0.1:15432=127.0.0.1:5432
```

Use a running broker for persistent forwards. `--broker-config` creates broker
state for one CLI invocation.

Use `--json` for JSON output and `--help` for command options.
`apply-patch --input-file -` and `write-stdin --chars-file -` read their payload
from stdin.

## Behavior To Know

- Running commands return a `session_id` for subsequent input or output fetches.
  Command sessions belong to the target where they were started.
- Command results include a bounded output preview. When `output_path` is
  returned, it points to the saved transcript on the `local` endpoint. Output
  retention is bounded; consult reported gaps when output is no longer available.
- Patches and transfers can leave partial changes after a failure. Review the
  result before retrying operations that overwrite files.
- Forwarding can recover future traffic after a temporary connection loss.
  Existing TCP connections and UDP peer state are not preserved. Use
  `forward-ports list` to inspect readiness.
- Broker restarts can resume remote command sessions using saved state. Forwards
  must be recreated after a broker restart. A daemon restart ends its command
  sessions and forwards.
- Daemon resource limits apply to commands and forwarding. Session capacity
  pressure can retire older commands; broker limits provide additional caps.

## Security

Selecting a target grants broad access to that machine. Secure broker access
and use mutual TLS for daemon connections across untrusted networks.

Static allow/deny path rules can narrow file operations and command starting
directories. They do not confine arbitrary commands. Disabling patching does not
prevent enabled command execution from modifying files.

Forwarding can expose services beyond loopback addresses. Choose bind addresses
and network access accordingly. Path sandbox rules do not restrict forwarding.

## Development

Basic workspace checks:

```bash
cargo test --workspace
cargo fmt --all --check
cargo clippy --workspace --all-targets --all-features -- -D warnings
```

See [AGENTS.md](AGENTS.md) for repository conventions and focused checks, and the
[C++ daemon guide](crates/remote-exec-daemon-cpp/README.md) for its build and test
commands. Files under `docs/` are historical planning and audit context.

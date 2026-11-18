# Maintained yamux source

This directory contains the complete library source from the published
`yamux` 0.14.1 crate, with local transport behavior changes. It is a direct path
dependency of the parent workspace and is maintained separately from the Rust
1.85 compatibility patches under `third_party/rust-patches/`.

Upstream: <https://github.com/paritytech/yamux>, commit
`cc3d0e89f615ef4f329f7a246c95a8ff1e8cc12d`, package directory `yamux/`.
The original Apache-2.0 OR MIT licenses and copyright notices are retained.
`Cargo.toml` and `Cargo.toml.orig` add `bytes` for owned payloads and Tokio I/O
traits/utilities for reads into uninitialized spare capacity. This is a crate
source snapshot, not a checkout of the entire upstream repository and its test
support packages.

## Local changes

- **Owned payloads** (`src/frame.rs`, `src/frame/io.rs`, `src/chunks.rs`,
  `src/connection/stream.rs`): immutable byte ranges move through stream and
  connection queues. `poll_write_owned` and `poll_write_chunks` preserve the
  caller's data on backpressure and share accepted ranges without payload
  copies. A data frame can own several memory segments, so application headers
  do not require extra tiny yamux frames. Borrowed `AsyncWrite` retains its
  ordinary copy contract and uses the same window and admission logic.

- **Native probes** (`src/connection.rs`, `src/connection/rtt.rs`): expose
  `Connection::request_ping` and `Connection::take_ping_ack` using the existing
  RTT nonce allocator. Expired or superseded Pongs are ignored. The caller owns
  scheduling and deadlines and must continue polling the connection to observe
  probe completion. No runtime timer or task is started here.
- **Stream capacity isolation** (`src/connection.rs`): a local outbound limit
  returns `TooManyStreams` while preserving the connection. Excess inbound
  streams receive RST rather than a connection-wide protocol failure.
- **Closure observation** (`src/connection/stream.rs`): `Stream::poll_closed`
  observes reset/complete closure during asynchronous preparation without
  consuming application bytes or treating a peer FIN as reset.
- **Explicit cancellation** (`src/connection/stream.rs`, `src/connection.rs`,
  `src/lib.rs`): the public, cloneable `AbortHandle` abandons both directions,
  including after write-side FIN. It closes command admission, wakes local
  waiters, and preserves accepted Data/FIN order before RST. Normal FIN followed
  by Drop remains graceful. Repeated write shutdown does not queue another FIN.
- **Bounded connection scheduling** (`src/connection.rs`): advance both receive
  and send directions under backpressure. A finite 32-frame queue lets pending
  Pong/RST replies coexist with continued reads. Each poll yields after at most
  64 scheduling steps or its approximately 1 MiB accepted-frame budget; exhausting
  the control queue terminates the connection explicitly.
- **Fatal termination** (`src/connection.rs`, `src/error.rs`): a local fatal
  protocol error leaves the active state immediately and runs existing cleanup.
  GOAWAY is best effort at a valid write boundary, without waiting indefinitely
  for a peer that does not read. Unused internal-error frame helpers were removed
  from `src/frame.rs` and `src/frame/header.rs`.
- **Bounded frame I/O** (`src/frame/io.rs`): native frame read/write state
  machines yield after a finite number of steps while retaining partial headers,
  payloads and offsets. `src/frame.rs` supplies internal frame-length accounting
  for the connection's byte budget.
- **Initialized receive ranges** (`src/frame/io.rs`, `src/connection.rs`,
  `src/connection/stream.rs`): connection transports use Tokio's I/O traits so
  `ReadBuf` preserves the initialized range down to TCP/TLS. Frame bodies grow
  with received bytes instead of zeroing the full advertised length first.
  Streams retain their futures I/O interfaces and additionally expose Tokio
  reads, avoiding a Compat adapter that would initialize borrowed read buffers
  before copying already initialized stream chunks.

The yamux wire format is unchanged. Broker/daemon activation, application
framing, scope guards, open/probe interest ownership and driver completion
notification belong to the parent project's `remote-exec-mux` and callers.
The C++ yamux implementation is maintained separately in the C++ daemon.

## Validation and updates

The maintained source tree is authoritative. Compare it with the published
0.14.1 crate or the pinned upstream package when reviewing the full delta;
the former `heartbeat.patch` described only the initial probe changes and has
been removed.

From the parent workspace, run `cargo test -p remote-exec-mux` for native probe,
capacity, open/abort, normal FIN, partial-frame, bidirectional-pressure and
fatal-close regressions. Then run the relevant Rust daemon and broker tests.
Upstream property-test support is not included in this published-crate snapshot.

# yamux 0.14.1 connection lifecycle patch

This is the source published as `yamux` 0.14.1, under its original Apache-2.0
or MIT licenses. It is pinned through the workspace `[patch.crates-io]` table.

The local change is confined to `src/connection.rs`,
`src/connection/rtt.rs` and `src/connection/stream.rs`;
`heartbeat.patch` records the upstream diff.
It exposes `Connection::request_ping` and `Connection::take_ping_ack`, using
the existing RTT nonce allocator. Expired or superseded Pongs are ignored.
The caller owns scheduling and deadlines, and must keep polling the connection
and drain probe completion even when no application stream was received.
Local outbound stream capacity returns `TooManyStreams` without tearing down
existing streams. Other connection failures still use upstream cleanup.
Excess inbound streams are rejected with RST instead of ending the connection.
`Stream::poll_closed` lets a pending handler observe RST without consuming
application bytes or treating FIN as a reset.
No timers or runtime dependencies were added to yamux.

When updating this dependency, rebase the patch and run the native-probe and
queue-saturation tests in `remote-exec-mux/tests/mux.rs`.

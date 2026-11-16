# yamux 0.14.1 connection lifecycle patch

This is the source published as `yamux` 0.14.1, under its original Apache-2.0
or MIT licenses. It is pinned through the workspace `[patch.crates-io]` table.

The maintained sources include connection scheduling, stream lifecycle, and
frame I/O changes. `heartbeat.patch` records the original heartbeat delta only;
the source tree is authoritative for the complete local patch.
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

`Stream::abort_handle` explicitly abandons both directions, including after
write-side FIN. Reset closes that stream's command admission and drains its
accepted Data/FIN frames before sending RST. Ordinary FIN followed by Drop keeps
its graceful semantics so a late reader can still consume the response.

The driver advances receive and send directions together, uses a bounded queue
for Pong and stream rejection frames, and yields after bounded frame/byte work.
Partial native frame I/O remains owned across each yield. Fatal protocol errors
stop local dispatch immediately and never wait for an unread GOAWAY to flush.

When updating this dependency, rebase the patch and run the native-probe and
queue-saturation tests in `remote-exec-mux/tests/mux.rs`, plus the open/abort,
bidirectional-pressure and fatal-close regressions in `tests/driver.rs`.

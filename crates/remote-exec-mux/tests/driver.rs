use std::time::Duration;

use remote_exec_mux::{MuxState, start_client, start_server};
use tokio::io::{AsyncReadExt, AsyncWriteExt};
use yamux::Config;

#[tokio::test]
async fn native_transport_reads_owned_data_without_initializing_the_destination_first() {
    use std::pin::Pin;
    use std::sync::Arc;
    use std::sync::atomic::{AtomicUsize, Ordering};
    use std::task::{Context, Poll};

    use remote_exec_mux::{read_frame, write_frame};
    use remote_exec_proto::generated::contract::MessageKind;
    use tokio::io::{AsyncRead, AsyncWrite, ReadBuf};

    struct Probe {
        inner: tokio::io::DuplexStream,
        uninitialized_read_bytes: Arc<AtomicUsize>,
    }

    impl AsyncRead for Probe {
        fn poll_read(
            mut self: Pin<&mut Self>,
            cx: &mut Context<'_>,
            buf: &mut ReadBuf<'_>,
        ) -> Poll<std::io::Result<()>> {
            let spare_is_uninitialized = buf.initialized().is_empty();
            let before = buf.filled().len();
            let result = Pin::new(&mut self.inner).poll_read(cx, buf);
            if matches!(result, Poll::Ready(Ok(()))) && spare_is_uninitialized {
                self.uninitialized_read_bytes
                    .fetch_add(buf.filled().len() - before, Ordering::Relaxed);
            }
            result
        }
    }

    impl AsyncWrite for Probe {
        fn poll_write(
            mut self: Pin<&mut Self>,
            cx: &mut Context<'_>,
            bytes: &[u8],
        ) -> Poll<std::io::Result<usize>> {
            Pin::new(&mut self.inner).poll_write(cx, bytes)
        }
        fn poll_flush(mut self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<std::io::Result<()>> {
            Pin::new(&mut self.inner).poll_flush(cx)
        }
        fn poll_shutdown(
            mut self: Pin<&mut Self>,
            cx: &mut Context<'_>,
        ) -> Poll<std::io::Result<()>> {
            Pin::new(&mut self.inner).poll_shutdown(cx)
        }
    }

    let (left, right) = tokio::io::duplex(64 * 1024);
    let received = Arc::new(AtomicUsize::new(0));
    let (client, _, _) = start_client(Box::new(left), Config::default());
    let (server, mut incoming, _) = start_server(
        Box::new(Probe {
            inner: right,
            uninitialized_read_bytes: received.clone(),
        }),
        Config::default(),
    );
    let mut sender = client.open_stream().await.unwrap();
    let payload = vec![0xa5; 32 * 1024];
    write_frame(&mut sender, MessageKind::RawData, &payload)
        .await
        .unwrap();
    let mut receiver = incoming.recv().await.unwrap();
    assert_eq!(
        read_frame(&mut receiver).await.unwrap(),
        (MessageKind::RawData, payload.clone())
    );
    assert!(received.load(Ordering::Relaxed) >= payload.len());
    client.close();
    server.close();
}

async fn native_frame(peer: &mut tokio::io::DuplexStream) -> ([u8; 12], Vec<u8>) {
    let mut header = [0; 12];
    peer.read_exact(&mut header).await.unwrap();
    let length = u32::from_be_bytes(header[8..12].try_into().unwrap()) as usize;
    let mut body = vec![0; if header[1] == 0 { length } else { 0 }];
    peer.read_exact(&mut body).await.unwrap();
    (header, body)
}

async fn send_native(
    peer: &mut tokio::io::DuplexStream,
    kind: u8,
    flags: u16,
    id: u32,
    value: u32,
    body: &[u8],
) {
    let mut header = [0; 12];
    header[1] = kind;
    header[2..4].copy_from_slice(&flags.to_be_bytes());
    header[4..8].copy_from_slice(&id.to_be_bytes());
    header[8..12].copy_from_slice(&value.to_be_bytes());
    peer.write_all(&header).await.unwrap();
    peer.write_all(body).await.unwrap();
}

async fn initial_ping(peer: &mut tokio::io::DuplexStream) {
    let (header, _) = native_frame(peer).await;
    assert_eq!(header[1], 2);
    let id = u32::from_be_bytes(header[8..12].try_into().unwrap());
    send_native(peer, 2, 2, 0, id, &[]).await;
}

#[tokio::test]
async fn an_ack_alone_resumes_an_open_and_cancelled_open_does_not_occupy_admission() {
    let (socket, mut peer) = tokio::io::duplex(64 * 1024);
    let (client, _inbound, _) = start_client(Box::new(socket), Config::default());
    initial_ping(&mut peer).await;
    let mut streams = Vec::new();
    for _ in 0..256 {
        streams.push(client.open_stream().await.unwrap());
    }
    streams[0].write_all(b"known-stream").await.unwrap();
    let (header, _) = native_frame(&mut peer).await;
    assert_eq!(header[1], 0);
    let id = u32::from_be_bytes(header[4..8].try_into().unwrap());
    let abandoned = tokio::spawn({
        let client = client.clone();
        async move { client.open_stream().await }
    });
    // A completed native probe puts the driver through its pending-open poll
    // before only the ACK below releases the backlog. No liveness ticker runs.
    let probe = tokio::spawn({
        let client = client.clone();
        async move { client.ping(Duration::from_secs(2)).await }
    });
    let (header, _) = native_frame(&mut peer).await;
    send_native(
        &mut peer,
        2,
        2,
        0,
        u32::from_be_bytes(header[8..12].try_into().unwrap()),
        &[],
    )
    .await;
    probe.await.unwrap().unwrap();
    abandoned.abort();
    assert!(matches!(abandoned.await, Err(error) if error.is_cancelled()));
    let next = tokio::spawn({
        let client = client.clone();
        async move { client.open_stream().await }
    });
    send_native(&mut peer, 1, 2, id, 0, &[]).await;
    let next = tokio::time::timeout(Duration::from_secs(2), next)
        .await
        .expect("ACK must wake a pending open without a heartbeat or inbound stream")
        .unwrap()
        .unwrap();
    drop(next);
    client.close();
}

#[tokio::test]
async fn normal_response_fin_and_drop_preserve_the_response_for_a_late_reader() {
    let (left, right) = tokio::io::duplex(128);
    let (client, _incoming, _) = start_client(Box::new(left), Config::default());
    let (server, mut incoming, _) = start_server(Box::new(right), Config::default());
    let mut request = client.open_stream().await.unwrap();
    request.write_all(b"request").await.unwrap();
    let mut response = incoming.recv().await.unwrap();
    let mut bytes = [0; 7];
    response.read_exact(&mut bytes).await.unwrap();
    response.write_all(b"complete response").await.unwrap();
    response.shutdown().await.unwrap();
    drop(response);
    let mut received = Vec::new();
    request.read_to_end(&mut received).await.unwrap();
    assert_eq!(received, b"complete response");
    assert!(
        !request.get_ref().get_ref().is_closed(),
        "peer FIN leaves our request direction open"
    );
    client.ping(Duration::from_secs(2)).await.unwrap();
    client.close();
    server.close();
}

#[tokio::test]
async fn typed_response_validation_aborts_bad_bodies_but_preserves_typed_errors() {
    use remote_exec_mux::{RpcError, RpcOperation, read_response_tlv, write_error, write_frame};
    use remote_exec_proto::error::Error as DomainError;
    use remote_exec_proto::rpc::RpcErrorCode;

    let (left, right) = tokio::io::duplex(4096);
    let (client, _incoming, _) = start_client(Box::new(left), Config::default());
    let (server, mut incoming, _) = start_server(Box::new(right), Config::default());
    for remote_error in [false, true] {
        let mut request = client.open_stream().await.unwrap();
        request.write_all(b"request").await.unwrap();
        let mut response = incoming.recv().await.unwrap();
        response.read_exact(&mut [0; 7]).await.unwrap();
        if remote_error {
            write_error(
                &mut response,
                &DomainError::new(RpcErrorCode::BadRequest, "expected rejection"),
            )
            .await
            .unwrap();
        } else {
            write_frame(
                &mut response,
                RpcOperation::FileEdit.response_kind(),
                b"invalid-json",
            )
            .await
            .unwrap();
        }
        response.shutdown().await.unwrap();
        let result = read_response_tlv::<remote_exec_proto::generated::messages::rpc::FileEdit>(
            &mut request,
        )
        .await;
        if remote_error {
            assert!(matches!(result, Err(RpcError::Remote(_))));
            assert!(
                !request.get_ref().get_ref().is_closed(),
                "a valid typed rejection must remain a graceful response"
            );
        } else {
            assert!(matches!(result, Err(RpcError::Protocol(_))));
            assert!(request.get_ref().get_ref().is_closed());
            tokio::time::timeout(
                Duration::from_secs(2),
                std::future::poll_fn(|cx| response.get_ref().get_ref().poll_closed(cx)),
            )
            .await
            .expect("invalid JSON must reset even after the responder sent FIN");
        }
        client.ping(Duration::from_secs(2)).await.unwrap();
    }
    client.close();
    server.close();
}

#[tokio::test]
async fn abort_after_fin_wakes_a_peer_writer_with_no_credit() {
    let (left, right) = tokio::io::duplex(4096);
    let (client, _incoming, _) = start_client(Box::new(left), Config::default());
    let (server, mut incoming, _) = start_server(Box::new(right), Config::default());
    let mut local = client.open_stream().await.unwrap();
    local.write_all(b"request").await.unwrap();
    let mut peer = incoming.recv().await.unwrap();
    peer.read_exact(&mut [0; 7]).await.unwrap();
    local.shutdown().await.unwrap();
    let mut fin = [0; 1];
    assert_eq!(peer.read(&mut fin).await.unwrap(), 0);
    peer.write_all(&vec![1; yamux::DEFAULT_CREDIT as usize])
        .await
        .unwrap();
    let blocked = tokio::spawn(async move { peer.write_all(b"blocked beyond the window").await });
    tokio::task::yield_now().await;
    assert!(!blocked.is_finished());
    local.abort_handle().abort();
    assert!(
        tokio::time::timeout(Duration::from_secs(2), blocked)
            .await
            .expect("explicit cancellation must reach a zero-credit peer")
            .unwrap()
            .is_err()
    );
    client.ping(Duration::from_secs(2)).await.unwrap();
    assert!(!client.is_closed());
    client.close();
    server.close();
}

#[tokio::test]
async fn both_fins_leave_buffered_data_available_without_aborting_the_stream() {
    use futures_util::FutureExt as _;

    let (left, right) = tokio::io::duplex(4096);
    let (client, _, _) = start_client(Box::new(left), Config::default());
    let (server, mut inbound, _) = start_server(Box::new(right), Config::default());
    let mut local = client.open_stream().await.unwrap();
    local.write_all(b"request").await.unwrap();
    local.shutdown().await.unwrap();

    let mut peer = inbound.recv().await.unwrap();
    let mut request = Vec::new();
    peer.read_to_end(&mut request).await.unwrap();
    assert_eq!(request, b"request");
    peer.write_all(b"complete").await.unwrap();
    peer.shutdown().await.unwrap();

    let abort = local.abort_handle();
    tokio::time::timeout(Duration::from_secs(2), abort.closed())
        .await
        .expect("both FINs must close the stream before reading the response");
    assert!(abort.aborted().now_or_never().is_none());
    let mut response = Vec::new();
    local.read_to_end(&mut response).await.unwrap();
    assert_eq!(response, b"complete");

    client.close();
    server.close();
}

#[tokio::test]
async fn reset_wakes_a_stream_reader_and_its_independent_closure_observer() {
    use std::pin::Pin;
    use std::task::Poll;

    use tokio::io::{AsyncRead, ReadBuf};

    let (left, right) = tokio::io::duplex(4096);
    let (client, _, _) = start_client(Box::new(left), Config::default());
    let (server, mut inbound, _) = start_server(Box::new(right), Config::default());
    let mut local = tokio::time::timeout(Duration::from_secs(2), client.open_stream())
        .await
        .expect("outbound stream opening should complete")
        .unwrap();
    local.write_all(b"x").await.unwrap();
    let peer = tokio::time::timeout(Duration::from_secs(2), inbound.recv())
        .await
        .expect("the peer should accept the stream")
        .unwrap();
    let mut peer = peer;
    assert_eq!(peer.read_u8().await.unwrap(), b'x');
    let closed = local.abort_handle();

    let (read_registered, read_ready) = tokio::sync::oneshot::channel();
    let read_task = tokio::spawn(async move {
        let mut buffer = [0; 1];
        let mut read_registered = Some(read_registered);
        std::future::poll_fn(|cx| {
            let mut read_buffer = ReadBuf::new(&mut buffer);
            let result = match Pin::new(&mut local).poll_read(cx, &mut read_buffer) {
                Poll::Pending => Poll::Pending,
                Poll::Ready(Ok(())) => Poll::Ready(Ok(read_buffer.filled().len())),
                Poll::Ready(Err(error)) => Poll::Ready(Err(error)),
            };
            if let Some(registered) = read_registered.take() {
                let _ = registered.send(result.is_pending());
            }
            result
        })
        .await
    });

    let (observer_registered, observer_ready) = tokio::sync::oneshot::channel();
    let observer_task = tokio::spawn(async move {
        let mut observer_registered = Some(observer_registered);
        let mut closed = Box::pin(async { tokio::join!(closed.closed(), closed.aborted()) });
        std::future::poll_fn(|cx| {
            let result = std::future::Future::poll(closed.as_mut(), cx);
            if result.is_pending() {
                if let Some(registered) = observer_registered.take() {
                    let _ = registered.send(());
                }
            }
            result
        })
        .await;
    });
    assert!(
        tokio::time::timeout(Duration::from_secs(2), read_ready)
            .await
            .expect("the stream reader should be polled")
            .unwrap(),
        "the stream read must start pending"
    );
    tokio::time::timeout(Duration::from_secs(2), observer_ready)
        .await
        .expect("the closure observer should be polled")
        .unwrap();

    peer.abort_handle().abort();
    assert_eq!(
        tokio::time::timeout(Duration::from_secs(2), read_task)
            .await
            .expect("the pending stream read must wake on reset")
            .unwrap()
            .unwrap(),
        0
    );
    tokio::time::timeout(Duration::from_secs(2), observer_task)
        .await
        .expect("the closure observer must wake independently of stream reads")
        .unwrap();
    client.ping(Duration::from_secs(2)).await.unwrap();
    client.close();
    server.close();
}

#[tokio::test]
async fn cancelling_a_scope_after_fin_resets_only_its_stream() {
    let (left, right) = tokio::io::duplex(4096);
    let (client, _incoming, _) = start_client(Box::new(left), Config::default());
    let (server, mut incoming, _) = start_server(Box::new(right), Config::default());
    let mut stream = client.open_stream().await.unwrap();
    let guard = stream.abort_guard();
    stream.write_all(b"request").await.unwrap();
    let mut peer = incoming.recv().await.unwrap();
    peer.read_exact(&mut [0; 7]).await.unwrap();
    stream.shutdown().await.unwrap();
    drop(guard);
    tokio::time::timeout(Duration::from_secs(2), async {
        loop {
            if peer.get_ref().get_ref().is_closed() {
                break;
            }
            let _ = peer.read(&mut [0; 1]).await;
            tokio::task::yield_now().await;
        }
    })
    .await
    .unwrap();
    client.ping(Duration::from_secs(2)).await.unwrap();
    client.close();
    server.close();
}

#[tokio::test]
async fn fatal_yamux_input_closes_locally_even_when_the_peer_never_reads_goaway() {
    let (socket, mut peer) = tokio::io::duplex(1);
    let (client, mut incoming, mut state) = start_client(Box::new(socket), Config::default());
    // The initial automatic Ping already blocks the write side. Reusing a
    // client-owned odd stream ID as a remote SYN is fatal, followed by a valid
    // remote ID which must never be dispatched.
    send_native(&mut peer, 0, 1, 1, 0, &[]).await;
    tokio::time::timeout(
        Duration::from_secs(2),
        state.wait_for(|s| matches!(s, MuxState::Closed(_))),
    )
    .await
    .expect("fatal closure cannot wait for peer reads")
    .unwrap();
    assert!(incoming.recv().await.is_none());
    assert!(client.is_closed());
}

#[tokio::test]
async fn abort_preserves_accepted_data_fin_and_partly_written_frame_order() {
    let (socket, mut peer) = tokio::io::duplex(7);
    let (client, _inbound, _) = start_client(Box::new(socket), Config::default());
    initial_ping(&mut peer).await;
    let mut stream = client.open_stream().await.unwrap();
    let payload = vec![42; 100_000];
    stream.write_all(&payload).await.unwrap();
    stream.shutdown().await.unwrap();
    stream.abort_handle().abort();
    let mut received = Vec::new();
    let mut saw_fin = false;
    tokio::time::timeout(Duration::from_secs(3), async {
        loop {
            let (header, body) = native_frame(&mut peer).await;
            let flags = u16::from_be_bytes(header[2..4].try_into().unwrap());
            if flags & 8 != 0 {
                assert!(saw_fin);
                break;
            }
            if flags & 4 != 0 {
                saw_fin = true;
            }
            if header[1] == 0 {
                received.extend(body);
            }
        }
    })
    .await
    .unwrap();
    assert_eq!(received, payload);
    assert!(!client.is_closed());
    client.close();
}

#[tokio::test]
async fn a_pending_pong_does_not_block_other_input_behind_a_backpressured_data_frame() {
    let (socket, mut peer) = tokio::io::duplex(64);
    let (client, mut incoming, _) = start_client(Box::new(socket), Config::default());
    initial_ping(&mut peer).await;
    let mut stream = client.open_stream().await.unwrap();
    stream.write_all(&vec![9; 32 * 1024]).await.unwrap();
    // The peer deliberately does not drain the outgoing data. Its Ping needs
    // a Pong behind that partly written Data, then a new stream must still be
    // received through the independent socket read direction.
    send_native(&mut peer, 2, 1, 0, 91, &[]).await;
    send_native(&mut peer, 0, 1, 2, 7, b"inbound").await;
    let mut inbound = tokio::time::timeout(Duration::from_secs(2), incoming.recv())
        .await
        .expect("pending Pong must not gate independent reads")
        .unwrap();
    let mut received = [0; 7];
    inbound.read_exact(&mut received).await.unwrap();
    assert_eq!(&received, b"inbound");
    assert!(!client.is_closed());
    client.close();
    client.wait_closed().await;
}

#[tokio::test]
async fn control_response_pressure_is_bounded_and_closes_explicitly() {
    let (socket, mut peer) = tokio::io::duplex(64);
    let (client, _inbound, mut state) = start_client(Box::new(socket), Config::default());
    initial_ping(&mut peer).await;
    let mut stream = client.open_stream().await.unwrap();
    stream.write_all(&vec![9; 32 * 1024]).await.unwrap();
    for id in 0..40 {
        if state.borrow().clone() != MuxState::Open {
            break;
        }
        let sending = send_native(&mut peer, 2, 1, 0, id, &[]);
        // Closure is expected during the flood; avoid treating its broken pipe
        // as a missing control response or silently growing an unbounded queue.
        tokio::select! {
            _ = state.changed() => break,
            _ = sending => {},
        }
    }
    tokio::time::timeout(Duration::from_secs(2), client.wait_closed())
        .await
        .unwrap();
    assert!(client.is_closed());
}

#[tokio::test]
async fn large_simultaneous_bidirectional_streams_keep_native_probes_and_close_usable() {
    let (left, right) = tokio::io::duplex(127);
    let (client, _incoming, _) = start_client(Box::new(left), Config::default());
    let (server, mut incoming, _) = start_server(Box::new(right), Config::default());
    let mut stream = client.open_stream().await.unwrap();
    stream.write_all(b"open").await.unwrap();
    let mut peer = incoming.recv().await.unwrap();
    peer.read_exact(&mut [0; 4]).await.unwrap();
    let a = tokio::spawn(async move {
        let (mut read, mut write) = tokio::io::split(stream);
        let sending = async {
            write.write_all(&vec![1; 1024 * 1024]).await.unwrap();
            write.shutdown().await.unwrap();
        };
        let receiving = async {
            let mut bytes = Vec::new();
            read.read_to_end(&mut bytes).await.unwrap();
            assert_eq!(bytes, vec![2; 1024 * 1024]);
        };
        tokio::join!(sending, receiving);
    });
    let b = tokio::spawn(async move {
        let (mut read, mut write) = tokio::io::split(peer);
        let sending = async {
            write.write_all(&vec![2; 1024 * 1024]).await.unwrap();
            write.shutdown().await.unwrap();
        };
        let receiving = async {
            let mut bytes = Vec::new();
            read.read_to_end(&mut bytes).await.unwrap();
            assert_eq!(bytes, vec![1; 1024 * 1024]);
        };
        tokio::join!(sending, receiving);
    });
    tokio::time::timeout(Duration::from_secs(5), async {
        let (probe_a, probe_b) = tokio::join!(
            client.ping(Duration::from_secs(2)),
            server.ping(Duration::from_secs(2))
        );
        probe_a.unwrap();
        probe_b.unwrap();
        a.await.unwrap();
        b.await.unwrap();
    })
    .await
    .unwrap();
    client.close();
    server.close();
    tokio::join!(client.wait_closed(), server.wait_closed());
}

#[tokio::test]
async fn continuously_ready_input_yields_to_local_shutdown_and_releases_the_transport() {
    use std::pin::Pin;
    use std::sync::{
        Arc,
        atomic::{AtomicBool, AtomicUsize, Ordering},
    };
    use std::task::{Context, Poll};
    struct Flood {
        reads: Arc<AtomicUsize>,
        dropped: Arc<AtomicBool>,
        offset: usize,
    }
    impl tokio::io::AsyncRead for Flood {
        fn poll_read(
            mut self: Pin<&mut Self>,
            _: &mut Context<'_>,
            buf: &mut tokio::io::ReadBuf<'_>,
        ) -> Poll<std::io::Result<()>> {
            // An ignorable WindowUpdate for an unknown stream is always ready.
            let header = [0, 1, 0, 0, 0, 0, 0, 2, 0, 0, 0, 0];
            let n = buf.remaining().min(header.len() - self.offset);
            buf.put_slice(&header[self.offset..self.offset + n]);
            self.offset = (self.offset + n) % header.len();
            self.reads.fetch_add(1, Ordering::Relaxed);
            Poll::Ready(Ok(()))
        }
    }
    impl tokio::io::AsyncWrite for Flood {
        fn poll_write(
            self: Pin<&mut Self>,
            _: &mut Context<'_>,
            bytes: &[u8],
        ) -> Poll<std::io::Result<usize>> {
            Poll::Ready(Ok(bytes.len()))
        }
        fn poll_flush(self: Pin<&mut Self>, _: &mut Context<'_>) -> Poll<std::io::Result<()>> {
            Poll::Ready(Ok(()))
        }
        fn poll_shutdown(self: Pin<&mut Self>, _: &mut Context<'_>) -> Poll<std::io::Result<()>> {
            Poll::Ready(Ok(()))
        }
    }
    impl Drop for Flood {
        fn drop(&mut self) {
            self.dropped.store(true, Ordering::SeqCst);
        }
    }
    let reads = Arc::new(AtomicUsize::new(0));
    let dropped = Arc::new(AtomicBool::new(false));
    let (client, _inbound, _) = start_client(
        Box::new(Flood {
            reads: reads.clone(),
            dropped: dropped.clone(),
            offset: 0,
        }),
        Config::default(),
    );
    tokio::time::timeout(Duration::from_secs(2), async {
        while reads.load(Ordering::Relaxed) < 64 {
            tokio::task::yield_now().await;
        }
        client.close();
        client.wait_closed().await;
    })
    .await
    .expect("a ready input flood must yield back to its connection owner");
    assert!(
        dropped.load(Ordering::SeqCst),
        "wait_closed includes the physical transport destructor"
    );
}

#[tokio::test]
async fn cancelling_the_shared_rpc_response_wait_after_request_fin_aborts_the_stream() {
    let (left, right) = tokio::io::duplex(4096);
    let (client, _incoming, _) = start_client(Box::new(left), Config::default());
    let (server, mut incoming, _) = start_server(Box::new(right), Config::default());
    let mut request = client.open_stream().await.unwrap();
    remote_exec_mux::write_frame(
        &mut request,
        remote_exec_mux::RpcOperation::FileEdit.request_kind(),
        &[],
    )
    .await
    .unwrap();
    request.shutdown().await.unwrap();
    let mut peer = incoming.recv().await.unwrap();
    remote_exec_mux::read_request(&mut peer).await.unwrap();
    let mut fin = [0; 1];
    assert_eq!(peer.read(&mut fin).await.unwrap(), 0);
    let waiting = tokio::spawn(async move {
        remote_exec_mux::read_response::<remote_exec_proto::generated::messages::rpc::FileEdit>(
            &mut request,
        )
        .await
    });
    client.ping(Duration::from_secs(2)).await.unwrap();
    waiting.abort();
    assert!(waiting.await.unwrap_err().is_cancelled());
    tokio::time::timeout(
        Duration::from_secs(2),
        std::future::poll_fn(|cx| peer.get_ref().get_ref().poll_closed(cx)),
    )
    .await
    .unwrap();
    assert!(peer.write_all(b"late response").await.is_err());
    client.ping(Duration::from_secs(2)).await.unwrap();
    client.close();
    server.close();
}

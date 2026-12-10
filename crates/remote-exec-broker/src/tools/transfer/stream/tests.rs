use super::*;
use remote_exec_mux::{write_error, write_message};
use remote_exec_proto::generated::messages::message as msg;
use std::pin::Pin;

use remote_exec_mux::{FrameError, Framed, read_frame, write_frame};
use remote_exec_proto::wire_contract::{Roots, TransferWarning};
use tokio::io::DuplexStream;

type TestStream = Framed<DuplexStream>;

async fn write_transfer_failure(
    stream: &mut TestStream,
    failure: &remote_exec_proto::transfer::TransferFailure,
) -> Result<(), FrameError> {
    write_message::<msg::Error>(stream, &failure.clone().into_error_reply()).await
}

#[test]
fn endpoint_error_projection_keeps_full_cause_and_remote_partial_fields() {
    let native = anyhow::Error::new(std::io::Error::from_raw_os_error(13))
        .context("opening transfer endpoint");
    let projected = client_error(DaemonClientError::Transport(native), "source", "setup");
    assert_eq!(
        projected.code.as_str(),
        RpcErrorCode::DaemonUnavailable.wire_value()
    );
    assert!(projected.message.is_empty());
    assert_eq!(
        projected
            .details
            .get("side")
            .and_then(|value| value.as_str()),
        Some("source")
    );
    assert_eq!(
        projected
            .details
            .get("phase")
            .and_then(|value| value.as_str()),
        Some("setup")
    );
    assert_eq!(
        projected.system.as_ref().and_then(|system| system.os_code),
        Some(13)
    );
    let original = unknown_unavailable();
    assert_eq!(
        client_error(
            DaemonClientError::Rpc {
                error: original.clone()
            },
            "destination",
            "setup",
        ),
        original
    );
}

#[test]
fn frame_failures_keep_transfer_side_phase_reason_and_native_io() {
    let error = frame_error(
        "destination",
        "write",
        FrameError::Io(std::io::Error::from_raw_os_error(32)),
    );
    assert_eq!(
        error.code.as_str(),
        RpcErrorCode::DaemonUnavailable.wire_value()
    );
    assert_eq!(error.message, "");
    assert_eq!(
        error.details.get("side").and_then(|value| value.as_str()),
        Some("destination")
    );
    assert_eq!(
        error.details.get("phase").and_then(|value| value.as_str()),
        Some("write")
    );
    assert_eq!(
        error.details.get("reason").and_then(|value| value.as_str()),
        Some("io")
    );
    assert_eq!(
        error.system.as_ref().and_then(|system| system.os_code),
        Some(32)
    );
}

#[test]
fn transfer_rendering_uses_the_stable_code_and_phase_facts() {
    let error = transfer_failure(RpcErrorCode::RequestTimeout, "source", "setup", "timeout");
    let rendered = crate::error_context::render(error);
    assert_eq!(
        rendered.message,
        "The transfer timed out. Transfer side `source`. Transfer phase `setup`."
    );
    assert_eq!(rendered.code.as_str(), "request_timeout");

    let cancelled = crate::error_context::render(super::cancelled());
    assert_eq!(
        cancelled.message,
        "The transfer was cancelled. Transfer side `broker`. Transfer phase `relay`."
    );

    let invalid =
        crate::error_context::render(frame_error("source", "read", FrameError::InvalidVarint));
    assert_eq!(
        invalid.message,
        "The transfer stream was invalid. Transfer side `source`. Transfer phase `read`."
    );
}

fn pair(capacity: usize) -> (TestStream, TestStream) {
    let (left, right) = tokio::io::duplex(capacity);
    (Framed::new(left), Framed::new(right))
}

struct ShutdownErrorIo {
    io: DuplexStream,
    shutdowns: Arc<std::sync::atomic::AtomicUsize>,
}

impl tokio::io::AsyncRead for ShutdownErrorIo {
    fn poll_read(
        mut self: Pin<&mut Self>,
        cx: &mut std::task::Context<'_>,
        buf: &mut tokio::io::ReadBuf<'_>,
    ) -> Poll<std::io::Result<()>> {
        Pin::new(&mut self.io).poll_read(cx, buf)
    }
}

impl tokio::io::AsyncWrite for ShutdownErrorIo {
    fn poll_write(
        mut self: Pin<&mut Self>,
        cx: &mut std::task::Context<'_>,
        bytes: &[u8],
    ) -> Poll<std::io::Result<usize>> {
        Pin::new(&mut self.io).poll_write(cx, bytes)
    }

    fn poll_flush(
        mut self: Pin<&mut Self>,
        cx: &mut std::task::Context<'_>,
    ) -> Poll<std::io::Result<()>> {
        Pin::new(&mut self.io).poll_flush(cx)
    }

    fn poll_shutdown(
        self: Pin<&mut Self>,
        _: &mut std::task::Context<'_>,
    ) -> Poll<std::io::Result<()>> {
        self.shutdowns
            .fetch_add(1, std::sync::atomic::Ordering::SeqCst);
        Poll::Ready(Err(std::io::Error::new(
            std::io::ErrorKind::BrokenPipe,
            "injected FIN failure",
        )))
    }
}

fn pair_with_shutdown_failure() -> (
    Framed<ShutdownErrorIo>,
    TestStream,
    Arc<std::sync::atomic::AtomicUsize>,
) {
    let (left, right) = tokio::io::duplex(64);
    let shutdowns = Arc::new(std::sync::atomic::AtomicUsize::new(0));
    (
        Framed::new(ShutdownErrorIo {
            io: left,
            shutdowns: shutdowns.clone(),
        }),
        Framed::new(right),
        shutdowns,
    )
}

fn accept() -> TransferAccept {
    TransferAccept {
        destination_mode: TransferMode::Exact,
        resolved_destination: "/destination".into(),
        root_plan: vec!["destination".into()],
        compression: TransferCompression::None,
    }
}

fn complete() -> TransferComplete {
    TransferComplete {
        entries: 1,
        files: 1,
        directories: 0,
        bytes: 3,
        destination_state: DestinationState::Created,
        committed_roots: vec!["/destination".into()],
        warnings: vec![],
    }
}

async fn result<T>(task: tokio::task::JoinHandle<T>) -> T {
    tokio::time::timeout(Duration::from_secs(2), task)
        .await
        .expect("coordinator made progress")
        .unwrap()
}

fn unknown_unavailable() -> DomainError {
    let mut error = DomainError::new(RpcErrorCode::DaemonUnavailable, "endpoint backend paused");
    error.code = remote_exec_proto::error::DomainCode::raw("backend_paused");
    error = error.with_extension(
        "operator_detail",
        remote_exec_proto::id_tlv::extensions::ExtensionValue::uint(17),
    );
    error
}

fn wire_result(error: DomainError) -> DomainError {
    DomainError::from_wire(&remote_exec_mux::domain_to_wire(&error))
}

#[tokio::test]
async fn destination_failure_is_read_while_source_accept_is_blocked() {
    for cause in [
        DomainError::new(RpcErrorCode::TransferLimitExceeded, "destination limit").with_extension(
            "operator_detail",
            remote_exec_proto::id_tlv::extensions::ExtensionValue::uint(17),
        ),
        unknown_unavailable(),
    ] {
        let (source, _unread_source) = pair(1);
        let (destination, mut peer) = pair(64);
        let task = tokio::spawn(async move {
            relay(
                source,
                destination,
                &accept(),
                CancellationToken::new(),
                Duration::from_secs(1),
            )
            .await
        });
        let expected = remote_exec_proto::transfer::TransferFailure::with_snapshot(
            wire_result(cause),
            TransferComplete {
                destination_state: DestinationState::Unchanged,
                bytes: 0,
                files: 0,
                entries: 0,
                committed_roots: vec![],
                ..complete()
            },
        );
        write_transfer_failure(&mut peer, &expected).await.unwrap();
        assert_eq!(result(task).await.unwrap_err(), expected);
    }
}

#[tokio::test]
async fn destination_failure_is_read_during_outbound_data_backpressure() {
    let (source, mut source_peer) = pair(64);
    let (destination, mut destination_peer) = pair(1);
    let task = tokio::spawn(async move {
        relay(
            source,
            destination,
            &accept(),
            CancellationToken::new(),
            Duration::from_secs(1),
        )
        .await
    });
    assert_eq!(
        read_frame(&mut source_peer).await.unwrap().0,
        MessageKind::TransferAccept
    );
    // The source frame must be fully received before forwarding starts. Its
    // outbound copy then blocks because the destination does not read data.
    write_frame(&mut source_peer, MessageKind::RawData, &[b'x'; 64 * 1024])
        .await
        .unwrap();
    let expected = remote_exec_proto::transfer::TransferFailure::unconfirmed(
        wire_result(DomainError::new(
            RpcErrorCode::SandboxDenied,
            "destination denied",
        )),
        None,
    );
    write_transfer_failure(&mut destination_peer, &expected)
        .await
        .unwrap();
    assert_eq!(result(task).await.unwrap_err(), expected);
}

#[tokio::test]
async fn source_error_receives_one_authoritative_destination_partial() {
    let (source, mut source_peer) = pair(64);
    let (destination, mut destination_peer) = pair(64);
    let task = tokio::spawn(async move {
        relay(
            source,
            destination,
            &accept(),
            CancellationToken::new(),
            Duration::from_secs(1),
        )
        .await
    });
    read_frame(&mut source_peer).await.unwrap();
    let cause = DomainError::new(RpcErrorCode::TransferSourceMissing, "source disappeared")
        .with_extension(
            "source_detail",
            remote_exec_proto::id_tlv::extensions::ExtensionValue::string("keep"),
        );
    remote_exec_mux::write_error(&mut source_peer, &cause)
        .await
        .unwrap();
    let (kind, body) = read_frame(&mut destination_peer).await.unwrap();
    assert_eq!(kind, MessageKind::Error);
    let TransferReply::Error(echoed) = TransferReply::decode(&body, 0).unwrap() else {
        panic!("the source must send only the cause of the abort");
    };
    assert_eq!(echoed, cause);
    let partial = TransferComplete {
        destination_state: DestinationState::Partial,
        committed_roots: vec![],
        ..complete()
    };
    let expected = remote_exec_proto::transfer::TransferFailure::with_snapshot(cause, partial);
    write_transfer_failure(&mut destination_peer, &expected)
        .await
        .unwrap();
    assert_eq!(result(task).await.unwrap_err(), expected);
}

#[tokio::test]
async fn lost_source_and_silent_abort_return_retryable_unconfirmed_outcome() {
    let (source, mut source_peer) = pair(64);
    let (destination, mut destination_peer) = pair(64);
    let task = tokio::spawn(async move {
        relay(
            source,
            destination,
            &accept(),
            CancellationToken::new(),
            Duration::from_millis(20),
        )
        .await
    });
    read_frame(&mut source_peer).await.unwrap();
    drop(source_peer);
    assert_eq!(
        read_frame(&mut destination_peer).await.unwrap().0,
        MessageKind::Error
    );
    let error = result(task).await.unwrap_err();
    assert_eq!(error.cause.code.as_str(), "unavailable");
    assert!(error.cause.retryable);
    assert!(matches!(
        error.destination,
        remote_exec_proto::wire_contract::TransferOutcome::Unconfirmed(_)
    ));
    assert!(error.cause.details.get("bytes_copied").is_none());
    assert!(error.cause.details.get("partial").is_none());
}

#[tokio::test]
async fn caller_cancellation_resets_both_streams_despite_outbound_backpressure() {
    let (source, mut source_peer) = pair(64);
    let (destination, mut destination_peer) = pair(1);
    let cancel = CancellationToken::new();
    let owner_cancel = cancel.clone();
    let task = tokio::spawn(async move {
        relay(
            source,
            destination,
            &accept(),
            owner_cancel,
            Duration::from_secs(60),
        )
        .await
    });
    read_frame(&mut source_peer).await.unwrap();
    write_frame(&mut source_peer, MessageKind::RawData, &[b'x'; 64 * 1024])
        .await
        .unwrap();
    tokio::task::yield_now().await;
    cancel.cancel();
    let error = result(task).await.unwrap_err();
    assert!(matches!(
        error.destination,
        remote_exec_proto::wire_contract::TransferOutcome::Unconfirmed(_)
    ));
    assert!(read_frame(&mut source_peer).await.is_err());
    assert!(read_frame(&mut destination_peer).await.is_err());
}

#[tokio::test]
async fn caller_cancellation_resets_destination_while_finish_is_running() {
    let (source, mut source_peer) = pair(64);
    let (destination, mut destination_peer) = pair(64);
    let cancel = CancellationToken::new();
    let owner_cancel = cancel.clone();
    let task = tokio::spawn(async move {
        relay(
            source,
            destination,
            &accept(),
            owner_cancel,
            Duration::from_secs(60),
        )
        .await
    });
    read_frame(&mut source_peer).await.unwrap();
    write_message::<msg::TransferComplete>(&mut source_peer, &complete())
        .await
        .unwrap();
    assert_eq!(
        read_frame(&mut destination_peer).await.unwrap().0,
        MessageKind::TransferComplete
    );
    cancel.cancel();
    assert!(matches!(
        result(task).await.unwrap_err().destination,
        remote_exec_proto::wire_contract::TransferOutcome::Unconfirmed(_)
    ));
    assert!(read_frame(&mut destination_peer).await.is_err());
}

#[tokio::test]
async fn normal_finish_is_not_limited_by_abort_timeout_and_preserves_both_warnings() {
    for destination_minor in [0, 1] {
        let (source, mut source_peer) = pair(64);
        let (destination, destination_peer) = pair(64);
        let destination = destination.with_protocol_minor(destination_minor);
        let mut destination_peer = destination_peer.with_protocol_minor(destination_minor);
        let task = tokio::spawn(async move {
            relay(
                source,
                destination,
                &accept(),
                CancellationToken::new(),
                Duration::from_millis(5),
            )
            .await
        });
        read_frame(&mut source_peer).await.unwrap();
        let mut source_complete = complete();
        source_complete.warnings.push(TransferWarning {
            code: "source_warning".into(),
            message: "source warning".into(),
        });
        write_message::<msg::TransferComplete>(&mut source_peer, &source_complete)
            .await
            .unwrap();
        assert_eq!(
            read_frame(&mut destination_peer).await.unwrap().0,
            MessageKind::TransferComplete
        );
        tokio::time::sleep(Duration::from_millis(30)).await;
        assert!(!task.is_finished());
        let mut destination_complete = complete();
        destination_complete.warnings.push(TransferWarning {
            code: "destination_warning".into(),
            message: "destination warning".into(),
        });
        write_message::<msg::TransferComplete>(&mut destination_peer, &destination_complete)
            .await
            .unwrap();
        let complete = result(task).await.unwrap();
        assert_eq!(complete.warnings.len(), 2);
        assert_eq!(complete.committed_roots, ["/destination"]);
    }
}

#[tokio::test]
async fn destination_fin_failure_preserves_its_authoritative_completion() {
    let (source, mut source_peer) = pair(64);
    let (destination, mut destination_peer, shutdowns) = pair_with_shutdown_failure();
    let task = tokio::spawn(async move {
        relay(
            source,
            destination,
            &accept(),
            CancellationToken::new(),
            Duration::from_secs(1),
        )
        .await
    });
    read_frame(&mut source_peer).await.unwrap();
    write_message::<msg::TransferComplete>(&mut source_peer, &complete())
        .await
        .unwrap();
    assert_eq!(
        read_frame(&mut destination_peer).await.unwrap().0,
        MessageKind::TransferComplete
    );
    let expected = complete();
    write_message::<msg::TransferComplete>(&mut destination_peer, &expected)
        .await
        .unwrap();
    assert_eq!(result(task).await.unwrap(), expected);
    assert_eq!(shutdowns.load(std::sync::atomic::Ordering::SeqCst), 1);
}

#[tokio::test]
async fn source_fin_failure_still_waits_for_authoritative_destination_success_or_partial() {
    for partial in [false, true] {
        let (source, mut source_peer, shutdowns) = pair_with_shutdown_failure();
        let (destination, mut destination_peer) = pair(64);
        let task = tokio::spawn(async move {
            relay(
                source,
                destination,
                &accept(),
                CancellationToken::new(),
                Duration::from_secs(1),
            )
            .await
        });
        read_frame(&mut source_peer).await.unwrap();
        write_message::<msg::TransferComplete>(&mut source_peer, &complete())
            .await
            .unwrap();
        assert_eq!(
            read_frame(&mut destination_peer).await.unwrap().0,
            MessageKind::TransferComplete
        );
        assert_eq!(shutdowns.load(std::sync::atomic::Ordering::SeqCst), 1);
        assert!(
            !task.is_finished(),
            "source FIN failure must not decide the destination outcome"
        );
        if partial {
            let expected = remote_exec_proto::transfer::TransferFailure::with_snapshot(
                wire_result(DomainError::new(
                    RpcErrorCode::FileWriteFailed,
                    "destination failed after one file",
                )),
                TransferComplete {
                    destination_state: DestinationState::Partial,
                    ..complete()
                },
            );
            write_transfer_failure(&mut destination_peer, &expected)
                .await
                .unwrap();
            assert_eq!(result(task).await.unwrap_err(), expected);
        } else {
            let expected = complete();
            write_message::<msg::TransferComplete>(&mut destination_peer, &expected)
                .await
                .unwrap();
            assert_eq!(result(task).await.unwrap(), expected);
        }
    }
}

#[tokio::test]
async fn source_completion_body_is_validated_before_forwarding() {
    let (source, mut source_peer) = pair(64);
    let (destination, mut destination_peer) = pair(64);
    let task = tokio::spawn(async move {
        relay(
            source,
            destination,
            &accept(),
            CancellationToken::new(),
            Duration::from_secs(1),
        )
        .await
    });
    read_frame(&mut source_peer).await.unwrap();
    write_frame(&mut source_peer, MessageKind::TransferComplete, b"{}")
        .await
        .unwrap();
    let (kind, body) = read_frame(&mut destination_peer).await.unwrap();
    assert_eq!(kind, MessageKind::Error);
    let error = TransferReply::decode(&body, 0).unwrap().into_cause();
    assert!(error.message.is_empty());
    assert_eq!(
        error.details.get("reason").and_then(|value| value.as_str()),
        Some("invalid_source_completion")
    );
    write_error(&mut destination_peer, &error).await.unwrap();
    assert_eq!(result(task).await.unwrap_err().cause, error);
}

#[tokio::test]
async fn malformed_source_entries_abort_the_relay_and_keep_the_destination_snapshot() {
    for kind in [
        MessageKind::RootStart,
        MessageKind::EntryStart,
        MessageKind::EntryEnd,
    ] {
        let (source, mut source_peer) = pair(64);
        let (destination, mut destination_peer) = pair(64);
        let task = tokio::spawn(async move {
            relay(
                source,
                destination,
                &accept(),
                CancellationToken::new(),
                Duration::from_secs(2),
            )
            .await
        });
        assert_eq!(
            read_frame(&mut source_peer).await.unwrap().0,
            MessageKind::TransferAccept
        );
        write_frame(&mut source_peer, kind, &[0xff]).await.unwrap();
        let (reply, body) =
            tokio::time::timeout(Duration::from_secs(2), read_frame(&mut destination_peer))
                .await
                .unwrap()
                .unwrap();
        assert_eq!(reply, MessageKind::Error, "{kind:?}");
        let cause = TransferReply::decode(&body, 0).unwrap().into_cause();
        assert_eq!(cause.code.as_str(), "bad_request");
        assert!(cause.message.is_empty());
        assert_eq!(
            cause.details.get("reason").and_then(|value| value.as_str()),
            Some("invalid_transfer_source_message")
        );
        assert_eq!(
            cause.details.get("frame").and_then(|value| value.as_str()),
            Some(kind.name())
        );
        let snapshot = TransferComplete {
            destination_state: DestinationState::Partial,
            ..complete()
        };
        let expected = remote_exec_proto::transfer::TransferFailure::with_snapshot(cause, snapshot);
        write_transfer_failure(&mut destination_peer, &expected)
            .await
            .unwrap();
        assert_eq!(result(task).await.unwrap_err(), expected);
    }
}

#[test]
fn same_minor_transcode_preserves_unknown_fields() {
    let root = remote_exec_proto::wire_contract::RootStart {
        root_index: 1,
        name: "root".into(),
    };
    let mut body = message_codec::encode::<msg::RootStart>(&root, 1)
        .unwrap()
        .into_parts()
        .1;
    body.extend_from_slice(&[3, 2, 0xaa, 0x55]);

    let (kind, forwarded) = transcode::<msg::RootStart>(body.clone(), 1, 1).unwrap();
    assert_eq!(kind, MessageKind::RootStart);
    assert_eq!(forwarded, body);

    let (_, downgraded) = transcode::<msg::RootStart>(body, 1, 0).unwrap();
    let canonical = message_codec::encode::<msg::RootStart>(&root, 0)
        .unwrap()
        .into_parts()
        .1;
    assert_eq!(downgraded, canonical);
}

#[tokio::test]
async fn setup_deadline_drops_only_that_stream_and_later_transfer_recovers() {
    let (link, _handle, mut inbound, _gate) = crate::daemon_link::health_tests::peer_link().await;
    let open = ExportOpen {
        transfer_id: "timeout".into(),
        sources: vec!["/source".into()],
        symlink_mode: remote_exec_proto::transfer::TransferSymlinkMode::Preserve,
        exclude: vec![],
        compression: TransferCompression::None,
    };
    let requester = link.clone();
    let first_open = open.clone();
    let first = tokio::spawn(async move {
        requester
            .open_transfer_export(&first_open, Instant::now() + Duration::from_millis(20))
            .await
    });
    let mut silent = inbound.recv().await.unwrap();
    assert_eq!(
        read_frame(&mut silent).await.unwrap().0,
        MessageKind::ExportOpen
    );
    assert!(matches!(
        result(first).await,
        Err(DaemonClientError::RequestTimeout(_))
    ));
    let requester = link.clone();
    let second = tokio::spawn(async move {
        requester
            .open_transfer_export(&open, Instant::now() + Duration::from_secs(1))
            .await
    });
    let mut next = inbound.recv().await.unwrap();
    assert_eq!(
        read_frame(&mut next).await.unwrap().0,
        MessageKind::ExportOpen
    );
    let roots = Roots {
        source_endpoint_id: "daemon/instance".into(),
        roots: vec![],
        compression: TransferCompression::None,
    };
    write_message::<msg::Roots>(&mut next, &roots)
        .await
        .unwrap();
    let (_stream, received) = result(second).await.unwrap();
    assert_eq!(received, roots);
    assert!(!link.is_closed());
}

#[tokio::test]
async fn import_setup_timeout_leaves_connection_usable() {
    let (link, _handle, mut inbound, _gate) = crate::daemon_link::health_tests::peer_link().await;
    let open = ImportOpen {
        transfer_id: "timeout".into(),
        destination: "/destination".into(),
        mode: TransferMode::Exact,
        overwrite: remote_exec_proto::transfer::TransferOverwrite::Merge,
        create_parent: false,
        roots: vec![Root {
            name: "source".into(),
            kind: RootKind::File,
            source_path: None,
        }],
        source_endpoint_id: "daemon/instance".into(),
        compression: TransferCompression::None,
        destination_symlink_mode: None,
    };
    let requester = link.clone();
    let first_open = open.clone();
    let task = tokio::spawn(async move {
        requester
            .open_transfer_import(&first_open, Instant::now() + Duration::from_millis(20))
            .await
    });
    let mut silent = inbound.recv().await.unwrap();
    assert_eq!(
        read_frame(&mut silent).await.unwrap().0,
        MessageKind::ImportOpen
    );
    assert!(matches!(
        result(task).await,
        Err(TransferImportError::Client(
            DaemonClientError::RequestTimeout(_)
        ))
    ));
    assert!(!link.is_closed());
    let requester = link.clone();
    let task = tokio::spawn(async move {
        requester
            .open_transfer_import(&open, Instant::now() + Duration::from_secs(1))
            .await
    });
    let mut next = inbound.recv().await.unwrap();
    assert_eq!(
        read_frame(&mut next).await.unwrap().0,
        MessageKind::ImportOpen
    );
    let expected = wire_result(unknown_unavailable());
    write_error(&mut next, &expected).await.unwrap();
    match result(task).await {
        Err(TransferImportError::Client(DaemonClientError::Rpc { error })) => {
            assert_eq!(error, expected);
        }
        Err(error) => panic!("expected the endpoint's structured setup error, got {error:?}"),
        Ok(_) => panic!("expected the endpoint's structured setup error"),
    }
}

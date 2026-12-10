use crate::support::rpc_codec::read_reply;
use remote_exec_mux::MuxState;
use remote_exec_proto::generated::contract::MessageKind;
use remote_exec_proto::rpc::{ExecControlResponse, ExecStartRequest, ExecWriteRequest};

mod support;

use support::spawn;
use support::test_helpers::DEFAULT_TEST_TARGET;

#[tokio::test]
async fn mux_welcome_metadata_and_exec_round_trip() {
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = support::mux_client::connect(fixture.addr, "broker-test").await;
    assert_eq!(
        mux.welcome.daemon_id,
        spawn::test_daemon_id(DEFAULT_TEST_TARGET)
    );
    assert_eq!(
        mux.welcome.protocol_minor,
        remote_exec_proto::generated::contract::MAX_PROTOCOL_MINOR
    );

    assert_eq!(mux.welcome.metadata.target, DEFAULT_TEST_TARGET);

    let mut stream = mux
        .write_request::<remote_exec_proto::generated::messages::message::ExecOpen>(
            &remote_exec_proto::wire_contract::ExecOpen::Start(ExecStartRequest {
                cmd: "printf mux-ok".to_string(),
                workdir: None,
                shell: None,
                tty: false,
                login: None,
            }),
        )
        .await;
    let response: ExecControlResponse =
        read_reply::<remote_exec_proto::generated::messages::message::ExecOpened>(&mut stream)
            .await
            .unwrap();
    assert!(!response.daemon_session_id.is_empty());
    support::exec::accept_start(&mut stream).await;
    let mut output = stream;
    let (text, exit) = support::exec::collect_to_exit(&mut output).await;
    assert_eq!(text, "mux-ok");
    assert_eq!(exit.code, 0);
}

#[tokio::test]
async fn mux_invalid_request_returns_structured_error() {
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = support::mux_client::connect(fixture.addr, "broker-test").await;

    let mut stream = mux.write_raw(MessageKind::ExecOpen, b"\x80").await;
    let error =
        read_reply::<remote_exec_proto::generated::messages::message::ExecOpened>(&mut stream)
            .await
            .expect_err("invalid request must fail");
    let message = error.to_string();
    assert!(message.contains("bad_request"), "{message}");
}

#[tokio::test]
async fn a_new_broker_connection_closes_the_previous_one() {
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let first = support::mux_client::connect(fixture.addr, "broker-test").await;
    let _second = support::mux_client::connect(fixture.addr, "broker-test").await;

    let first_state = first.client.state();
    let closed = tokio::time::timeout(std::time::Duration::from_secs(5), async {
        let mut state = first_state;
        loop {
            if matches!(&*state.borrow_and_update(), MuxState::Closed(_)) {
                break;
            }
            state.changed().await.unwrap();
        }
    })
    .await;
    assert!(
        closed.is_ok(),
        "the previous connection should be cancelled"
    );
}

#[tokio::test]
async fn two_brokers_can_use_one_daemon_without_cross_broker_access() {
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let broker_a = support::mux_client::connect(fixture.addr, "broker-a").await;
    let broker_b = support::mux_client::connect(fixture.addr, "broker-b").await;

    let mut stream = broker_a
        .write_request::<remote_exec_proto::generated::messages::message::ExecOpen>(
            &remote_exec_proto::wire_contract::ExecOpen::Start(ExecStartRequest {
                cmd: "sleep 30".to_string(),
                workdir: None,
                shell: None,
                tty: false,
                login: None,
            }),
        )
        .await;
    let started: ExecControlResponse =
        read_reply::<remote_exec_proto::generated::messages::message::ExecOpened>(&mut stream)
            .await
            .unwrap();
    support::exec::accept_start(&mut stream).await;
    let daemon_session_id = started.daemon_session_id.clone();

    let mut stream = broker_b
        .exec_write(&ExecWriteRequest {
            daemon_session_id: daemon_session_id.clone(),
            chars: String::new(),
            pty_size: None,
        })
        .await;
    let error = read_reply::<remote_exec_proto::generated::messages::message::ExecWriteResponse>(
        &mut stream,
    )
    .await
    .expect_err("broker B must not access broker A's session");
    assert!(error.to_string().contains("unauthorized"), "{error}");

    let mut stream = broker_a
        .exec_write(&ExecWriteRequest {
            daemon_session_id,
            chars: String::new(),
            pty_size: None,
        })
        .await;
    read_reply::<remote_exec_proto::generated::messages::message::ExecWriteResponse>(&mut stream)
        .await
        .expect("broker A should still access its own session");
}

async fn start_sleeping_session(mux: &support::mux_client::TestMux) -> ExecControlResponse {
    let mut stream = mux
        .write_request::<remote_exec_proto::generated::messages::message::ExecOpen>(
            &remote_exec_proto::wire_contract::ExecOpen::Start(ExecStartRequest {
                cmd: "sleep 30".to_string(),
                workdir: None,
                shell: None,
                tty: false,
                login: None,
            }),
        )
        .await;
    let response =
        read_reply::<remote_exec_proto::generated::messages::message::ExecOpened>(&mut stream)
            .await
            .unwrap();
    support::exec::accept_start(&mut stream).await;
    response
}

fn remote_error(error: remote_exec_mux::RpcError) -> remote_exec_proto::error::Error {
    match error {
        remote_exec_mux::RpcError::Remote(error) => error,
        other => panic!("expected remote error, got {other}"),
    }
}

#[tokio::test]
async fn global_session_cap_evicts_same_broker_session() {
    let fixture = spawn::spawn_daemon_with_extra_config(
        DEFAULT_TEST_TARGET,
        "max_open_sessions = 1\nmax_sessions_per_broker = 8\n",
    )
    .await;
    let mux = support::mux_client::connect(fixture.addr, "broker-a").await;
    let first = start_sleeping_session(&mux).await;
    let first_session_id = first.daemon_session_id.clone();

    let second = start_sleeping_session(&mux).await;
    assert!(!second.daemon_session_id.is_empty());

    let mut stream = mux
        .exec_write(&ExecWriteRequest {
            daemon_session_id: first_session_id,
            chars: String::new(),
            pty_size: None,
        })
        .await;
    let error = remote_error(
        read_reply::<remote_exec_proto::generated::messages::message::ExecWriteResponse>(
            &mut stream,
        )
        .await
        .expect_err("the previous same-broker session should have been retired"),
    );
    assert_eq!(error.code.as_str(), "unknown_session");
}

#[tokio::test]
async fn broker_session_quota_evicts_same_broker_session() {
    let fixture = spawn::spawn_daemon_with_extra_config(
        DEFAULT_TEST_TARGET,
        "max_open_sessions = 8\nmax_sessions_per_broker = 1\n",
    )
    .await;
    let mux = support::mux_client::connect(fixture.addr, "broker-a").await;
    let first = start_sleeping_session(&mux).await;
    let first_session_id = first.daemon_session_id.clone();

    let second = start_sleeping_session(&mux).await;
    assert!(!second.daemon_session_id.is_empty());

    let mut stream = mux
        .exec_write(&ExecWriteRequest {
            daemon_session_id: first_session_id,
            chars: String::new(),
            pty_size: None,
        })
        .await;
    let error = remote_error(
        read_reply::<remote_exec_proto::generated::messages::message::ExecWriteResponse>(
            &mut stream,
        )
        .await
        .expect_err("the previous same-broker session should have been retired"),
    );
    assert_eq!(error.code.as_str(), "unknown_session");
}

#[tokio::test]
async fn exec_attach_rejects_an_unknown_owner_handle() {
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = support::mux_client::connect(fixture.addr, "broker-a").await;
    let mut stream = mux
        .write_raw(
            MessageKind::ExecOpen,
            &remote_exec_proto::id_tlv::value::encode(
                &remote_exec_proto::wire_contract::ExecOpen::Resume(
                    remote_exec_proto::wire_contract::ExecResume {
                        daemon_session_id: "daemon-session-missing".into(),
                        from_offset: 0,
                    },
                ),
                0,
            )
            .unwrap(),
        )
        .await;
    let error = match remote_exec_mux::read_frame(&mut stream).await {
        Ok((MessageKind::Error, body)) => {
            let wire: remote_exec_proto::wire_contract::ErrorReply =
                remote_exec_test_support::wire::decode(&body, stream.protocol_minor()).unwrap();
            remote_exec_proto::error::Error::from_wire(&wire)
        }
        other => panic!("expected unknown_session error, got {other:?}"),
    };
    assert_eq!(error.code.as_str(), "unknown_session");
}

#[tokio::test]
async fn partial_management_frame_does_not_block_native_ping_or_other_streams() {
    use remote_exec_proto::wire_contract::ForwardRemove;
    use tokio::io::AsyncWriteExt;
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = support::mux_client::connect(fixture.addr, "broker-fragments").await;
    let frame = support::mux_client::frame_bytes::<
        remote_exec_proto::generated::messages::message::ForwardRemove,
    >(
        &ForwardRemove {
            forward_id: "missing".into(),
        },
        remote_exec_proto::generated::contract::MAX_PROTOCOL_MINOR,
    );
    for cut in 1..frame.len() {
        let mut stream = mux.client.open_stream().await.unwrap();
        stream.write_all(&frame[..cut]).await.unwrap();
        mux.client
            .ping(std::time::Duration::from_secs(1))
            .await
            .unwrap();
        mux.assert_alive().await;
        support::mux_client::write_fragmented_bytes(&mut stream, &frame[cut..]).await;
        assert_eq!(
            remote_exec_mux::read_frame(&mut stream).await.unwrap().0,
            MessageKind::ForwardRemoveAck
        );
    }
}

#[tokio::test]
async fn streamed_write_start_and_data_resume_at_every_byte_boundary_until_fin() {
    use remote_exec_proto::rpc::FileWriteResponse;
    use remote_exec_proto::wire_contract::FileWriteStart;
    use tokio::io::AsyncWriteExt;
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = support::mux_client::connect(fixture.addr, "broker-fragments").await;
    let path = fixture.workdir.join("fragmented.txt");
    let contents = "a🙂\nb\n";
    let start = support::mux_client::frame_bytes::<
        remote_exec_proto::generated::messages::message::FileWriteStart,
    >(
        &FileWriteStart {
            path: path.display().to_string(),
            content_bytes: contents.len() as u64,

            encoding: None,
        },
        remote_exec_proto::generated::contract::MAX_PROTOCOL_MINOR,
    );
    let data = remote_exec_proto::envelope::encode_frame(MessageKind::RawData, contents.as_bytes())
        .unwrap();
    for (phase, frame) in [start.as_slice(), data.as_slice()].into_iter().enumerate() {
        for cut in 1..frame.len() {
            let _ = std::fs::remove_file(&path);
            let mut stream = mux.client.open_stream().await.unwrap();
            if phase > 0 {
                stream.write_all(&start).await.unwrap();
            }
            stream.write_all(&frame[..cut]).await.unwrap();
            mux.assert_alive().await;
            if phase == 0 {
                assert!(!path.exists(), "partial Start must not open its file");
            }
            // Cancel an in-progress response wait. No successful completion is
            // allowed before FIN, and its framing state remains resumable.
            assert!(
                tokio::time::timeout(
                    std::time::Duration::from_millis(2),
                    remote_exec_mux::read_frame(&mut stream)
                )
                .await
                .is_err()
            );
            stream.write_all(&frame[cut..]).await.unwrap();
            if phase == 0 {
                stream.write_all(&data).await.unwrap();
            }
            assert!(
                tokio::time::timeout(
                    std::time::Duration::from_millis(2),
                    remote_exec_mux::read_frame(&mut stream),
                )
                .await
                .is_err(),
                "all data without FIN must not publish success"
            );
            stream.shutdown().await.unwrap();
            let response: FileWriteResponse = read_reply::<
                remote_exec_proto::generated::messages::message::FileWriteResponse,
            >(&mut stream)
            .await
            .unwrap();
            assert!(response.created);
            assert_eq!(response.line_count, 2);
            assert_eq!(std::fs::read_to_string(&path).unwrap(), contents);
        }
    }
}

#[tokio::test]
async fn streamed_write_reset_or_short_fin_never_publishes_success_and_recovers() {
    use remote_exec_proto::rpc::{FileWriteRequest, FileWriteResponse};
    use remote_exec_proto::wire_contract::FileWriteStart;
    use tokio::io::AsyncWriteExt;
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = support::mux_client::connect(fixture.addr, "broker-cancelled-writes").await;
    for cancelled in [false, true] {
        let path = fixture.workdir.join(if cancelled {
            "cancelled.txt"
        } else {
            "truncated.txt"
        });
        let mut stream = mux
            .write_request::<remote_exec_proto::generated::messages::message::FileWriteStart>(
                &FileWriteStart {
                    path: path.display().to_string(),
                    content_bytes: 8,

                    encoding: None,
                },
            )
            .await;
        remote_exec_mux::write_frame(&mut stream, MessageKind::RawData, b"part")
            .await
            .unwrap();
        if cancelled {
            stream.abort_handle().abort();
        } else {
            stream.shutdown().await.unwrap();
        }
        assert!(
            tokio::time::timeout(
                std::time::Duration::from_secs(3),
                read_reply::<remote_exec_proto::generated::messages::message::FileWriteResponse>(
                    &mut stream
                )
            )
            .await
            .unwrap()
            .is_err()
        );
        drop(stream);
        mux.assert_alive().await;
        let request = FileWriteRequest {
            path: path.display().to_string(),
            content: "recovered\n".into(),

            encoding: None,
        };
        let mut recovered = mux.file_write(&request).await;
        let response: FileWriteResponse = read_reply::<
            remote_exec_proto::generated::messages::message::FileWriteResponse,
        >(&mut recovered)
        .await
        .unwrap();
        assert_eq!(response.line_count, 1);
        assert_eq!(std::fs::read_to_string(&path).unwrap(), request.content);
    }
}

#[tokio::test]
async fn rejected_write_frames_leave_only_the_accepted_prefix_and_allow_a_retry() {
    use std::time::Duration;

    use remote_exec_mux::{RpcError, write_frame};
    use remote_exec_proto::rpc::{FileWriteRequest, FileWriteResponse};
    use remote_exec_proto::wire_contract::FileWriteStart;
    use tokio::io::AsyncWriteExt;

    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = fixture.connect_mux().await;
    let path = "prefix.txt";
    let mut truncated =
        remote_exec_proto::envelope::encode_frame(MessageKind::RawData, b"tail").unwrap();
    truncated.pop();
    for (frame, code, detail, value) in [
        (
            remote_exec_proto::envelope::encode_frame(MessageKind::EntryEnd, &[]).unwrap(),
            "bad_request",
            "reason",
            "unexpected_file_frame",
        ),
        (
            remote_exec_proto::envelope::encode_frame(MessageKind::RawData, b"too much").unwrap(),
            "bad_request",
            "reason",
            "file_frame_limit",
        ),
        (
            remote_exec_proto::envelope::encode_frame(MessageKind::RawData, b"tail!").unwrap(),
            "bad_request",
            "reason",
            "file_write_length",
        ),
        (
            remote_exec_proto::envelope::encode_frame(MessageKind::RawData, b"\xff").unwrap(),
            "file_write_failed",
            "phase",
            "encode",
        ),
        (truncated, "file_write_failed", "phase", "receive"),
    ] {
        let mut stream = mux
            .write_request::<remote_exec_proto::generated::messages::message::FileWriteStart>(
                &FileWriteStart {
                    path: path.into(),
                    content_bytes: 6,

                    encoding: None,
                },
            )
            .await;
        write_frame(&mut stream, MessageKind::RawData, b"ab")
            .await
            .unwrap();
        stream.write_all(&frame).await.unwrap();
        stream.shutdown().await.unwrap();
        let result = tokio::time::timeout(
            Duration::from_secs(3),
            read_reply::<remote_exec_proto::generated::messages::message::FileWriteResponse>(
                &mut stream,
            ),
        )
        .await
        .expect("rejected file write must finish");
        let Err(RpcError::Remote(error)) = result else {
            panic!("expected a typed file write rejection: {result:?}");
        };
        assert_eq!(error.code.as_str(), code);
        assert_eq!(error.operation.as_deref(), Some("file_write"));
        assert_eq!(error.details.to_mcp_json()[detail], value);
        assert_eq!(std::fs::read(fixture.workdir.join(path)).unwrap(), b"ab");

        let mut retry = mux
            .file_write(&FileWriteRequest {
                path: path.into(),
                content: "recovered\n".into(),

                encoding: None,
            })
            .await;
        let recovered: FileWriteResponse = tokio::time::timeout(
            Duration::from_secs(3),
            read_reply::<remote_exec_proto::generated::messages::message::FileWriteResponse>(
                &mut retry,
            ),
        )
        .await
        .expect("a subsequent write must complete on the same connection")
        .unwrap();
        assert!(!recovered.created);
        assert_eq!(recovered.line_count, 1);
        assert_eq!(
            std::fs::read(fixture.workdir.join(path)).unwrap(),
            b"recovered\n"
        );
    }
}

#[tokio::test]
async fn streamed_write_retains_unicode_decoder_state_between_data_messages() {
    use remote_exec_proto::rpc::FileWriteResponse;
    use remote_exec_proto::wire_contract::FileWriteStart;
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = support::mux_client::connect(fixture.addr, "broker-split-unicode").await;
    let mut stream = mux
        .write_request::<remote_exec_proto::generated::messages::message::FileWriteStart>(
            &FileWriteStart {
                path: "split.txt".into(),
                content_bytes: 8,

                encoding: None,
            },
        )
        .await;
    for bytes in [b"a\xf0\x9f".as_slice(), b"\x99\x82\nb\n"] {
        remote_exec_mux::write_frame(&mut stream, MessageKind::RawData, bytes)
            .await
            .unwrap();
    }
    tokio::io::AsyncWriteExt::shutdown(&mut stream)
        .await
        .unwrap();
    let response: FileWriteResponse = read_reply::<
        remote_exec_proto::generated::messages::message::FileWriteResponse,
    >(&mut stream)
    .await
    .unwrap();
    assert_eq!(response.line_count, 2);
    assert_eq!(
        std::fs::read_to_string(fixture.workdir.join("split.txt")).unwrap(),
        "a🙂\nb\n"
    );
}

#[tokio::test]
async fn complete_rpc_request_with_fin_still_executes_and_returns_its_response() {
    use remote_exec_proto::rpc::{FileWriteRequest, FileWriteResponse};
    use tokio::io::AsyncWriteExt;
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = support::mux_client::connect(fixture.addr, "broker-half-close").await;
    let path = fixture.workdir.join("half-closed-write.txt");
    let request = FileWriteRequest {
        path: path.display().to_string(),
        content: "a complete request survives request-side FIN".into(),

        encoding: None,
    };
    let mut stream = mux.file_write(&request).await;
    stream.shutdown().await.unwrap();
    let response: FileWriteResponse = tokio::time::timeout(
        std::time::Duration::from_secs(5),
        read_reply::<remote_exec_proto::generated::messages::message::FileWriteResponse>(
            &mut stream,
        ),
    )
    .await
    .expect("half-closing the request must not prevent a response")
    .unwrap();
    assert!(response.created);
    assert_eq!(std::fs::read_to_string(path).unwrap(), request.content);
    mux.assert_alive().await;
}

#[tokio::test]
async fn one_large_raw_frame_streams_to_disk_without_waiting_for_its_whole_body() {
    use remote_exec_proto::{rpc::FileWriteResponse, wire_contract::FileWriteStart};
    use tokio::io::AsyncWriteExt;
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = support::mux_client::connect(fixture.addr, "broker-large-write-frame").await;
    let bytes = vec![b'x'; 4 * 1024 * 1024];
    let mut stream = mux
        .write_request::<remote_exec_proto::generated::messages::message::FileWriteStart>(
            &FileWriteStart {
                path: "large-frame.txt".into(),
                content_bytes: bytes.len() as u64,

                encoding: None,
            },
        )
        .await;
    tokio::time::timeout(std::time::Duration::from_secs(10), async {
        remote_exec_mux::write_frame(&mut stream, MessageKind::RawData, &bytes)
            .await
            .unwrap();
        stream.shutdown().await.unwrap();
        let response: FileWriteResponse = read_reply::<
            remote_exec_proto::generated::messages::message::FileWriteResponse,
        >(&mut stream)
        .await
        .unwrap();
        assert_eq!(response.line_count, 1);
    })
    .await
    .expect("a valid large RawData frame must not deadlock the yamux window");
    assert!(std::fs::read(fixture.workdir.join("large-frame.txt")).unwrap() == bytes);
}

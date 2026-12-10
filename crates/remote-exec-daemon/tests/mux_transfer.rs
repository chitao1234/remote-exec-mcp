use remote_exec_mux::write_message;
use remote_exec_proto::generated::messages::message as msg;
use remote_exec_test_support::wire;
use std::path::Path;

use remote_exec_mux::{read_frame, write_frame};
use remote_exec_proto::generated::contract::MessageKind;
use remote_exec_proto::transfer::{TransferCompression, TransferOverwrite, TransferSymlinkMode};
use remote_exec_proto::wire_contract::{
    DestinationState, ExportOpen, ImportOpen, Roots, TransferAccept, TransferComplete,
    TransferMode, TransferOutcome,
};

mod support;

use support::spawn;
use support::test_helpers::DEFAULT_TEST_TARGET;

fn destination_snapshot(error: &remote_exec_proto::wire_contract::ErrorReply) -> TransferComplete {
    let remote_exec_proto::transfer::TransferReply::Failure(failure) =
        remote_exec_proto::transfer::TransferReply::from_error_reply(error.clone())
    else {
        panic!("transfer failure frame must include a destination result");
    };
    match failure.destination {
        TransferOutcome::Snapshot(snapshot) => snapshot,
        TransferOutcome::Unconfirmed(_) => panic!("destination should have confirmed its result"),
    }
}

async fn open_export(
    mux: &support::mux_client::TestMux,
    sources: Vec<String>,
    compression: TransferCompression,
) -> (remote_exec_mux::MuxStream, Roots) {
    let mut export = mux.open_stream().await.unwrap();
    write_message::<msg::ExportOpen>(
        &mut export,
        &ExportOpen {
            transfer_id: "mux-transfer".to_string(),
            sources,
            symlink_mode: TransferSymlinkMode::Preserve,
            exclude: Vec::new(),
            compression,
        },
    )
    .await
    .unwrap();
    let (kind, body) = read_frame(&mut export).await.unwrap();
    assert_eq!(kind, MessageKind::Roots);
    let roots = wire::decode(&body, export.protocol_minor()).unwrap();
    (export, roots)
}

async fn run_transfer(
    mux: &support::mux_client::TestMux,
    sources: Vec<String>,
    destination: &Path,
    mode: TransferMode,
    overwrite: TransferOverwrite,
    create_parent: bool,
    compression: TransferCompression,
) -> TransferComplete {
    let (mut export, roots) = open_export(mux, sources, compression).await;
    let mut import = mux.open_stream().await.unwrap();
    write_message::<msg::ImportOpen>(
        &mut import,
        &ImportOpen {
            transfer_id: "mux-transfer".to_string(),
            destination: destination.display().to_string(),
            mode,
            overwrite,
            create_parent,
            roots: roots.roots.clone(),
            source_endpoint_id: roots.source_endpoint_id.clone(),
            compression: roots.compression,
            destination_symlink_mode: Some(
                remote_exec_proto::transfer::TransferDestinationSymlinkMode::Follow,
            ),
        },
    )
    .await
    .unwrap();
    let (kind, body) = read_frame(&mut import).await.unwrap();
    assert_eq!(kind, MessageKind::TransferAccept);
    let accept: TransferAccept = wire::decode(&body, import.protocol_minor()).unwrap();
    write_message::<msg::TransferAccept>(&mut export, &accept)
        .await
        .unwrap();

    loop {
        let (kind, body) = read_frame(&mut export).await.unwrap();
        match kind {
            MessageKind::TransferComplete => {
                let marker = TransferComplete {
                    entries: 0,
                    files: 0,
                    directories: 0,
                    bytes: 0,
                    destination_state: remote_exec_proto::wire_contract::DestinationState::Merged,
                    committed_roots: Vec::new(),
                    warnings: Vec::new(),
                };
                write_message::<msg::TransferComplete>(&mut import, &marker)
                    .await
                    .unwrap();
                // FIN ends input after the complete marker; the destination
                // must still finish its work and return the summary.
                tokio::io::AsyncWriteExt::shutdown(&mut import)
                    .await
                    .unwrap();
                break;
            }
            MessageKind::Error => panic!("source reported transfer error"),
            other => {
                write_frame(&mut import, other, &body).await.unwrap();
            }
        }
    }

    let (kind, body) = read_frame(&mut import).await.unwrap();
    assert_eq!(kind, MessageKind::TransferComplete);
    wire::decode(&body, import.protocol_minor()).unwrap()
}

#[tokio::test]
async fn mux_transfer_merges_directory_into_exact_destination() {
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = support::mux_client::connect(fixture.addr, "broker-test").await;

    let root = fixture._tempdir.path();
    let source = root.join("source");
    let destination = root.join("dest");
    std::fs::create_dir_all(source.join("nested")).unwrap();
    std::fs::write(source.join("top.txt"), "top\n").unwrap();
    std::fs::write(source.join("nested/child.txt"), "child\n").unwrap();

    let complete = run_transfer(
        &mux,
        vec![source.display().to_string()],
        &destination,
        TransferMode::Exact,
        TransferOverwrite::Merge,
        false,
        TransferCompression::None,
    )
    .await;

    assert_eq!(
        std::fs::read_to_string(destination.join("top.txt")).unwrap(),
        "top\n"
    );
    assert_eq!(
        std::fs::read_to_string(destination.join("nested/child.txt")).unwrap(),
        "child\n"
    );
    assert_eq!(complete.files, 2);
    assert_eq!(complete.directories, 2);
}

#[tokio::test]
async fn mux_transfer_replace_removes_destination_entries_absent_from_source() {
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = support::mux_client::connect(fixture.addr, "broker-test").await;

    let root = fixture._tempdir.path();
    let source = root.join("source");
    let destination = root.join("dest");
    std::fs::create_dir_all(&source).unwrap();
    std::fs::create_dir_all(destination.join("stale")).unwrap();
    std::fs::write(source.join("keep.txt"), "keep\n").unwrap();
    std::fs::write(destination.join("keep.txt"), "old\n").unwrap();
    std::fs::write(destination.join("stale/old.txt"), "old\n").unwrap();

    let complete = run_transfer(
        &mux,
        vec![source.display().to_string()],
        &destination,
        TransferMode::Exact,
        TransferOverwrite::Replace,
        false,
        TransferCompression::None,
    )
    .await;

    assert_eq!(
        std::fs::read_to_string(destination.join("keep.txt")).unwrap(),
        "keep\n"
    );
    assert!(!destination.join("stale").exists());
    assert_eq!(
        complete.destination_state,
        remote_exec_proto::wire_contract::DestinationState::Replaced
    );
}

#[tokio::test]
async fn mux_transfer_into_directory_places_each_source_root() {
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = support::mux_client::connect(fixture.addr, "broker-test").await;

    let root = fixture._tempdir.path();
    let first = root.join("first.txt");
    let second = root.join("second.txt");
    let destination = root.join("bundle");
    let first_bytes: Vec<u8> = (0..3 * remote_exec_proto::transfer::TRANSFER_CHUNK_BYTES + 17)
        .map(|index| ((index * 73 + index / 257) % 256) as u8)
        .collect();
    std::fs::write(&first, &first_bytes).unwrap();
    std::fs::write(&second, "second\n").unwrap();

    let complete = run_transfer(
        &mux,
        vec![first.display().to_string(), second.display().to_string()],
        &destination,
        TransferMode::IntoDirectory,
        TransferOverwrite::Merge,
        false,
        TransferCompression::Zstd,
    )
    .await;

    assert_eq!(
        std::fs::read(destination.join("first.txt")).unwrap(),
        first_bytes
    );
    assert_eq!(
        std::fs::read_to_string(destination.join("second.txt")).unwrap(),
        "second\n"
    );
    assert_eq!(complete.files, 2);
    assert_eq!(complete.bytes, first_bytes.len() as u64 + 7);
}

#[tokio::test]
async fn truncated_transfer_payload_cannot_complete_or_prune_the_destination() {
    use remote_exec_proto::wire_contract::{EntryKind, EntryStart, Root, RootKind, RootStart};
    use tokio::io::AsyncWriteExt;
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = support::mux_client::connect(fixture.addr, "broker-fragments").await;
    let destination = fixture.workdir.join("truncated-import");
    std::fs::create_dir_all(&destination).unwrap();
    std::fs::write(destination.join("stale.txt"), b"keep until complete").unwrap();
    let mut import = mux.open_stream().await.unwrap();
    support::mux_client::write_fragmented_frame::<msg::ImportOpen>(
        &mut import,
        &ImportOpen {
            transfer_id: "truncated-transfer".into(),
            destination: destination.display().to_string(),
            mode: TransferMode::Exact,
            overwrite: TransferOverwrite::Replace,
            create_parent: false,
            roots: vec![Root {
                name: "root".into(),
                kind: RootKind::Directory,
                source_path: None,
            }],
            source_endpoint_id: "other-source".into(),
            compression: TransferCompression::None,
            destination_symlink_mode: None,
        },
    )
    .await;
    let (kind, body) = read_frame(&mut import).await.unwrap();
    assert_eq!(kind, MessageKind::TransferAccept);
    let accept: TransferAccept = wire::decode(&body, import.protocol_minor()).unwrap();
    support::mux_client::write_fragmented_frame::<msg::RootStart>(
        &mut import,
        &RootStart {
            root_index: 0,
            name: accept.root_plan[0].clone(),
        },
    )
    .await;
    for entry in [
        EntryStart {
            root_index: 0,
            rel_path: "".into(),
            kind: EntryKind::Directory,
            size: 0,
            mode: None,
            symlink_target: None,
        },
        EntryStart {
            root_index: 0,
            rel_path: "incoming.txt".into(),
            kind: EntryKind::File,
            size: 130,
            mode: None,
            symlink_target: None,
        },
    ] {
        support::mux_client::write_fragmented_frame::<msg::EntryStart>(&mut import, &entry).await;
        if entry.kind == EntryKind::Directory {
            write_message::<msg::EntryEnd>(
                &mut import,
                &remote_exec_proto::wire_contract::EntryEnd {},
            )
            .await
            .unwrap();
        }
    }
    let payload =
        remote_exec_proto::envelope::encode_frame(MessageKind::RawData, &[b'x'; 130]).unwrap();
    import
        .write_all(&payload[..payload.len() - 1])
        .await
        .unwrap();
    mux.assert_alive().await;
    import.shutdown().await.unwrap();
    let (kind, body) = read_frame(&mut import).await.unwrap();
    assert_eq!(
        kind,
        MessageKind::Error,
        "a truncated payload cannot complete"
    );
    let error: remote_exec_proto::wire_contract::ErrorReply =
        wire::decode(&body, import.protocol_minor()).unwrap();
    assert_eq!(error.code, "bad_request");
    assert_eq!(destination_snapshot(&error).bytes, 0);
    assert_eq!(
        std::fs::read(destination.join("stale.txt")).unwrap(),
        b"keep until complete"
    );
    if let Ok(bytes) = std::fs::read(destination.join("incoming.txt")) {
        assert!(
            bytes.is_empty(),
            "a partial frame is not a complete write operation"
        );
    }
    mux.assert_alive().await;
}

async fn open_single_root_import(
    mux: &support::mux_client::TestMux,
    destination: &Path,
    compression: TransferCompression,
) -> (remote_exec_mux::MuxStream, TransferAccept) {
    use remote_exec_proto::wire_contract::{Root, RootKind};
    let mut stream = mux.open_stream().await.unwrap();
    write_message::<msg::ImportOpen>(
        &mut stream,
        &ImportOpen {
            transfer_id: "terminal-test".into(),
            destination: destination.display().to_string(),
            mode: TransferMode::Exact,
            overwrite: TransferOverwrite::Replace,
            create_parent: false,
            roots: vec![Root {
                name: "root".into(),
                kind: RootKind::File,
                source_path: None,
            }],
            source_endpoint_id: "another-endpoint".into(),
            compression,
            destination_symlink_mode: None,
        },
    )
    .await
    .unwrap();
    let (kind, body) = read_frame(&mut stream).await.unwrap();
    assert_eq!(kind, MessageKind::TransferAccept);
    let accept = wire::decode(&body, stream.protocol_minor()).unwrap();
    (stream, accept)
}

#[tokio::test]
async fn invalid_transfer_end_and_sequence_return_error_without_claiming_success() {
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = support::mux_client::connect(fixture.addr, "broker-invalid-transfer").await;
    let complete = TransferComplete {
        entries: 0,
        files: 0,
        directories: 0,
        bytes: 0,
        destination_state: DestinationState::Merged,
        committed_roots: Vec::new(),
        warnings: Vec::new(),
    };
    for (index, (kind, body)) in [
        (
            MessageKind::TransferComplete,
            remote_exec_proto::message_codec::encode::<msg::TransferComplete>(
                &complete,
                mux.welcome.protocol_minor,
            )
            .unwrap()
            .into_parts()
            .1,
        ),
        // Invalid field ID, an out-of-sequence valid empty message,
        // a truncated TLV varint, and an unexpected message kind.
        (MessageKind::TransferComplete, vec![0]),
        (MessageKind::EntryEnd, Vec::new()),
        (MessageKind::EntryEnd, vec![0x80]),
        (MessageKind::Roots, Vec::new()),
    ]
    .into_iter()
    .enumerate()
    {
        let destination = fixture.workdir.join(format!("invalid-{index}"));
        let mut stream = open_single_root_import(&mux, &destination, TransferCompression::None)
            .await
            .0;
        write_frame(&mut stream, kind, &body).await.unwrap();
        let (kind, body) = read_frame(&mut stream).await.unwrap();
        assert_eq!(kind, MessageKind::Error);
        let error: remote_exec_proto::wire_contract::ErrorReply =
            wire::decode(&body, stream.protocol_minor()).unwrap();
        assert_eq!(error.code, "bad_request");
        assert_eq!(
            destination_snapshot(&error).destination_state,
            DestinationState::Unchanged
        );
        assert!(!destination.exists());
        mux.assert_alive().await;
    }
}

#[tokio::test]
async fn import_writer_failure_is_reported_while_input_is_idle() {
    use remote_exec_proto::wire_contract::{EntryKind, EntryStart, RootStart};
    use std::time::Duration;

    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = support::mux_client::connect(fixture.addr, "broker-idle-import-error").await;
    let destination = fixture.workdir.join("idle-import-error");
    let (mut stream, accept) =
        open_single_root_import(&mux, &destination, TransferCompression::Zstd).await;

    write_message::<msg::RootStart>(
        &mut stream,
        &RootStart {
            root_index: 0,
            name: accept.root_plan[0].clone(),
        },
    )
    .await
    .unwrap();
    write_message::<msg::EntryStart>(
        &mut stream,
        &EntryStart {
            root_index: 0,
            rel_path: String::new(),
            kind: EntryKind::File,
            size: 4,
            mode: None,
            symlink_target: None,
        },
    )
    .await
    .unwrap();
    write_frame(&mut stream, MessageKind::RawData, b"invalid zstd frame")
        .await
        .unwrap();

    let (kind, body) = tokio::time::timeout(Duration::from_secs(5), read_frame(&mut stream))
        .await
        .expect("writer failure should interrupt the idle input read")
        .unwrap();
    assert_eq!(kind, MessageKind::Error);
    let error: remote_exec_proto::wire_contract::ErrorReply =
        wire::decode(&body, stream.protocol_minor()).unwrap();
    assert_eq!(error.code, "bad_request");
    assert_eq!(destination_snapshot(&error).bytes, 0);
    mux.assert_alive().await;
}

#[tokio::test]
async fn import_ends_files_by_entry_end_not_the_initial_size_hint() {
    use remote_exec_proto::wire_contract::{EntryKind, EntryStart, RootStart};

    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = support::mux_client::connect(fixture.addr, "broker-size-hint").await;
    let destination = fixture.workdir.join("size-hint-import");
    let (mut stream, accept) =
        open_single_root_import(&mux, &destination, TransferCompression::None).await;
    write_message::<msg::RootStart>(
        &mut stream,
        &RootStart {
            root_index: 0,
            name: accept.root_plan[0].clone(),
        },
    )
    .await
    .unwrap();
    write_message::<msg::EntryStart>(
        &mut stream,
        &EntryStart {
            root_index: 0,
            rel_path: String::new(),
            kind: EntryKind::File,
            size: 1,
            mode: None,
            symlink_target: None,
        },
    )
    .await
    .unwrap();
    write_frame(&mut stream, MessageKind::RawData, b"actual bytes")
        .await
        .unwrap();
    write_message::<msg::EntryEnd>(&mut stream, &remote_exec_proto::wire_contract::EntryEnd {})
        .await
        .unwrap();
    write_message::<msg::TransferComplete>(
        &mut stream,
        &TransferComplete {
            entries: 1,
            files: 1,
            directories: 0,
            bytes: 12,
            destination_state: DestinationState::Merged,
            committed_roots: Vec::new(),
            warnings: Vec::new(),
        },
    )
    .await
    .unwrap();
    tokio::io::AsyncWriteExt::shutdown(&mut stream)
        .await
        .unwrap();

    let (kind, body) = read_frame(&mut stream).await.unwrap();
    assert_eq!(kind, MessageKind::TransferComplete);
    let complete: TransferComplete = wire::decode(&body, stream.protocol_minor()).unwrap();
    assert_eq!(complete.bytes, 12);
    assert_eq!(std::fs::read(destination).unwrap(), b"actual bytes");
    mux.assert_alive().await;
}

#[tokio::test]
async fn source_error_intent_retains_cause_details_and_destination_snapshot() {
    use remote_exec_proto::error::Error;
    use remote_exec_proto::rpc::RpcErrorCode;
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = support::mux_client::connect(fixture.addr, "broker-source-error").await;
    let destination = fixture.workdir.join("source-error");
    let mut unknown = Error::unknown("upstream_unavailable", "source timed out");
    unknown.kind = remote_exec_proto::generated::contract::ErrorKind::Unavailable;
    for mut cause in [
        Error::new(RpcErrorCode::RequestTimeout, "source timed out"),
        unknown,
    ] {
        let mut stream = open_single_root_import(&mux, &destination, TransferCompression::None)
            .await
            .0;
        cause.details.insert(
            "origin",
            remote_exec_proto::id_tlv::extensions::ExtensionValue::string("source"),
        );
        cause.details.insert(
            "retry_context",
            remote_exec_proto::id_tlv::extensions::ExtensionValue::uint(7),
        );
        cause.details.insert(
            "partial",
            remote_exec_proto::id_tlv::extensions::ExtensionValue::string("upstream extension"),
        );
        cause.details.insert(
            "future",
            remote_exec_proto::id_tlv::extensions::ExtensionValue::from_raw(200, &[0, 255, 17])
                .unwrap(),
        );
        remote_exec_mux::write_error(&mut stream, &cause)
            .await
            .unwrap();
        let (kind, body) = read_frame(&mut stream).await.unwrap();
        assert_eq!(kind, MessageKind::Error);
        let error: remote_exec_proto::wire_contract::ErrorReply =
            wire::decode(&body, stream.protocol_minor()).unwrap();
        assert_eq!(error.code, cause.code.as_str());
        assert_eq!(error.kind, cause.kind.as_str());
        assert_eq!(error.message, cause.message);
        assert_eq!(error.retryable, cause.retryable);
        assert_eq!(error.details.to_mcp_json()["origin"], "source");
        assert_eq!(error.details.to_mcp_json()["retry_context"], 7);
        assert_eq!(error.details, cause.details);
        assert_eq!(destination_snapshot(&error).bytes, 0);
        assert_eq!(
            destination_snapshot(&error).destination_state,
            DestinationState::Unchanged
        );
        assert!(!destination.exists());
    }
}

#[tokio::test]
async fn export_rejects_a_second_accept_but_keeps_legal_request_half_close() {
    use tokio::io::AsyncWriteExt;
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = support::mux_client::connect(fixture.addr, "broker-export-sequence").await;
    let source = fixture.workdir.join("source");
    std::fs::write(&source, vec![b'x'; 128 * 1024]).unwrap();
    for duplicate in [true, false] {
        let (mut export, _) = open_export(
            &mux,
            vec![source.display().to_string()],
            TransferCompression::None,
        )
        .await;
        let accept = TransferAccept {
            destination_mode: TransferMode::Exact,
            resolved_destination: "unused".into(),
            root_plan: vec!["output".into()],
            compression: TransferCompression::None,
        };
        let frame = remote_exec_proto::envelope::encode_frame(
            MessageKind::TransferAccept,
            &remote_exec_proto::id_tlv::value::encode(&accept, 0).unwrap(),
        )
        .unwrap();
        let frames = if duplicate {
            [frame.clone(), frame].concat()
        } else {
            frame
        };
        export.write_all(&frames).await.unwrap();
        if !duplicate {
            export.shutdown().await.unwrap();
        }
        loop {
            let (kind, body) = read_frame(&mut export).await.unwrap();
            match kind {
                MessageKind::Error => {
                    assert!(duplicate);
                    let error: remote_exec_proto::wire_contract::ErrorReply =
                        wire::decode(&body, export.protocol_minor()).unwrap();
                    assert_eq!(error.code, "bad_request");
                    break;
                }
                MessageKind::TransferComplete => {
                    assert!(!duplicate, "a duplicate Accept cannot succeed");
                    break;
                }
                _ => {}
            }
        }
    }
}

#[tokio::test]
async fn invalid_export_accept_and_reset_leave_the_connection_usable() {
    use std::time::Duration;

    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = support::mux_client::connect(fixture.addr, "broker-invalid-accept").await;
    let source = fixture.workdir.join("source");
    std::fs::write(&source, b"payload").unwrap();
    let sources = vec![source.display().to_string()];
    let compression = TransferCompression::None;
    let invalid_plan = TransferAccept {
        destination_mode: TransferMode::Exact,
        resolved_destination: "unused".into(),
        root_plan: vec!["first".into(), "second".into()],
        compression,
    };
    let invalid_plan = remote_exec_proto::id_tlv::value::encode(&invalid_plan, 0).unwrap();
    for (kind, body, code, reason) in [
        (
            MessageKind::RawData,
            b"x".as_slice(),
            "bad_request",
            "expected_transfer_accept",
        ),
        (
            MessageKind::TransferAccept,
            b"".as_slice(),
            "bad_request",
            "invalid_transfer_accept",
        ),
        (
            MessageKind::Error,
            b"".as_slice(),
            "bad_request",
            "invalid_transfer_error",
        ),
        (
            MessageKind::TransferAccept,
            invalid_plan.as_slice(),
            "internal_error",
            "transfer_root_plan_mismatch",
        ),
    ] {
        let (mut export, _) = open_export(&mux, sources.clone(), compression).await;
        write_frame(&mut export, kind, body).await.unwrap();
        let (kind, body) = tokio::time::timeout(Duration::from_secs(5), read_frame(&mut export))
            .await
            .unwrap()
            .unwrap();
        assert_eq!(kind, MessageKind::Error);
        let error: remote_exec_proto::wire_contract::ErrorReply =
            wire::decode(&body, export.protocol_minor()).unwrap();
        assert_eq!(error.code, code);
        assert!(!error.message.is_empty(), "{error:?}");
        assert_eq!(
            error.details.get("reason").and_then(|v| v.as_str()),
            Some(reason)
        );
    }

    let (mut refused, _) = open_export(&mux, sources.clone(), compression).await;
    remote_exec_mux::write_error(
        &mut refused,
        &remote_exec_proto::error::Error::new(
            remote_exec_proto::rpc::RpcErrorCode::TransferDestinationExists,
            "destination refused the proposed roots",
        ),
    )
    .await
    .unwrap();
    assert!(matches!(
        tokio::time::timeout(Duration::from_secs(5), read_frame(&mut refused))
            .await
            .unwrap(),
        Err(remote_exec_mux::FrameError::Eof)
    ));

    let (mut abandoned, _) = open_export(&mux, sources.clone(), compression).await;
    abandoned.abort_handle().abort();
    assert!(
        tokio::time::timeout(Duration::from_secs(5), read_frame(&mut abandoned))
            .await
            .unwrap()
            .is_err()
    );

    let destination = fixture.workdir.join("destination");
    let summary = tokio::time::timeout(
        Duration::from_secs(5),
        run_transfer(
            &mux,
            sources,
            &destination,
            TransferMode::Exact,
            TransferOverwrite::Merge,
            false,
            compression,
        ),
    )
    .await
    .unwrap();
    assert_eq!(summary.files, 1);
    assert_eq!(summary.bytes, 7);
    assert_eq!(std::fs::read(destination).unwrap(), b"payload");
}

#[tokio::test]
async fn export_rejects_an_unexpected_frame_after_data_and_keeps_the_link_usable() {
    use std::time::Duration;
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = fixture.connect_mux().await;
    let source = fixture.workdir.join("large-source");
    std::fs::File::create(&source)
        .unwrap()
        .set_len(8 * 1024 * 1024)
        .unwrap();
    let sources = vec![source.display().to_string()];
    let (mut export, _) = open_export(&mux, sources.clone(), TransferCompression::None).await;
    write_message::<msg::TransferAccept>(
        &mut export,
        &TransferAccept {
            destination_mode: TransferMode::Exact,
            resolved_destination: "unused".into(),
            root_plan: vec!["output".into()],
            compression: TransferCompression::None,
        },
    )
    .await
    .unwrap();
    tokio::time::timeout(Duration::from_secs(5), async {
        assert_eq!(
            read_frame(&mut export).await.unwrap().0,
            MessageKind::RootStart
        );
        assert_eq!(
            read_frame(&mut export).await.unwrap().0,
            MessageKind::EntryStart
        );
        assert_eq!(
            read_frame(&mut export).await.unwrap().0,
            MessageKind::RawData
        );
        remote_exec_mux::write_frame(&mut export, MessageKind::RawData, b"unexpected")
            .await
            .unwrap();
        let error = loop {
            let (kind, body) = read_frame(&mut export).await.unwrap();
            if kind == MessageKind::Error {
                break wire::decode::<remote_exec_proto::wire_contract::ErrorReply>(
                    &body,
                    export.protocol_minor(),
                )
                .unwrap();
            }
            assert_eq!(kind, MessageKind::RawData);
        };
        let error = remote_exec_mux::wire_to_domain(&error);
        assert_eq!(error.code.as_str(), "bad_request");
        assert_eq!(error.message, "unexpected transfer export frame RawData");
        let target = fixture.workdir.join("retry");
        let summary = run_transfer(
            &mux,
            sources,
            &target,
            TransferMode::Exact,
            TransferOverwrite::Merge,
            false,
            TransferCompression::None,
        )
        .await;
        assert_eq!(summary.bytes, 8 * 1024 * 1024);
    })
    .await
    .unwrap();
}

#[tokio::test]
async fn export_peer_error_after_data_stops_the_stream_without_a_success_result() {
    use std::time::Duration;

    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = fixture.connect_mux().await;
    let source = fixture.workdir.join("large-source");
    std::fs::File::create(&source)
        .unwrap()
        .set_len(8 * 1024 * 1024)
        .unwrap();
    let (mut export, _) = open_export(
        &mux,
        vec![source.display().to_string()],
        TransferCompression::None,
    )
    .await;
    write_message::<msg::TransferAccept>(
        &mut export,
        &TransferAccept {
            destination_mode: TransferMode::Exact,
            resolved_destination: "unused".into(),
            root_plan: vec!["output".into()],
            compression: TransferCompression::None,
        },
    )
    .await
    .unwrap();
    tokio::time::timeout(Duration::from_secs(5), async {
        assert_eq!(
            read_frame(&mut export).await.unwrap().0,
            MessageKind::RootStart
        );
        assert_eq!(
            read_frame(&mut export).await.unwrap().0,
            MessageKind::EntryStart
        );
        assert_eq!(
            read_frame(&mut export).await.unwrap().0,
            MessageKind::RawData
        );
        remote_exec_mux::write_error(
            &mut export,
            &remote_exec_proto::error::Error::new(
                remote_exec_proto::rpc::RpcErrorCode::TransferDestinationExists,
                "destination rejected remaining data",
            ),
        )
        .await
        .unwrap();
        loop {
            match read_frame(&mut export).await {
                Ok((MessageKind::RawData, _)) => {}
                Err(remote_exec_mux::FrameError::Eof) => break,
                other => panic!("unexpected response after export cancellation: {other:?}"),
            }
        }
    })
    .await
    .expect("export must stop and close after the peer error");
    mux.assert_alive().await;
}

#[tokio::test]
async fn import_reset_after_writing_a_prefix_releases_the_destination_for_retry() {
    use remote_exec_proto::wire_contract::{EntryKind, EntryStart, RootStart};
    use std::time::Duration;

    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = fixture.connect_mux().await;
    let destination = fixture.workdir.join("destination");
    let (mut import, accept) =
        open_single_root_import(&mux, &destination, TransferCompression::None).await;
    write_message::<msg::RootStart>(
        &mut import,
        &RootStart {
            root_index: 0,
            name: accept.root_plan[0].clone(),
        },
    )
    .await
    .unwrap();
    write_message::<msg::EntryStart>(
        &mut import,
        &EntryStart {
            root_index: 0,
            rel_path: String::new(),
            kind: EntryKind::File,
            size: 6,
            mode: None,
            symlink_target: None,
        },
    )
    .await
    .unwrap();
    write_frame(&mut import, MessageKind::RawData, b"abc")
        .await
        .unwrap();
    let prefix_written = support::test_helpers::poll_until_ready(
        Duration::from_secs(4),
        Duration::from_millis(10),
        || async { std::fs::read(&destination).is_ok_and(|bytes| bytes == b"abc") },
        || false,
    )
    .await;
    assert_eq!(
        prefix_written,
        support::test_helpers::ReadinessWaitOutcome::Ready
    );
    #[cfg(target_os = "linux")]
    assert!(support::has_open_descriptor(&destination));
    import.abort_handle().abort();
    #[cfg(target_os = "linux")]
    {
        let closed = support::test_helpers::poll_until_ready(
            Duration::from_secs(4),
            Duration::from_millis(10),
            || async { !support::has_open_descriptor(&destination) },
            || false,
        )
        .await;
        assert_eq!(closed, support::test_helpers::ReadinessWaitOutcome::Ready);
    }
    assert_eq!(std::fs::read(&destination).unwrap(), b"abc");
    let source = fixture.workdir.join("replacement");
    std::fs::write(&source, b"recovered").unwrap();
    let result = run_transfer(
        &mux,
        vec![source.display().to_string()],
        &destination,
        TransferMode::Exact,
        TransferOverwrite::Replace,
        false,
        TransferCompression::None,
    )
    .await;
    assert_eq!(result.files, 1);
    assert_eq!(std::fs::read(destination).unwrap(), b"recovered");
}

#[tokio::test]
async fn compressed_import_keeps_original_raw_boundaries_across_native_pieces() {
    use remote_exec_proto::wire_contract::{EntryEnd, EntryKind, EntryStart, RootStart};
    use std::io::Write;
    use std::time::Duration;
    use tokio::io::AsyncWriteExt;
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let mux = support::mux_client::connect(fixture.addr, "broker-compressed-pieces").await;
    for case in ["valid", "checksum", "overflow"] {
        let destination = fixture.workdir.join(case);
        let (mut stream, accept) =
            open_single_root_import(&mux, &destination, TransferCompression::Zstd).await;
        let length =
            remote_exec_proto::transfer::TRANSFER_CHUNK_BYTES + usize::from(case == "overflow");
        let mut state = 0x9e3779b9u32;
        let original: Vec<u8> = (0..length)
            .map(|_| {
                state ^= state << 13;
                state ^= state >> 17;
                state ^= state << 5;
                state as u8
            })
            .collect();
        write_message::<msg::RootStart>(
            &mut stream,
            &RootStart {
                root_index: 0,
                name: accept.root_plan[0].clone(),
            },
        )
        .await
        .unwrap();
        write_message::<msg::EntryStart>(
            &mut stream,
            &EntryStart {
                root_index: 0,
                rel_path: String::new(),
                kind: EntryKind::File,
                size: length as u64,
                mode: None,
                symlink_target: None,
            },
        )
        .await
        .unwrap();
        let mut encoded = Vec::new();
        for half in original.chunks(128 * 1024) {
            let mut compressor = zstd::stream::Encoder::new(Vec::new(), 1).unwrap();
            compressor.include_checksum(true).unwrap();
            compressor.write_all(half).unwrap();
            encoded.extend(compressor.finish().unwrap());
        }
        assert!(encoded.len() > 64 * 1024);
        if case == "checksum" {
            *encoded.last_mut().unwrap() ^= 1;
        }
        stream
            .write_all(
                &remote_exec_proto::envelope::encode_header(MessageKind::RawData, encoded.len())
                    .unwrap(),
            )
            .await
            .unwrap();
        stream
            .write_all(&encoded[..encoded.len() - 8])
            .await
            .unwrap();
        let ready = remote_exec_test_support::test_helpers::poll_until_ready(
            Duration::from_secs(2),
            Duration::from_millis(5),
            || async { destination.exists() },
            || false,
        )
        .await;
        assert_eq!(
            ready,
            remote_exec_test_support::test_helpers::ReadinessWaitOutcome::Ready
        );
        assert_eq!(
            std::fs::metadata(&destination).unwrap().len(),
            0,
            "compressed input cannot write before its original RawData end"
        );
        mux.assert_alive().await;
        stream
            .write_all(&encoded[encoded.len() - 8..])
            .await
            .unwrap();
        if case == "valid" {
            write_message::<msg::EntryEnd>(&mut stream, &EntryEnd {})
                .await
                .unwrap();
            write_message::<msg::TransferComplete>(
                &mut stream,
                &TransferComplete {
                    entries: 0,
                    files: 0,
                    directories: 0,
                    bytes: 0,
                    destination_state: DestinationState::Merged,
                    committed_roots: Vec::new(),
                    warnings: Vec::new(),
                },
            )
            .await
            .unwrap();
        }
        let (kind, body) = tokio::time::timeout(Duration::from_secs(2), read_frame(&mut stream))
            .await
            .unwrap()
            .unwrap();
        if case == "valid" {
            assert_eq!(kind, MessageKind::TransferComplete);
            assert_eq!(std::fs::read(&destination).unwrap(), original);
        } else {
            assert_eq!(kind, MessageKind::Error);
            let error: remote_exec_proto::wire_contract::ErrorReply =
                wire::decode(&body, stream.protocol_minor()).unwrap();
            assert_eq!(destination_snapshot(&error).bytes, 0);
            assert_eq!(std::fs::metadata(&destination).unwrap().len(), 0);
        }
        mux.assert_alive().await;
    }
}

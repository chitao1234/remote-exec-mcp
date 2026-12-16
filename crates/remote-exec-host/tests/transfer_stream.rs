use remote_exec_host::transfer::stream::{ImportWriter, TransferContext, prepare_import};
use remote_exec_proto::generated::contract::ErrorKind;
#[cfg(unix)]
use remote_exec_proto::transfer::TransferDestinationSymlinkMode;
use remote_exec_proto::transfer::{
    TransferCompression, TransferFailure, TransferLimits, TransferOverwrite,
};
use remote_exec_proto::wire_contract::{
    DestinationState, EntryKind, EntryStart, ImportOpen, Root, RootKind, TransferComplete,
    TransferMode, TransferOutcome,
};

fn partial(error: &TransferFailure) -> &TransferComplete {
    let TransferOutcome::Snapshot(partial) = &error.destination else {
        panic!("destination owner must return its authoritative snapshot");
    };
    partial
}

async fn completed_failure(
    writer: &ImportWriter,
    cause: remote_exec_proto::error::Error,
) -> TransferFailure {
    let failure = writer.completed().await.unwrap_err();
    assert_eq!(failure.cause, cause);
    failure
}

fn context() -> TransferContext {
    TransferContext {
        daemon_id: "host-tests".into(),
        daemon_instance_id: "instance".into(),
        windows_posix_root: None,
        sandbox: None,
        limits: TransferLimits::default(),
        supports_compression: true,
    }
}

fn path_text(path: &std::path::Path) -> String {
    let mut missing = Vec::new();
    let mut probe = path.parent().unwrap_or(path);
    if let Some(name) = path.file_name() {
        missing.push(name.to_os_string());
    }
    while !probe.exists() {
        if let Some(name) = probe.file_name() {
            missing.push(name.to_os_string());
        }
        probe = probe
            .parent()
            .expect("temporary path has an existing parent");
    }
    let mut resolved = std::fs::canonicalize(probe).unwrap_or_else(|_| probe.to_path_buf());
    for name in missing.iter().rev() {
        resolved.push(name);
    }
    resolved.display().to_string()
}

#[cfg(unix)]
fn supports_native_non_utf8_names(root: &std::path::Path) -> bool {
    use std::ffi::OsString;
    use std::os::unix::ffi::OsStringExt;
    let probe = root.join(OsString::from_vec(b"non-utf8-probe-\xff".to_vec()));
    match std::fs::write(&probe, []) {
        Ok(()) => {
            let _ = std::fs::remove_file(probe);
            true
        }
        Err(_) => false,
    }
}

fn request(destination: &std::path::Path, roots: usize) -> ImportOpen {
    ImportOpen {
        transfer_id: "host-transfer".into(),
        destination: path_text(destination),
        mode: if roots == 1 {
            TransferMode::Exact
        } else {
            TransferMode::IntoDirectory
        },
        overwrite: TransferOverwrite::Merge,
        create_parent: true,
        roots: (0..roots)
            .map(|index| Root {
                name: format!("root-{index}"),
                kind: RootKind::File,
                source_path: None,
            })
            .collect(),
        source_endpoint_id: "another-host/instance".into(),
        compression: TransferCompression::None,
        destination_symlink_mode: None,
    }
}

fn file(size: u64) -> EntryStart {
    EntryStart {
        root_index: 0,
        rel_path: String::new(),
        kind: EntryKind::File,
        size,
        mode: None,
        symlink_target: None,
    }
}

#[tokio::test]
async fn invalid_import_plans_leave_the_destination_untouched() {
    let temp = tempfile::tempdir().unwrap();
    let parent = temp.path().join("missing");
    let destination = parent.join("target");
    let existing = temp.path().join("existing");
    std::fs::write(&existing, b"keep").unwrap();
    for (case, code, message) in [
        ("root count", "transfer_limit_exceeded", "max_entries"),
        ("name bytes", "transfer_limit_exceeded", "max_path_bytes"),
        ("no roots", "bad_request", "no source roots"),
        ("unexpanded", "bad_request", "must be expanded"),
        (
            "compression",
            "transfer_compression_unsupported",
            "does not support transfer compression",
        ),
        ("exact", "bad_request", "accepts one source root"),
        (
            "non-directory",
            "transfer_destination_unsupported",
            "must be a directory",
        ),
        (
            "invalid name",
            "bad_request",
            "not a valid destination name",
        ),
        (
            "duplicate name",
            "transfer_destination_exists",
            "duplicate transfer source root",
        ),
        (
            "missing location",
            "bad_request",
            "requires a source root location",
        ),
        (
            "relative location",
            "bad_request",
            "source root location must be absolute",
        ),
    ] {
        let mut context = context();
        let mut open = request(&destination, 2);
        open.overwrite = TransferOverwrite::Replace;
        match case {
            "root count" => context.limits.max_entries = 1,
            "name bytes" => {
                context.limits.max_path_bytes = 1;
                for root in &mut open.roots {
                    root.name = "é".into();
                }
            }
            "no roots" => open.roots.clear(),
            "unexpanded" => open.roots[0].kind = RootKind::Multiple,
            "compression" => {
                context.supports_compression = false;
                open.compression = TransferCompression::Zstd;
            }
            "exact" => open.mode = TransferMode::Exact,
            "non-directory" => open.destination = path_text(&existing),
            "invalid name" => open.roots[0].name = "../escape".into(),
            "duplicate name" => open.roots[1].name = open.roots[0].name.clone(),
            "missing location" => open.source_endpoint_id = "host-tests/instance".into(),
            "relative location" => {
                open.source_endpoint_id = "host-tests/instance".into();
                open.roots[0].source_path = Some("relative".into());
            }
            _ => unreachable!(),
        }
        let Err(error) = prepare_import(&context, open).await else {
            panic!("accepted invalid import plan: {case}");
        };
        assert_eq!(error.cause.code.as_str(), code, "{case}");
        if code == "transfer_limit_exceeded" {
            assert_eq!(
                error
                    .cause
                    .details
                    .get("limit_resource")
                    .and_then(|value| value.as_str()),
                Some(message),
                "{case}: {error}"
            );
            assert!(error.cause.message.is_empty(), "{case}: {error}");
        } else {
            assert!(error.cause.message.contains(message), "{case}: {error}");
        }
        let snapshot = partial(&error);
        assert_eq!(
            snapshot.destination_state,
            DestinationState::Unchanged,
            "{case}"
        );
        assert_eq!(snapshot.bytes, 0, "{case}");
        assert!(snapshot.committed_roots.is_empty(), "{case}");
        assert!(!parent.exists(), "{case}");
        assert_eq!(std::fs::read(&existing).unwrap(), b"keep", "{case}");
    }
}

#[cfg(unix)]
#[tokio::test]
async fn destination_root_symlink_follow_copies_files_and_directories_through_the_link() {
    use std::os::unix::fs::symlink;

    let temp = tempfile::tempdir().unwrap();
    let target = temp.path().join("target");
    let destination = temp.path().join("destination");
    std::fs::create_dir(&target).unwrap();
    symlink(&target, &destination).unwrap();

    let mut file_request = request(&destination, 1);
    file_request.mode = TransferMode::Auto;
    file_request.destination_symlink_mode = Some(TransferDestinationSymlinkMode::Follow);
    let (accept, file_writer) = prepare_import(&context(), file_request).await.unwrap();
    assert_eq!(accept.destination_mode, TransferMode::IntoDirectory);
    file_writer
        .begin_root(0, accept.root_plan[0].clone())
        .await
        .unwrap();
    file_writer.begin_entry(file(3)).await.unwrap();
    file_writer.write_data(b"one".to_vec()).await.unwrap();
    file_writer.end_entry().await.unwrap();
    file_writer.finish().await.unwrap();
    assert_eq!(std::fs::read(target.join("root-0")).unwrap(), b"one");
    assert!(
        std::fs::symlink_metadata(&destination)
            .unwrap()
            .file_type()
            .is_symlink()
    );

    let mut directory_request = request(&destination, 1);
    directory_request.mode = TransferMode::Auto;
    directory_request.overwrite = TransferOverwrite::Replace;
    directory_request.roots[0].kind = RootKind::Directory;
    directory_request.destination_symlink_mode = Some(TransferDestinationSymlinkMode::Follow);
    let (accept, directory_writer) = prepare_import(&context(), directory_request).await.unwrap();
    assert_eq!(accept.destination_mode, TransferMode::IntoDirectory);
    directory_writer
        .begin_root(0, accept.root_plan[0].clone())
        .await
        .unwrap();
    directory_writer
        .begin_entry(EntryStart {
            root_index: 0,
            rel_path: String::new(),
            kind: EntryKind::Directory,
            size: 0,
            mode: None,
            symlink_target: None,
        })
        .await
        .unwrap();
    directory_writer.end_entry().await.unwrap();
    directory_writer
        .begin_entry(EntryStart {
            root_index: 0,
            rel_path: "child".into(),
            kind: EntryKind::File,
            size: 3,
            mode: None,
            symlink_target: None,
        })
        .await
        .unwrap();
    directory_writer.write_data(b"two".to_vec()).await.unwrap();
    directory_writer.end_entry().await.unwrap();
    directory_writer.finish().await.unwrap();
    assert_eq!(std::fs::read(target.join("root-0/child")).unwrap(), b"two");
    assert!(
        std::fs::symlink_metadata(&destination)
            .unwrap()
            .file_type()
            .is_symlink()
    );
}

#[cfg(unix)]
#[tokio::test]
async fn destination_file_symlink_follow_writes_the_target_and_keeps_the_link() {
    use std::os::unix::fs::symlink;

    let temp = tempfile::tempdir().unwrap();
    let target = temp.path().join("target");
    let destination = temp.path().join("destination");
    std::fs::write(&target, b"old").unwrap();
    symlink(&target, &destination).unwrap();

    let mut open = request(&destination, 1);
    open.mode = TransferMode::Auto;
    open.destination_symlink_mode = Some(TransferDestinationSymlinkMode::Follow);
    let (accept, writer) = prepare_import(&context(), open).await.unwrap();
    assert_eq!(accept.destination_mode, TransferMode::Exact);
    writer
        .begin_root(0, accept.root_plan[0].clone())
        .await
        .unwrap();
    writer.begin_entry(file(3)).await.unwrap();
    writer.write_data(b"new".to_vec()).await.unwrap();
    writer.end_entry().await.unwrap();
    writer.finish().await.unwrap();

    assert_eq!(std::fs::read(&target).unwrap(), b"new");
    assert!(
        std::fs::symlink_metadata(&destination)
            .unwrap()
            .file_type()
            .is_symlink()
    );
}

#[cfg(unix)]
#[tokio::test]
async fn hardlinked_destination_roots_are_rejected_during_preparation() {
    let temp = tempfile::tempdir().unwrap();
    let first = temp.path().join("root-0");
    let second = temp.path().join("root-1");
    std::fs::write(&first, b"original").unwrap();
    std::fs::hard_link(&first, &second).unwrap();
    let mut open = request(temp.path(), 2);
    open.overwrite = TransferOverwrite::Replace;
    let Err(error) = prepare_import(&context(), open).await else {
        panic!("destination roots that alias each other were accepted");
    };
    assert_eq!(error.cause.code.as_str(), "transfer_destination_exists");
    assert!(error.cause.message.contains("destination roots overlap"));
    assert_eq!(
        partial(&error).destination_state,
        DestinationState::Unchanged
    );
    assert!(partial(&error).committed_roots.is_empty());
    for path in [first, second] {
        assert_eq!(std::fs::read(path).unwrap(), b"original");
    }
}

#[tokio::test]
async fn import_rejects_wrong_root_and_escaping_entries_before_writing() {
    let temp = tempfile::tempdir().unwrap();
    let destination = temp.path().join("destination");
    let sentinel = temp.path().join("sentinel");
    std::fs::write(&sentinel, b"keep").unwrap();
    for (index, message) in [(99, "unknown root"), (0, "does not match the plan")] {
        let (_, writer) = prepare_import(&context(), request(&destination, 1))
            .await
            .unwrap();
        let cause = writer.begin_root(index, "wrong".into()).await.unwrap_err();
        let error = completed_failure(&writer, cause).await;
        assert_eq!(error.cause.code.as_str(), "bad_request");
        assert!(error.cause.message.contains(message), "{error}");
        assert_eq!(
            partial(&error).destination_state,
            DestinationState::Unchanged
        );
        assert_eq!(writer.completed().await.unwrap_err(), error);
    }
    for path in ["../sentinel".to_string(), path_text(&sentinel)] {
        let (accept, writer) = prepare_import(&context(), request(&destination, 1))
            .await
            .unwrap();
        writer
            .begin_root(0, accept.root_plan[0].clone())
            .await
            .unwrap();
        let cause = writer
            .begin_entry(EntryStart {
                rel_path: path,
                ..file(4)
            })
            .await
            .unwrap_err();
        let error = completed_failure(&writer, cause).await;
        assert_eq!(error.cause.code.as_str(), "bad_request");
        assert_eq!(
            partial(&error).destination_state,
            DestinationState::Unchanged
        );
        assert_eq!(writer.completed().await.unwrap_err(), error);
    }
    assert!(!destination.exists());
    assert_eq!(std::fs::read(sentinel).unwrap(), b"keep");
}

#[tokio::test]
async fn import_rejects_entry_boundaries_and_enforces_actual_entry_limits() {
    let temp = tempfile::tempdir().unwrap();
    let destination = temp.path().join("destination");
    let mut context = context();
    context.limits.max_entry_bytes = 3;

    let (accept, writer) = prepare_import(&context, request(&destination, 1))
        .await
        .unwrap();
    writer
        .begin_root(0, accept.root_plan[0].clone())
        .await
        .unwrap();
    let cause = writer.end_entry().await.unwrap_err();
    let error = completed_failure(&writer, cause).await;
    assert_eq!(error.cause.code.as_str(), "bad_request");
    assert!(error.cause.message.contains("ended without starting"));
    assert!(!destination.exists());
    assert_eq!(writer.completed().await.unwrap_err(), error);

    let (accept, writer) = prepare_import(&context, request(&destination, 1))
        .await
        .unwrap();
    writer
        .begin_root(0, accept.root_plan[0].clone())
        .await
        .unwrap();
    writer.begin_entry(file(0)).await.unwrap();
    let cause = writer.write_data(b"four".to_vec()).await.unwrap_err();
    let error = completed_failure(&writer, cause).await;
    assert_eq!(error.cause.code.as_str(), "transfer_limit_exceeded");
    assert_eq!(partial(&error).bytes, 0);
    assert_eq!(std::fs::read(&destination).unwrap(), b"");
    assert_eq!(writer.completed().await.unwrap_err(), error);

    let smaller = temp.path().join("smaller-than-size-hint");
    let (accept, writer) = prepare_import(&context, request(&smaller, 1))
        .await
        .unwrap();
    writer
        .begin_root(0, accept.root_plan[0].clone())
        .await
        .unwrap();
    writer.begin_entry(file(4)).await.unwrap();
    writer.write_data(b"ok".to_vec()).await.unwrap();
    writer.end_entry().await.unwrap();
    let summary = writer.finish().await.unwrap();
    assert_eq!(summary.bytes, 2);
    assert_eq!(std::fs::read(smaller).unwrap(), b"ok");

    let multiple_destination = temp.path().join("multiple-destination");
    let (accept, writer) = prepare_import(&context, request(&multiple_destination, 2))
        .await
        .unwrap();
    writer
        .begin_root(0, accept.root_plan[0].clone())
        .await
        .unwrap();
    writer.begin_entry(file(3)).await.unwrap();
    writer.write_data(b"ab".to_vec()).await.unwrap();
    let cause = writer
        .begin_root(1, accept.root_plan[1].clone())
        .await
        .unwrap_err();
    let error = completed_failure(&writer, cause).await;
    assert_eq!(error.cause.code.as_str(), "bad_request");
    assert!(
        error
            .cause
            .message
            .contains("root changed during an open entry")
    );
    assert_eq!(partial(&error).bytes, 2);
    assert!(partial(&error).committed_roots.is_empty());
    assert_eq!(writer.completed().await.unwrap_err(), error);
    assert_eq!(
        std::fs::read(multiple_destination.join("root-0")).unwrap(),
        b"ab"
    );
    assert!(!multiple_destination.join("root-1").exists());
}

#[tokio::test]
async fn malformed_compressed_pieces_never_publish_unfinished_bytes() {
    let frame = zstd::bulk::compress(b"data", 3).unwrap();
    let temp = tempfile::tempdir().unwrap();
    for (overlap, message) in [
        (false, "continuation has no start"),
        (true, "overlaps a pending message"),
    ] {
        let destination = temp
            .path()
            .join(if overlap { "overlap" } else { "continuation" });
        let mut open = request(&destination, 1);
        open.compression = TransferCompression::Zstd;
        let (accept, writer) = prepare_import(&context(), open).await.unwrap();
        writer
            .begin_root(0, accept.root_plan[0].clone())
            .await
            .unwrap();
        writer.begin_entry(file(4)).await.unwrap();
        if overlap {
            writer
                .write_data_piece(frame.clone(), frame.len(), true, false)
                .await
                .unwrap();
            assert_eq!(std::fs::metadata(&destination).unwrap().len(), 0);
        }
        let cause = writer
            .write_data_piece(frame.clone(), frame.len(), overlap, true)
            .await
            .unwrap_err();
        let error = completed_failure(&writer, cause).await;
        assert_eq!(error.cause.code.as_str(), "bad_request");
        assert!(error.cause.message.contains(message), "{error}");
        assert_eq!(partial(&error).bytes, 0);
        assert!(partial(&error).committed_roots.is_empty());
        assert_eq!(writer.completed().await.unwrap_err(), error);
        assert_eq!(std::fs::read(destination).unwrap(), b"");
    }
}

#[tokio::test]
async fn queued_import_data_pieces_are_written_in_order_before_completion() {
    let temp = tempfile::tempdir().unwrap();
    let destination = temp.path().join("destination");
    let open = request(&destination, 1);
    let (accept, writer) = prepare_import(&context(), open).await.unwrap();

    writer
        .begin_root(0, accept.root_plan[0].clone())
        .await
        .unwrap();
    writer.begin_entry(file(6)).await.unwrap();
    writer
        .queue_data_piece(b"abc".to_vec(), 6, true, false)
        .await
        .unwrap();
    writer
        .queue_data_piece(b"def".to_vec(), 6, false, true)
        .await
        .unwrap();
    writer.end_entry().await.unwrap();

    let summary = writer.finish().await.unwrap();
    assert_eq!(summary.bytes, 6);
    assert_eq!(std::fs::read(destination).unwrap(), b"abcdef");
}

#[cfg(unix)]
#[tokio::test]
async fn destination_metadata_io_failure_is_not_treated_as_absence() {
    let root = tempfile::tempdir().unwrap();
    let parent = root.path().join("ordinary-file");
    std::fs::write(&parent, b"kept").unwrap();
    let destination = parent.join("child");
    let result = prepare_import(&context(), request(&destination, 1)).await;
    let error = match result {
        Ok(_) => panic!("non-directory ancestor must fail preparation"),
        Err(error) => error,
    };
    assert!(error.cause.message.is_empty(), "{error}");
    assert_eq!(
        error
            .cause
            .details
            .get("path")
            .and_then(|value| value.as_str()),
        Some(path_text(&destination).as_str())
    );
    assert_eq!(
        error
            .cause
            .details
            .get("phase")
            .and_then(|value| value.as_str()),
        Some("destination_io")
    );
    assert!(error.cause.system.is_some());
    assert_eq!(
        partial(&error).destination_state,
        DestinationState::Unchanged
    );
    assert_eq!(std::fs::read(parent).unwrap(), b"kept");
}

#[tokio::test]
async fn first_collision_keeps_typed_cause_without_counting_an_unwritten_file() {
    let temp = tempfile::tempdir().unwrap();
    let destination = temp.path().join("existing");
    std::fs::write(&destination, b"original").unwrap();
    let mut open = request(&destination, 1);
    open.overwrite = TransferOverwrite::Fail;
    let (accept, writer) = prepare_import(&context(), open).await.unwrap();
    writer
        .begin_root(0, accept.root_plan[0].clone())
        .await
        .unwrap();
    let cause = writer.begin_entry(file(4)).await.unwrap_err();
    let error = completed_failure(&writer, cause).await;
    assert_eq!(error.cause.kind, ErrorKind::Conflict);
    assert_eq!(error.cause.code.as_str(), "transfer_destination_exists");
    assert!(error.cause.message.is_empty());
    assert_eq!(
        error
            .cause
            .details
            .get("path")
            .and_then(|value| value.as_str()),
        Some(path_text(&destination).as_str())
    );
    for alias in [
        "partial",
        "bytes_copied",
        "destination_state",
        "committed_paths",
    ] {
        assert!(
            error.cause.details.get(alias).is_none(),
            "fixed outcome duplicated as {alias}"
        );
    }
    assert_eq!(partial(&error).files, 0);
    assert_eq!(partial(&error).bytes, 0);
    assert_eq!(
        partial(&error).destination_state,
        DestinationState::Unchanged
    );
    assert_eq!(writer.completed().await.unwrap_err(), error);
    assert_eq!(std::fs::read(&destination).unwrap(), b"original");
}

#[tokio::test]
async fn entry_size_is_a_hint_and_entry_end_commits_the_actual_bytes() {
    let temp = tempfile::tempdir().unwrap();
    let shorter = temp.path().join("shorter");
    let (accept, writer) = prepare_import(&context(), request(&shorter, 1))
        .await
        .unwrap();
    writer
        .begin_root(0, accept.root_plan[0].clone())
        .await
        .unwrap();
    writer.begin_entry(file(8)).await.unwrap();
    writer.write_data(b"half".to_vec()).await.unwrap();
    writer.end_entry().await.unwrap();
    let summary = writer.finish().await.unwrap();
    assert_eq!(summary.bytes, 4);
    assert_eq!(summary.files, 1);
    assert_eq!(std::fs::read(shorter).unwrap(), b"half");

    let longer = temp.path().join("longer");
    let (accept, writer) = prepare_import(&context(), request(&longer, 1))
        .await
        .unwrap();
    writer
        .begin_root(0, accept.root_plan[0].clone())
        .await
        .unwrap();
    writer.begin_entry(file(1)).await.unwrap();
    writer.write_data(b"actual bytes".to_vec()).await.unwrap();
    writer.end_entry().await.unwrap();
    let summary = writer.finish().await.unwrap();
    assert_eq!(summary.bytes, 12);
    assert_eq!(std::fs::read(longer).unwrap(), b"actual bytes");
}

#[tokio::test]
async fn invalid_import_sequence_keeps_written_bytes_and_skips_replace_pruning() {
    #[derive(Debug)]
    enum Scenario {
        DataWithoutFile,
        Duplicate,
        EntryWhileOpen,
        EntryForInactiveRoot,
        FinishWhileOpen,
    }

    for (scenario, code, message) in [
        (
            Scenario::DataWithoutFile,
            "bad_request",
            "without a file entry",
        ),
        (
            Scenario::Duplicate,
            "transfer_destination_exists",
            "duplicate transfer entry",
        ),
        (
            Scenario::EntryWhileOpen,
            "bad_request",
            "entry already open",
        ),
        (
            Scenario::EntryForInactiveRoot,
            "bad_request",
            "entry referenced an unknown root",
        ),
        (
            Scenario::FinishWhileOpen,
            "bad_request",
            "during an open entry",
        ),
    ] {
        let temp = tempfile::tempdir().unwrap();
        let destination = temp.path().join("destination");
        std::fs::create_dir(&destination).unwrap();
        let stale = destination.join("stale");
        std::fs::write(&stale, b"keep").unwrap();
        let mut open = request(
            &destination,
            if matches!(scenario, Scenario::EntryForInactiveRoot) {
                2
            } else {
                1
            },
        );
        open.overwrite = TransferOverwrite::Replace;
        open.roots[0].kind = RootKind::Directory;
        let (accept, writer) = prepare_import(&context(), open).await.unwrap();
        writer
            .begin_root(0, accept.root_plan[0].clone())
            .await
            .unwrap();
        let mut entry = file(8);
        entry.rel_path = "payload".into();
        let (error, bytes, files) = match scenario {
            Scenario::DataWithoutFile => {
                let cause = writer.write_data(b"stray".to_vec()).await.unwrap_err();
                (completed_failure(&writer, cause).await, b"".as_slice(), 0)
            }
            Scenario::Duplicate => {
                writer.begin_entry(entry.clone()).await.unwrap();
                writer.write_data(b"complete".to_vec()).await.unwrap();
                writer.end_entry().await.unwrap();
                let cause = writer.begin_entry(entry).await.unwrap_err();
                (
                    completed_failure(&writer, cause).await,
                    b"complete".as_slice(),
                    1,
                )
            }
            Scenario::EntryForInactiveRoot => {
                entry.root_index = 1;
                let cause = writer.begin_entry(entry).await.unwrap_err();
                (completed_failure(&writer, cause).await, b"".as_slice(), 0)
            }
            Scenario::EntryWhileOpen | Scenario::FinishWhileOpen => {
                writer.begin_entry(entry.clone()).await.unwrap();
                writer.write_data(b"half".to_vec()).await.unwrap();
                let failure = if matches!(scenario, Scenario::EntryWhileOpen) {
                    entry.rel_path = "unexpected".into();
                    let cause = writer.begin_entry(entry).await.unwrap_err();
                    completed_failure(&writer, cause).await
                } else {
                    writer.finish().await.unwrap_err()
                };
                (failure, b"half".as_slice(), 0)
            }
        };
        let snapshot = partial(&error);
        assert_eq!(error.cause.code.as_str(), code, "{scenario:?}");
        assert!(
            error.cause.message.contains(message),
            "{scenario:?}: {error}"
        );
        assert_eq!(snapshot.bytes, bytes.len() as u64);
        assert_eq!(snapshot.files, files);
        assert!(snapshot.committed_roots.is_empty());
        let payload = destination.join("payload");
        if bytes.is_empty() {
            assert_eq!(snapshot.destination_state, DestinationState::Unchanged);
            assert!(!payload.exists());
        } else {
            assert_eq!(snapshot.destination_state, DestinationState::Partial);
            assert_eq!(std::fs::read(payload).unwrap(), bytes);
        }
        assert_eq!(writer.completed().await.unwrap_err(), error);
        assert_eq!(std::fs::read(stale).unwrap(), b"keep");
        assert!(!destination.join("unexpected").exists());
    }
}

#[tokio::test]
async fn missing_symlink_target_is_rejected_before_replacing_an_existing_entry() {
    let temp = tempfile::tempdir().unwrap();
    let destination = temp.path().join("existing");
    std::fs::write(&destination, b"keep").unwrap();
    let mut open = request(&destination, 1);
    open.overwrite = TransferOverwrite::Replace;
    open.roots[0].kind = RootKind::Symlink;
    let (accept, writer) = prepare_import(&context(), open).await.unwrap();
    writer
        .begin_root(0, accept.root_plan[0].clone())
        .await
        .unwrap();
    let mut entry = file(0);
    entry.kind = EntryKind::Symlink;
    let cause = writer.begin_entry(entry).await.unwrap_err();
    let error = completed_failure(&writer, cause).await;
    assert_eq!(error.cause.code.as_str(), "bad_request");
    assert!(
        error
            .cause
            .message
            .contains("symlink entry is missing a target")
    );
    assert_eq!(
        partial(&error).destination_state,
        DestinationState::Unchanged
    );
    assert_eq!(partial(&error).bytes, 0);
    assert!(partial(&error).committed_roots.is_empty());
    assert_eq!(writer.completed().await.unwrap_err(), error);
    assert_eq!(std::fs::read(destination).unwrap(), b"keep");
}

#[tokio::test]
async fn plain_archive_budget_counts_across_roots_and_preserves_earlier_commits() {
    for budget in [3, 4] {
        let temp = tempfile::tempdir().unwrap();
        let destination = temp.path().join("destination");
        let first = destination.join("root-0");
        let second = destination.join("root-1");
        let mut context = context();
        context.limits.max_archive_bytes = budget;
        context.limits.max_entry_bytes = 2;
        let (accept, writer) = prepare_import(&context, request(&destination, 2))
            .await
            .unwrap();
        writer
            .begin_root(0, accept.root_plan[0].clone())
            .await
            .unwrap();
        writer.begin_entry(file(2)).await.unwrap();
        writer.write_data(b"ab".to_vec()).await.unwrap();
        writer.end_entry().await.unwrap();
        writer
            .begin_root(1, accept.root_plan[1].clone())
            .await
            .unwrap();
        writer
            .begin_entry(EntryStart {
                root_index: 1,
                ..file(2)
            })
            .await
            .unwrap();
        let result = writer.write_data(b"cd".to_vec()).await;
        assert_eq!(std::fs::read(&first).unwrap(), b"ab");
        if budget == 4 {
            result.unwrap();
            writer.end_entry().await.unwrap();
            let summary = writer.finish().await.unwrap();
            assert_eq!(summary.bytes, 4);
            assert_eq!(
                summary.committed_roots,
                [path_text(&first), path_text(&second)]
            );
            assert_eq!(std::fs::read(second).unwrap(), b"cd");
        } else {
            let error = completed_failure(&writer, result.unwrap_err()).await;
            assert_eq!(error.cause.code.as_str(), "transfer_limit_exceeded");
            assert!(error.cause.message.is_empty());
            assert_eq!(
                error
                    .cause
                    .details
                    .get("limit_resource")
                    .and_then(|value| value.as_str()),
                Some("max_archive_bytes")
            );
            assert_eq!(partial(&error).bytes, 2);
            assert_eq!(partial(&error).files, 1);
            assert_eq!(partial(&error).destination_state, DestinationState::Partial);
            assert_eq!(partial(&error).committed_roots, [path_text(&first)]);
            assert_eq!(writer.completed().await.unwrap_err(), error);
            assert_eq!(std::fs::read(second).unwrap(), b"");
        }
    }
}

#[cfg(unix)]
#[tokio::test]
async fn unrelated_destination_entries_do_not_count_against_the_transfer_limit() {
    for overwrite in [TransferOverwrite::Merge, TransferOverwrite::Replace] {
        let temp = tempfile::tempdir().unwrap();
        let destination = temp.path().join("destination");
        std::fs::create_dir(&destination).unwrap();
        let existing = destination.join("existing");
        std::fs::write(&existing, b"old").unwrap();
        for name in ["sibling-a", "sibling-b"] {
            std::fs::write(destination.join(name), b"keep").unwrap();
        }
        let mut context = context();
        context.limits.max_entries = 2;
        let mut open = request(&destination, 1);
        open.roots[0].kind = RootKind::Directory;
        open.overwrite = overwrite;
        let (accept, writer) = prepare_import(&context, open).await.unwrap();
        writer
            .begin_root(0, accept.root_plan[0].clone())
            .await
            .unwrap();
        writer
            .begin_entry(EntryStart {
                kind: EntryKind::Directory,
                ..file(0)
            })
            .await
            .unwrap();
        writer.end_entry().await.unwrap();
        writer
            .begin_entry(EntryStart {
                rel_path: "existing".into(),
                ..file(3)
            })
            .await
            .unwrap();
        writer.write_data(b"new".to_vec()).await.unwrap();
        writer.end_entry().await.unwrap();
        assert_eq!(writer.finish().await.unwrap().entries, 2);
        assert_eq!(std::fs::read(existing).unwrap(), b"new");
        for name in ["sibling-a", "sibling-b"] {
            assert_eq!(
                destination.join(name).exists(),
                overwrite == TransferOverwrite::Merge
            );
        }
    }
}

#[cfg(target_os = "linux")]
#[tokio::test]
async fn destination_write_failure_never_commits_a_file_or_publishes_success() {
    // /dev/full opens normally and rejects writes with ENOSPC. Using the
    // device exercises the real File::write failure without filling a disk.
    let destination = std::path::Path::new("/dev/full");
    let (accept, writer) = prepare_import(&context(), request(destination, 1))
        .await
        .unwrap();
    writer
        .begin_root(0, accept.root_plan[0].clone())
        .await
        .unwrap();
    writer.begin_entry(file(4)).await.unwrap();
    let cause = writer.write_data(b"full".to_vec()).await.unwrap_err();
    let error = completed_failure(&writer, cause).await;
    assert_eq!(error.cause.kind, ErrorKind::Internal);
    assert_eq!(partial(&error).entries, 0);
    assert_eq!(partial(&error).files, 0);
    assert_eq!(partial(&error).bytes, 0);
    assert!(partial(&error).committed_roots.is_empty());
    assert_eq!(writer.completed().await.unwrap_err(), error);
    assert_eq!(writer.end_entry().await.unwrap_err(), error.cause.clone());
    assert_eq!(writer.finish().await.unwrap_err(), error);
}

#[tokio::test]
async fn finish_failure_returns_its_snapshot_without_a_second_abort() {
    let temp = tempfile::tempdir().unwrap();
    let destination = temp.path().join("roots");
    let (accept, writer) = prepare_import(&context(), request(&destination, 2))
        .await
        .unwrap();
    writer
        .begin_root(0, accept.root_plan[0].clone())
        .await
        .unwrap();
    writer.begin_entry(file(4)).await.unwrap();
    writer.write_data(b"done".to_vec()).await.unwrap();
    writer.end_entry().await.unwrap();
    let error = writer.finish().await.unwrap_err();
    assert_eq!(error.cause.code.as_str(), "bad_request");
    assert_eq!(partial(&error).files, 1);
    assert_eq!(partial(&error).bytes, 4);
    assert_eq!(writer.completed().await.unwrap_err(), error);
    assert!(!destination.join("root-1").exists());
}

#[tokio::test]
async fn cancellation_owns_worker_exit_and_prevents_later_entry_creation() {
    let temp = tempfile::tempdir().unwrap();
    let destination = temp.path().join("missing-parent/target");
    let (accept, writer) = prepare_import(&context(), request(&destination, 1))
        .await
        .unwrap();
    assert!(
        !destination.parent().unwrap().exists(),
        "prepare must not create parents"
    );
    writer
        .begin_root(0, accept.root_plan[0].clone())
        .await
        .unwrap();
    let error = writer.cancel().await.unwrap_err();
    assert_eq!(
        partial(&error).destination_state,
        DestinationState::Unchanged
    );
    assert!(!destination.parent().unwrap().exists());
}

#[tokio::test]
async fn cancelled_import_reports_the_written_prefix_and_can_retry() {
    let temp = tempfile::tempdir().unwrap();
    let destination = temp.path().join("destination");
    let open = request(&destination, 1);
    let (accept, writer) = prepare_import(&context(), open.clone()).await.unwrap();
    writer
        .begin_root(0, accept.root_plan[0].clone())
        .await
        .unwrap();
    writer.begin_entry(file(6)).await.unwrap();
    writer.write_data(b"pre".to_vec()).await.unwrap();
    let error = tokio::time::timeout(std::time::Duration::from_secs(5), writer.cancel())
        .await
        .unwrap()
        .unwrap_err();
    assert_eq!(error.cause.code.as_str(), "transfer_failed");
    assert!(error.cause.message.contains("cancelled"));
    assert_eq!(partial(&error).destination_state, DestinationState::Partial);
    assert_eq!(partial(&error).bytes, 3);
    assert!(partial(&error).committed_roots.is_empty());
    assert_eq!(std::fs::read(&destination).unwrap(), b"pre");

    let (accept, retry) = prepare_import(&context(), open).await.unwrap();
    retry
        .begin_root(0, accept.root_plan[0].clone())
        .await
        .unwrap();
    retry.begin_entry(file(4)).await.unwrap();
    retry.write_data(b"done".to_vec()).await.unwrap();
    retry.end_entry().await.unwrap();
    assert_eq!(retry.finish().await.unwrap().committed_roots.len(), 1);
    assert_eq!(std::fs::read(destination).unwrap(), b"done");
}

#[tokio::test]
#[cfg(windows)]
async fn windows_import_rejects_device_and_aliased_names_without_overwriting() {
    let temp = tempfile::tempdir().unwrap();
    let destination = temp.path().join("destination");
    std::fs::create_dir(&destination).unwrap();
    let existing = destination.join("MixedCase.txt");
    std::fs::write(&existing, b"sentinel").unwrap();
    for name in ["NUL.txt", "COM1.bin", "bad.", "bad "] {
        let mut open = request(&destination, 2);
        open.roots[0].name = name.into();
        let Err(error) = prepare_import(&context(), open).await else {
            panic!("Windows accepted the destination name {name:?}");
        };
        assert_eq!(
            error.cause.code.as_str(),
            "transfer_destination_unsupported"
        );
        assert_eq!(
            partial(&error).destination_state,
            DestinationState::Unchanged
        );
    }
    let mut open = request(&destination, 2);
    open.roots[0].name = "MixedCase.txt".into();
    open.roots[1].name = "mixedcase.TXT".into();
    let Err(error) = prepare_import(&context(), open).await else {
        panic!("Windows accepted two roots for the same entry");
    };
    assert_eq!(error.cause.code.as_str(), "transfer_destination_exists");
    assert_eq!(
        partial(&error).destination_state,
        DestinationState::Unchanged
    );
    assert_eq!(std::fs::read(existing).unwrap(), b"sentinel");
    assert_eq!(std::fs::read_dir(destination).unwrap().count(), 1);
}

#[tokio::test]
async fn transfer_sandbox_denies_destination_roots_and_source_entries() {
    use remote_exec_host::sandbox::compile_filesystem_sandbox;
    use remote_exec_host::transfer::stream::{ExportEvent, prepare_export, stream_export};
    use remote_exec_proto::rpc::RpcErrorCode;
    use remote_exec_proto::sandbox::FilesystemSandbox;
    use remote_exec_proto::transfer::TransferSymlinkMode;

    let temp = tempfile::tempdir().unwrap();
    let parent = temp.path().join("tree");
    std::fs::create_dir(&parent).unwrap();
    let denied = parent.join("denied");
    std::fs::write(&denied, b"sentinel").unwrap();
    let mut sandbox = FilesystemSandbox::default();
    sandbox.read.deny.push(path_text(&denied));
    sandbox.write.deny.push(path_text(&denied));
    let mut context = context();
    context.sandbox = Some(compile_filesystem_sandbox(&sandbox).unwrap());

    let mut open = request(&denied, 1);
    open.overwrite = TransferOverwrite::Replace;
    let Err(error) = prepare_import(&context, open).await else {
        panic!("sandbox allowed import over the sentinel");
    };
    assert_eq!(error.cause.code.as_str(), "sandbox_denied");
    assert_eq!(
        partial(&error).destination_state,
        DestinationState::Unchanged
    );
    assert_eq!(std::fs::read(&denied).unwrap(), b"sentinel");

    let prepare = |path: &std::path::Path| {
        prepare_export(
            &context,
            vec![path_text(path)],
            TransferSymlinkMode::Preserve,
            Vec::new(),
        )
    };
    let Err(error) = prepare(&denied).await else {
        panic!("sandbox allowed a denied source root");
    };
    assert_eq!(error.code(), RpcErrorCode::SandboxDenied);
    let prepared = prepare(&parent).await.unwrap();
    let mut stream = stream_export(prepared, vec!["tree".into()], TransferCompression::None);
    let error = loop {
        match stream.recv().await.expect("export terminal result") {
            Ok(ExportEvent::RootStart { .. } | ExportEvent::EntryEnd) => {}
            Ok(ExportEvent::EntryStart(entry)) => assert_eq!(entry.kind, EntryKind::Directory),
            Err(error) => break error,
            _ => panic!("sandbox allowed data or successful completion"),
        }
    };
    assert_eq!(error.code(), RpcErrorCode::SandboxDenied);
    assert!(stream.recv().await.is_none());
}

#[tokio::test]
async fn create_parent_false_keeps_placement_and_result_semantics() {
    let temp = tempfile::tempdir().unwrap();
    let destination = temp.path().join("missing/target");
    let mut missing = request(&destination, 1);
    missing.create_parent = false;
    let error = match prepare_import(&context(), missing).await {
        Ok(_) => panic!("missing outer parent must be rejected"),
        Err(error) => error,
    };
    assert_eq!(error.cause.code.as_str(), "transfer_parent_missing");
    assert_eq!(
        partial(&error).destination_state,
        DestinationState::Unchanged
    );
    assert!(!destination.parent().unwrap().exists());

    for (mode, existed, expected_mode) in [
        (TransferMode::Exact, false, TransferMode::Exact),
        (
            TransferMode::IntoDirectory,
            false,
            TransferMode::IntoDirectory,
        ),
        (TransferMode::Auto, false, TransferMode::Exact),
        (TransferMode::Auto, true, TransferMode::IntoDirectory),
    ] {
        let case = tempfile::tempdir().unwrap();
        let destination = case.path().join("destination");
        if existed {
            std::fs::create_dir(&destination).unwrap();
        }
        let mut open = request(&destination, 1);
        open.mode = mode;
        open.create_parent = false;
        open.roots[0].kind = RootKind::Directory;
        let (accept, writer) = prepare_import(&context(), open).await.unwrap();
        assert_eq!(accept.destination_mode, expected_mode);
        writer
            .begin_root(0, accept.root_plan[0].clone())
            .await
            .unwrap();
        let mut directory = file(0);
        directory.kind = EntryKind::Directory;
        writer.begin_entry(directory).await.unwrap();
        writer.end_entry().await.unwrap();
        let mut child = file(4);
        child.rel_path = "nested/child".into();
        writer.begin_entry(child).await.unwrap();
        writer.write_data(b"done".to_vec()).await.unwrap();
        writer.end_entry().await.unwrap();
        let complete = writer.finish().await.unwrap();
        assert_eq!(
            complete.destination_state,
            if existed {
                remote_exec_proto::wire_contract::DestinationState::Merged
            } else {
                remote_exec_proto::wire_contract::DestinationState::Created
            }
        );
        let root = if expected_mode == TransferMode::IntoDirectory {
            destination.join("root-0")
        } else {
            destination
        };
        assert_eq!(std::fs::read(root.join("nested/child")).unwrap(), b"done");
        assert_eq!(complete.committed_roots, vec![path_text(&root)]);
    }
}

#[tokio::test]
async fn root_start_remains_unique_when_no_entry_has_been_written() {
    let temp = tempfile::tempdir().unwrap();
    let destination = temp.path().join("destination");
    let (accept, writer) = prepare_import(&context(), request(&destination, 1))
        .await
        .unwrap();
    writer
        .begin_root(0, accept.root_plan[0].clone())
        .await
        .unwrap();
    let cause = writer
        .begin_root(0, accept.root_plan[0].clone())
        .await
        .unwrap_err();
    let error = completed_failure(&writer, cause).await;
    assert_eq!(error.cause.code.as_str(), "bad_request");
    assert_eq!(
        partial(&error).destination_state,
        DestinationState::Unchanged
    );
    assert_eq!(writer.completed().await.unwrap_err(), error);
    assert!(!destination.exists());
}

#[cfg(unix)]
#[tokio::test]
async fn root_alias_created_after_prepare_is_rejected_before_overwriting_an_earlier_root() {
    let temp = tempfile::tempdir().unwrap();
    let destination = temp.path().join("destination");
    let (accept, writer) = prepare_import(&context(), request(&destination, 2))
        .await
        .unwrap();
    writer
        .begin_root(0, accept.root_plan[0].clone())
        .await
        .unwrap();
    writer.begin_entry(file(4)).await.unwrap();
    writer.write_data(b"done".to_vec()).await.unwrap();
    writer.end_entry().await.unwrap();
    let first = destination.join("root-0");
    let second = destination.join("root-1");
    std::fs::hard_link(&first, &second).unwrap();
    let cause = writer
        .begin_root(1, accept.root_plan[1].clone())
        .await
        .unwrap_err();
    let error = completed_failure(&writer, cause).await;
    assert_eq!(error.cause.code.as_str(), "transfer_destination_exists");
    assert_eq!(partial(&error).bytes, 4);
    assert_eq!(partial(&error).files, 1);
    assert_eq!(partial(&error).destination_state, DestinationState::Partial);
    assert_eq!(partial(&error).committed_roots, Vec::<String>::new());
    assert_eq!(writer.completed().await.unwrap_err(), error);
    assert_eq!(std::fs::read(first).unwrap(), b"done");
    assert_eq!(std::fs::read(second).unwrap(), b"done");
}

#[tokio::test]
async fn foreign_endpoint_root_locations_are_not_interpreted_on_the_destination() {
    let temp = tempfile::tempdir().unwrap();
    let destination = temp.path().join("destination");
    let mut open = request(&destination, 1);
    // On the foreign machine the source happens to have exactly this spelling.
    open.roots[0].source_path = Some(path_text(&destination));
    let (accept, writer) = prepare_import(&context(), open).await.unwrap();
    writer
        .begin_root(0, accept.root_plan[0].clone())
        .await
        .unwrap();
    writer.begin_entry(file(4)).await.unwrap();
    writer.write_data(b"done".to_vec()).await.unwrap();
    writer.end_entry().await.unwrap();
    assert_eq!(writer.finish().await.unwrap().bytes, 4);
    assert_eq!(std::fs::read(destination).unwrap(), b"done");
}

#[cfg(unix)]
#[tokio::test]
async fn same_instance_root_hardlink_is_rejected_before_truncation() {
    let temp = tempfile::tempdir().unwrap();
    let source = temp.path().join("source");
    let destination = temp.path().join("alias");
    std::fs::write(&source, b"original").unwrap();
    std::fs::hard_link(&source, &destination).unwrap();
    let mut open = request(&destination, 1);
    open.source_endpoint_id = "host-tests/instance".into();
    open.roots[0].source_path = Some(path_text(&source));
    let error = match prepare_import(&context(), open).await {
        Err(error) => error,
        Ok(_) => panic!("a same-instance root hardlink must not be accepted"),
    };
    assert_eq!(error.cause.kind, ErrorKind::Conflict);
    assert_eq!(
        partial(&error).destination_state,
        DestinationState::Unchanged
    );
    assert_eq!(std::fs::read(source).unwrap(), b"original");
}

#[cfg(unix)]
#[tokio::test]
async fn directory_permissions_are_finalized_before_a_root_is_committed() {
    use std::os::unix::fs::PermissionsExt;
    let temp = tempfile::tempdir().unwrap();
    let destination = temp.path().join("destination");
    let (accept, writer) = prepare_import(&context(), request(&destination, 1))
        .await
        .unwrap();
    writer
        .begin_root(0, accept.root_plan[0].clone())
        .await
        .unwrap();
    let mut directory = file(0);
    directory.kind = EntryKind::Directory;
    directory.mode = Some(0o555);
    writer.begin_entry(directory).await.unwrap();
    writer.end_entry().await.unwrap();
    assert_ne!(
        std::fs::metadata(&destination)
            .unwrap()
            .permissions()
            .mode()
            & 0o200,
        0
    );
    let mut child = file(4);
    child.rel_path = "child".into();
    writer.begin_entry(child).await.unwrap();
    writer.write_data(b"done".to_vec()).await.unwrap();
    writer.end_entry().await.unwrap();
    let summary = writer.finish().await.unwrap();
    assert_eq!(summary.directories, 1);
    assert_eq!(summary.files, 1);
    assert_eq!(summary.committed_roots, vec![path_text(&destination)]);
    let mode = std::fs::metadata(&destination)
        .unwrap()
        .permissions()
        .mode()
        & 0o777;
    std::fs::set_permissions(&destination, std::fs::Permissions::from_mode(0o755)).unwrap();
    assert_eq!(mode, 0o555);
    assert_eq!(std::fs::read(destination.join("child")).unwrap(), b"done");
}

#[cfg(unix)]
#[tokio::test]
async fn directory_finalize_failure_retains_earlier_commits_and_completed_file_bytes() {
    let temp = tempfile::tempdir().unwrap();
    let destination = temp.path().join("destination");
    let mut open = request(&destination, 2);
    open.roots[1].kind = RootKind::Directory;
    let (accept, writer) = prepare_import(&context(), open).await.unwrap();
    writer
        .begin_root(0, accept.root_plan[0].clone())
        .await
        .unwrap();
    writer.begin_entry(file(4)).await.unwrap();
    writer.write_data(b"done".to_vec()).await.unwrap();
    writer.end_entry().await.unwrap();

    writer
        .begin_root(1, accept.root_plan[1].clone())
        .await
        .unwrap();
    let mut directory = file(0);
    directory.root_index = 1;
    directory.kind = EntryKind::Directory;
    writer.begin_entry(directory.clone()).await.unwrap();
    writer.end_entry().await.unwrap();
    let mut child = file(4);
    child.root_index = 1;
    child.rel_path = "child".into();
    writer.begin_entry(child).await.unwrap();
    writer.write_data(b"kept".to_vec()).await.unwrap();
    writer.end_entry().await.unwrap();

    directory.rel_path = "removed-before-finalize".into();
    directory.mode = Some(0o555);
    writer.begin_entry(directory).await.unwrap();
    writer.end_entry().await.unwrap();
    // Directory modes are applied at root commit. Removing an accepted empty
    // directory forces a real metadata failure without permission assumptions.
    let first = destination.join("root-0");
    let second = destination.join("root-1");
    std::fs::remove_dir(second.join("removed-before-finalize")).unwrap();
    let error = writer.finish().await.unwrap_err();
    assert_eq!(error.cause.kind, ErrorKind::Internal);
    assert_eq!(partial(&error).files, 2);
    assert_eq!(partial(&error).directories, 0);
    assert_eq!(partial(&error).entries, 2);
    assert_eq!(partial(&error).bytes, 8);
    assert_eq!(partial(&error).destination_state, DestinationState::Partial);
    assert_eq!(partial(&error).committed_roots, vec![path_text(&first)]);
    assert_eq!(writer.completed().await.unwrap_err(), error);
    assert_eq!(std::fs::read(first).unwrap(), b"done");
    assert_eq!(std::fs::read(second.join("child")).unwrap(), b"kept");
}

#[tokio::test]
async fn compressed_expansion_obeys_byte_and_chunk_budgets_before_writing() {
    for budget in [
        1,
        32 * 1024,
        remote_exec_proto::transfer::TRANSFER_CHUNK_BYTES as u64 + 1,
    ] {
        let temp = tempfile::tempdir().unwrap();
        let destination = temp.path().join("expansion");
        let mut context = context();
        context.limits.max_archive_bytes = budget;
        context.limits.max_entry_bytes = budget;
        let mut open = request(&destination, 1);
        open.compression = TransferCompression::Zstd;
        let (accept, writer) = prepare_import(&context, open).await.unwrap();
        writer
            .begin_root(0, accept.root_plan[0].clone())
            .await
            .unwrap();
        writer.begin_entry(file(budget)).await.unwrap();
        let compressed = zstd::stream::encode_all(&vec![b'x'; 16 * 1024 * 1024][..], 3).unwrap();
        let cause = writer.write_data(compressed).await.unwrap_err();
        let error = completed_failure(&writer, cause).await;
        assert_eq!(error.cause.kind, ErrorKind::ResourceExhausted);
        assert_eq!(partial(&error).bytes, 0);
        assert_eq!(std::fs::metadata(destination).unwrap().len(), 0);
    }
}

#[tokio::test]
async fn compressed_payload_rejects_truncation_and_trailing_garbage_before_writing() {
    let frame = zstd::bulk::compress(b"complete payload", 3).unwrap();
    let mut trailing = frame.clone();
    trailing.extend_from_slice(b"invalid trailing frame");
    for compressed in [frame[..frame.len() - 1].to_vec(), trailing] {
        let temp = tempfile::tempdir().unwrap();
        let destination = temp.path().join("invalid-compression");
        let mut open = request(&destination, 1);
        open.compression = TransferCompression::Zstd;
        let (accept, writer) = prepare_import(&context(), open).await.unwrap();
        writer
            .begin_root(0, accept.root_plan[0].clone())
            .await
            .unwrap();
        writer.begin_entry(file(16)).await.unwrap();
        let cause = writer.write_data(compressed).await.unwrap_err();
        let error = completed_failure(&writer, cause).await;
        assert_eq!(error.cause.kind, ErrorKind::InvalidInput);
        assert_eq!(error.cause.code.as_str(), "bad_request");
        assert_eq!(partial(&error).bytes, 0);
        assert_eq!(std::fs::metadata(destination).unwrap().len(), 0);
    }
}

#[tokio::test]
async fn compressed_payload_resets_between_messages() {
    let temp = tempfile::tempdir().unwrap();
    let destination = temp.path().join("frames");
    let mut open = request(&destination, 1);
    open.compression = TransferCompression::Zstd;
    let (accept, writer) = prepare_import(&context(), open).await.unwrap();
    writer
        .begin_root(0, accept.root_plan[0].clone())
        .await
        .unwrap();
    writer.begin_entry(file(11)).await.unwrap();
    writer
        .write_data(zstd::bulk::compress(b"first part", 3).unwrap())
        .await
        .unwrap();
    writer
        .write_data(zstd::bulk::compress(b"!", 3).unwrap())
        .await
        .unwrap();
    writer.end_entry().await.unwrap();
    assert_eq!(writer.finish().await.unwrap().bytes, 11);
    assert_eq!(std::fs::read(destination).unwrap(), b"first part!");
}

#[tokio::test]
async fn entry_limits_accumulate_across_roots_including_empty_files() {
    let temp = tempfile::tempdir().unwrap();
    let mut context = context();
    context.limits.max_entries = 2;
    let (accept, writer) = prepare_import(&context, request(&temp.path().join("dest"), 2))
        .await
        .unwrap();
    for index in 0..2 {
        writer
            .begin_root(index, accept.root_plan[index as usize].clone())
            .await
            .unwrap();
        let mut entry = file(0);
        entry.root_index = index;
        writer.begin_entry(entry).await.unwrap();
        writer.end_entry().await.unwrap();
    }
    let mut extra = file(0);
    extra.root_index = 1;
    extra.rel_path = "extra".into();
    let cause = writer.begin_entry(extra).await.unwrap_err();
    let error = completed_failure(&writer, cause).await;
    assert_eq!(error.cause.kind, ErrorKind::ResourceExhausted);
    assert_eq!(partial(&error).files, 2);
    assert_eq!(partial(&error).bytes, 0);
}

#[tokio::test]
async fn relative_path_limit_counts_utf8_bytes_and_rejects_before_mutation() {
    let temp = tempfile::tempdir().unwrap();
    let mut context = context();
    context.limits.max_path_bytes = 6;
    let (accept, writer) = prepare_import(&context, request(&temp.path().join("dest"), 1))
        .await
        .unwrap();
    writer
        .begin_root(0, accept.root_plan[0].clone())
        .await
        .unwrap();
    let mut entry = file(0);
    entry.rel_path = "中文x".into();
    let cause = writer.begin_entry(entry).await.unwrap_err();
    let error = completed_failure(&writer, cause).await;
    assert_eq!(error.cause.kind, ErrorKind::ResourceExhausted);
    assert_eq!(
        partial(&error).destination_state,
        DestinationState::Unchanged
    );
    assert!(!temp.path().join("dest").exists());
}

#[tokio::test]
async fn export_checks_root_count_and_each_byte_budget() {
    use remote_exec_host::transfer::stream::{ExportEvent, prepare_export, stream_export};
    use remote_exec_proto::rpc::RpcErrorCode;
    use remote_exec_proto::transfer::TransferSymlinkMode;

    let temp = tempfile::tempdir().unwrap();
    let names = ["first", "second"];
    let sources: Vec<_> = names
        .iter()
        .map(|name| {
            let path = temp.path().join(name);
            std::fs::write(&path, b"ab").unwrap();
            path_text(&path)
        })
        .collect();
    for (roots, entry, archive, expected_bytes, exceeded) in [
        (1, 2, 4, 0, Some("max_entries")),
        (2, 1, 4, 0, Some("max_entry_bytes")),
        (2, 2, 3, 2, Some("max_archive_bytes")),
        (2, 2, 4, 4, None),
    ] {
        let mut context = context();
        context.limits.max_entries = roots;
        context.limits.max_entry_bytes = entry;
        context.limits.max_archive_bytes = archive;
        let prepared = prepare_export(
            &context,
            sources.clone(),
            TransferSymlinkMode::Preserve,
            Vec::new(),
        )
        .await;
        if roots == 1 {
            let Err(error) = prepared else {
                panic!("too many roots were prepared");
            };
            assert_eq!(error.code(), RpcErrorCode::TransferLimitExceeded);
            let error: remote_exec_proto::error::Error = error.into();
            assert_eq!(
                error.details.get("limit_resource").and_then(|v| v.as_str()),
                exceeded
            );
            continue;
        }
        let prepared = prepared.unwrap();
        assert_eq!(prepared.roots.len(), 2);
        let mut stream = stream_export(
            prepared,
            names.into_iter().map(str::to_string).collect(),
            TransferCompression::None,
        );
        let mut streamed = 0;
        loop {
            match stream.recv().await.expect("export terminal result") {
                Ok(ExportEvent::Data(data)) => streamed += data.len(),
                Ok(ExportEvent::Complete {
                    entries,
                    bytes,
                    warnings,
                }) => {
                    assert_eq!(exceeded, None);
                    assert_eq!(entries, 2);
                    assert_eq!(bytes, 4);
                    assert!(warnings.is_empty());
                    break;
                }
                Err(error) => {
                    assert_eq!(error.code(), RpcErrorCode::TransferLimitExceeded);
                    let error: remote_exec_proto::error::Error = error.into();
                    assert_eq!(
                        error.details.get("limit_resource").and_then(|v| v.as_str()),
                        exceeded
                    );
                    break;
                }
                Ok(_) => {}
            }
        }
        assert_eq!(streamed, expected_bytes);
        assert!(stream.recv().await.is_none());
    }
}

#[cfg(unix)]
#[tokio::test]
async fn export_follow_rejects_a_fifo_link_root_and_warns_for_a_fifo_link_child() {
    use remote_exec_host::transfer::stream::{ExportEvent, prepare_export, stream_export};
    use remote_exec_proto::rpc::RpcErrorCode;
    use remote_exec_proto::transfer::TransferSymlinkMode;

    let temp = tempfile::tempdir().unwrap();
    let fifo = temp.path().join("fifo");
    nix::unistd::mkfifo(&fifo, nix::sys::stat::Mode::S_IRUSR).unwrap();
    let tree = temp.path().join("tree");
    std::fs::create_dir(&tree).unwrap();
    let link = tree.join("link");
    std::os::unix::fs::symlink(&fifo, &link).unwrap();

    for mode in [TransferSymlinkMode::Follow, TransferSymlinkMode::Skip] {
        let Err(error) = prepare_export(&context(), vec![path_text(&fifo)], mode, Vec::new()).await
        else {
            panic!("a FIFO cannot be a source root");
        };
        assert_eq!(error.code(), RpcErrorCode::TransferSourceUnsupported);
    }

    let Err(error) = prepare_export(
        &context(),
        vec![path_text(&link)],
        TransferSymlinkMode::Follow,
        Vec::new(),
    )
    .await
    else {
        panic!("a FIFO referent cannot be a source root");
    };
    assert_eq!(error.code(), RpcErrorCode::TransferSourceUnsupported);

    let child_fifo = tree.join("child-fifo");
    nix::unistd::mkfifo(&child_fifo, nix::sys::stat::Mode::S_IRUSR).unwrap();
    let prepared = prepare_export(
        &context(),
        vec![path_text(&tree)],
        TransferSymlinkMode::Follow,
        Vec::new(),
    )
    .await
    .unwrap();
    let mut stream = stream_export(prepared, vec!["tree".into()], TransferCompression::None);
    while let Some(event) = stream.recv().await {
        match event.unwrap() {
            ExportEvent::EntryStart(entry) => assert_eq!(entry.kind, EntryKind::Directory),
            ExportEvent::Complete {
                entries,
                bytes,
                warnings,
            } => {
                assert_eq!(entries, 1);
                assert_eq!(bytes, 0);
                assert_eq!(warnings.len(), 2);
                assert!(
                    warnings
                        .iter()
                        .all(|warning| warning.code == "transfer_skipped_unsupported_entry")
                );
                for path in ["link", "child-fifo"] {
                    assert!(
                        warnings
                            .iter()
                            .any(|warning| warning.message.contains(path))
                    );
                }
                assert!(stream.recv().await.is_none());
                return;
            }
            ExportEvent::Data(_) => panic!("a FIFO referent cannot produce transfer data"),
            _ => {}
        }
    }
    panic!("export ended without a completion result");
}

#[tokio::test]
async fn owned_export_keeps_tiny_files_and_tail_allocations_small() {
    use remote_exec_host::transfer::stream::{ExportEvent, prepare_export, stream_export};
    use remote_exec_proto::transfer::{TRANSFER_CHUNK_BYTES, TransferSymlinkMode};

    let temp = tempfile::tempdir().unwrap();
    for size in [17, TRANSFER_CHUNK_BYTES + 17] {
        let source = temp.path().join("source");
        std::fs::write(&source, vec![b'x'; size]).unwrap();
        let prepared = prepare_export(
            &context(),
            vec![path_text(&source)],
            TransferSymlinkMode::Preserve,
            Vec::new(),
        )
        .await
        .unwrap();
        let mut stream = stream_export(prepared, vec!["source".into()], TransferCompression::None);
        let mut total = 0;
        while let Some(event) = stream.recv().await {
            if let ExportEvent::Data(bytes) = event.unwrap() {
                assert!(bytes.capacity() <= (size - total).clamp(8, TRANSFER_CHUNK_BYTES));
                total += bytes.len();
            }
        }
        assert_eq!(total, size);
        stream.stop().await;
    }
}

#[tokio::test]
async fn closing_an_export_with_backpressure_waits_for_its_producer_and_file_handle() {
    use remote_exec_host::transfer::stream::{prepare_export, stream_export};
    use remote_exec_proto::transfer::TransferSymlinkMode;
    let temp = tempfile::tempdir().unwrap();
    let source = temp.path().join("source");
    std::fs::write(&source, vec![b'x'; 2 * 1024 * 1024]).unwrap();
    let prepared = prepare_export(
        &context(),
        vec![path_text(&source)],
        TransferSymlinkMode::Preserve,
        Vec::new(),
    )
    .await
    .unwrap();
    let mut stream = stream_export(prepared, vec!["source".into()], TransferCompression::None);
    assert!(stream.recv().await.unwrap().is_ok());
    assert!(stream.recv().await.unwrap().is_ok());
    tokio::time::timeout(std::time::Duration::from_secs(5), stream.stop())
        .await
        .unwrap();
    // On Windows this also verifies that the producer closed its open file.
    temp.close().unwrap();
}

#[tokio::test]
async fn source_size_changes_during_streaming_are_copied_and_reported_as_warnings() {
    use remote_exec_host::transfer::stream::{ExportEvent, prepare_export, stream_export};
    use remote_exec_proto::transfer::{TRANSFER_CHUNK_BYTES, TransferSymlinkMode};

    for grow in [false, true] {
        let temp = tempfile::tempdir().unwrap();
        let source = temp.path().join("source");
        let destination = temp.path().join("destination");
        let source_file = std::fs::File::create(&source).unwrap();
        // The producer queues at most eight events. The first data message
        // proves the file is open, and the remaining chunks keep it streaming.
        let declared = 32 * TRANSFER_CHUNK_BYTES as u64;
        source_file.set_len(declared).unwrap();
        let prepared = prepare_export(
            &context(),
            vec![path_text(&source)],
            TransferSymlinkMode::Preserve,
            Vec::new(),
        )
        .await
        .unwrap();
        let mut open = request(&destination, 1);
        open.roots = prepared.roots.clone();
        let (accept, writer) = prepare_import(&context(), open).await.unwrap();
        let mut stream = stream_export(prepared, accept.root_plan, TransferCompression::None);

        let (transferred, warnings) =
            tokio::time::timeout(std::time::Duration::from_secs(10), async {
                let mut started_data = false;
                let mut transferred = 0u64;
                loop {
                    match stream.recv().await.unwrap().unwrap() {
                        ExportEvent::RootStart { root_index, name } => {
                            writer.begin_root(root_index, name).await.unwrap();
                        }
                        ExportEvent::EntryStart(entry) => {
                            assert_eq!(entry.size, declared);
                            writer.begin_entry(entry).await.unwrap();
                        }
                        ExportEvent::Data(bytes) => {
                            if !started_data {
                                source_file
                                    .set_len(if grow { declared + 1 } else { 0 })
                                    .unwrap();
                                started_data = true;
                            }
                            transferred += bytes.len() as u64;
                            writer.write_data(bytes).await.unwrap();
                        }
                        ExportEvent::EntryEnd => writer.end_entry().await.unwrap(),
                        ExportEvent::Complete { warnings, .. } => {
                            break (transferred, warnings);
                        }
                    }
                }
            })
            .await
            .expect("source and destination workers must finish after the source size changes");
        let summary = writer.finish().await.unwrap();
        assert_eq!(summary.bytes, transferred);
        assert_eq!(summary.files, 1);
        assert_eq!(std::fs::metadata(&destination).unwrap().len(), transferred);
        assert_eq!(
            std::fs::read(&destination).unwrap().len() as u64,
            transferred
        );
        assert_eq!(warnings.len(), 1);
        assert_eq!(warnings[0].code, "transfer_source_size_changed");
        assert!(
            warnings[0]
                .message
                .contains(&format!("reported {declared} bytes"))
        );
        assert!(
            warnings[0]
                .message
                .contains(&format!("transferred {transferred} bytes"))
        );
        if grow {
            assert_eq!(transferred, declared + 1);
        } else {
            assert!((1..declared).contains(&transferred));
        }
    }
}

#[tokio::test]
async fn disappearing_export_source_reports_failure_without_a_success_terminal() {
    use remote_exec_host::transfer::stream::{ExportEvent, prepare_export, stream_export};
    use remote_exec_proto::rpc::RpcErrorCode;
    use remote_exec_proto::transfer::TransferSymlinkMode;

    let temp = tempfile::tempdir().unwrap();
    let source = temp.path().join("source");
    std::fs::write(&source, b"prepared but not yet streamed").unwrap();
    let prepared = prepare_export(
        &context(),
        vec![path_text(&source)],
        TransferSymlinkMode::Preserve,
        Vec::new(),
    )
    .await
    .unwrap();
    std::fs::remove_file(&source).unwrap();
    let mut stream = stream_export(prepared, vec!["source".into()], TransferCompression::None);
    assert!(matches!(
        stream.recv().await.unwrap().unwrap(),
        ExportEvent::RootStart { root_index: 0, .. }
    ));
    let error = match stream.recv().await.unwrap() {
        Err(error) => error,
        Ok(_) => panic!("a removed source must fail before streaming an entry"),
    };
    assert_eq!(error.code(), RpcErrorCode::TransferSourceMissing);
    assert!(stream.recv().await.is_none());
    tokio::time::timeout(std::time::Duration::from_secs(5), stream.stop())
        .await
        .unwrap();
    temp.close().unwrap();
}

#[cfg(unix)]
#[tokio::test]
async fn export_read_failure_after_prepare_is_a_typed_source_error() {
    use remote_exec_host::transfer::stream::{ExportEvent, prepare_export, stream_export};
    use remote_exec_proto::rpc::RpcErrorCode;
    use remote_exec_proto::transfer::TransferSymlinkMode;
    use std::os::unix::fs::PermissionsExt;

    let temp = tempfile::tempdir().unwrap();
    let source = temp.path().join("source");
    std::fs::write(&source, b"prepared but unreadable").unwrap();
    let prepared = prepare_export(
        &context(),
        vec![path_text(&source)],
        TransferSymlinkMode::Preserve,
        Vec::new(),
    )
    .await
    .unwrap();
    let original = std::fs::metadata(&source).unwrap().permissions();
    std::fs::set_permissions(&source, std::fs::Permissions::from_mode(0o000)).unwrap();
    if std::fs::File::open(&source).is_ok() {
        // An elevated test user cannot exercise this filesystem denial.
        std::fs::set_permissions(&source, original).unwrap();
        return;
    }
    let mut stream = stream_export(prepared, vec!["source".into()], TransferCompression::None);
    assert!(matches!(
        stream.recv().await.unwrap().unwrap(),
        ExportEvent::RootStart { root_index: 0, .. }
    ));
    let error = loop {
        match stream.recv().await.unwrap() {
            Err(error) => break error,
            Ok(ExportEvent::EntryStart(_)) => continue,
            Ok(_) => panic!("unreadable source emitted an unexpected event"),
        }
    };
    assert_eq!(error.code(), RpcErrorCode::FilePermissionDenied);
    let error: remote_exec_proto::error::Error = error.into();
    assert_eq!(
        error.details.get("phase").and_then(|value| value.as_str()),
        Some("source_read")
    );
    assert!(
        error
            .details
            .get("path")
            .and_then(|value| value.as_str())
            .is_some()
    );
    assert_eq!(
        error.system.as_ref().map(|system| system.kind.as_str()),
        Some("permission_denied")
    );
    assert!(stream.recv().await.is_none());
    std::fs::set_permissions(&source, original).unwrap();
    tokio::time::timeout(std::time::Duration::from_secs(5), stream.stop())
        .await
        .unwrap();
    temp.close().unwrap();
}

#[cfg(unix)]
#[tokio::test]
async fn replace_prune_failure_keeps_completed_bytes_but_does_not_commit_the_root() {
    use std::os::unix::fs::PermissionsExt;
    for write_entry in [false, true] {
        let temp = tempfile::tempdir().unwrap();
        let destination = temp.path().join("destination");
        let stale = destination.join("stale");
        std::fs::create_dir_all(&stale).unwrap();
        std::fs::write(stale.join("old"), b"old").unwrap();
        std::fs::set_permissions(&stale, std::fs::Permissions::from_mode(0o000)).unwrap();
        if std::fs::read_dir(&stale).is_ok() {
            // An elevated test user cannot exercise this filesystem denial.
            std::fs::set_permissions(&stale, std::fs::Permissions::from_mode(0o755)).unwrap();
            return;
        }
        let mut open = request(&destination, 1);
        open.overwrite = TransferOverwrite::Replace;
        open.roots[0].kind = RootKind::Directory;
        let (accept, writer) = prepare_import(&context(), open).await.unwrap();
        writer
            .begin_root(0, accept.root_plan[0].clone())
            .await
            .unwrap();
        if write_entry {
            let mut incoming = file(4);
            incoming.rel_path = "new".into();
            writer.begin_entry(incoming).await.unwrap();
            writer.write_data(b"done".to_vec()).await.unwrap();
            writer.end_entry().await.unwrap();
        }
        let error = writer.finish().await.unwrap_err();
        std::fs::set_permissions(&stale, std::fs::Permissions::from_mode(0o755)).unwrap();
        assert_eq!(error.cause.kind, ErrorKind::PermissionDenied);
        assert_eq!(error.cause.code.as_str(), "file_permission_denied");
        assert_eq!(partial(&error).files, u64::from(write_entry));
        assert_eq!(partial(&error).bytes, if write_entry { 4 } else { 0 });
        assert_eq!(partial(&error).destination_state, DestinationState::Partial);
        assert_eq!(partial(&error).committed_roots, Vec::<String>::new());
        assert_eq!(writer.completed().await.unwrap_err(), error);
        if write_entry {
            assert_eq!(std::fs::read(destination.join("new")).unwrap(), b"done");
        }
        assert!(stale.join("old").exists());
    }
}

#[tokio::test]
async fn raw_pieces_enforce_local_byte_limits_and_wait_for_compressed_end() {
    for compression in [TransferCompression::None, TransferCompression::Zstd] {
        let temp = tempfile::tempdir().unwrap();
        let destination = temp.path().join("pieces");
        let mut open = request(&destination, 1);
        open.compression = compression;
        let (accept, writer) = prepare_import(&context(), open).await.unwrap();
        writer
            .begin_root(0, accept.root_plan[0].clone())
            .await
            .unwrap();
        writer.begin_entry(file(11)).await.unwrap();
        let bytes = match compression {
            TransferCompression::None => b"first part!".to_vec(),
            TransferCompression::Zstd => zstd::bulk::compress(b"first part!", 1).unwrap(),
        };
        for (index, byte) in bytes.iter().enumerate() {
            writer
                .write_data_piece(
                    vec![*byte],
                    bytes.len(),
                    index == 0,
                    index + 1 == bytes.len(),
                )
                .await
                .unwrap();
            if matches!(compression, TransferCompression::Zstd) && index + 1 != bytes.len() {
                assert_eq!(std::fs::metadata(&destination).unwrap().len(), 0);
            }
        }
        writer.end_entry().await.unwrap();
        assert_eq!(writer.finish().await.unwrap().bytes, 11);
        assert_eq!(std::fs::read(destination).unwrap(), b"first part!");
    }
    let temp = tempfile::tempdir().unwrap();
    let destination = temp.path().join("length");
    let mut limits = context();
    limits.limits.max_entry_bytes = 3;
    let (accept, writer) = prepare_import(&limits, request(&destination, 1))
        .await
        .unwrap();
    writer
        .begin_root(0, accept.root_plan[0].clone())
        .await
        .unwrap();
    writer.begin_entry(file(3)).await.unwrap();
    assert!(
        writer
            .write_data_piece(b"x".to_vec(), 1024 * 1024, true, false)
            .await
            .is_err()
    );
    assert_eq!(std::fs::metadata(destination).unwrap().len(), 0);
}

#[cfg(unix)]
#[tokio::test]
async fn export_rejects_non_utf8_names_and_link_targets_without_replacing_them() {
    use remote_exec_host::transfer::stream::{ExportEvent, prepare_export, stream_export};
    use remote_exec_proto::rpc::RpcErrorCode;
    use remote_exec_proto::transfer::TransferSymlinkMode;
    use std::ffi::OsString;
    use std::os::unix::ffi::OsStringExt;
    use std::os::unix::fs::symlink;

    let probe = tempfile::tempdir().unwrap();
    if !supports_native_non_utf8_names(probe.path()) {
        return;
    }

    for link_target in [false, true] {
        let temp = tempfile::tempdir().unwrap();
        let tree = temp.path().join("tree");
        std::fs::create_dir(&tree).unwrap();
        let native = OsString::from_vec(b"bad-\xff".to_vec());
        if link_target {
            symlink(&native, tree.join("link")).unwrap();
        } else {
            std::fs::write(
                tree.join(&native),
                b"must not be exported under another name",
            )
            .unwrap();
        }
        let prepared = prepare_export(
            &context(),
            vec![tree.to_str().unwrap().into()],
            TransferSymlinkMode::Preserve,
            Vec::new(),
        )
        .await
        .unwrap();
        let mut stream = stream_export(prepared, vec!["tree".into()], TransferCompression::None);
        let error = loop {
            match stream
                .recv()
                .await
                .expect("export must publish a terminal error")
            {
                Err(error) => break error,
                Ok(ExportEvent::RootStart { .. } | ExportEvent::EntryEnd) => {}
                Ok(ExportEvent::EntryStart(entry)) => assert_eq!(entry.kind, EntryKind::Directory),
                Ok(_) => panic!("unsupported native name must not publish data or success"),
            }
        };
        assert_eq!(error.code(), RpcErrorCode::TransferSourceUnsupported);
        let error: remote_exec_proto::error::Error = error.into();
        assert_eq!(
            error.details.get("reason").unwrap().as_str(),
            Some("non_utf8_path")
        );
        let path = error.details.get("path").unwrap().as_str().unwrap();
        assert!(
            path.contains("\\xFF"),
            "native bytes must remain observable: {path}"
        );
        assert!(!path.contains('\u{fffd}'));
        assert!(stream.recv().await.is_none());
    }
}

#[cfg(unix)]
#[tokio::test]
async fn canonical_non_utf8_root_locations_fail_before_import_changes_anything() {
    use remote_exec_host::transfer::stream::prepare_export;
    use remote_exec_proto::rpc::RpcErrorCode;
    use remote_exec_proto::transfer::TransferSymlinkMode;
    use std::ffi::OsString;
    use std::os::unix::ffi::OsStringExt;
    use std::os::unix::fs::symlink;

    let temp = tempfile::tempdir().unwrap();
    if !supports_native_non_utf8_names(temp.path()) {
        return;
    }
    let native = temp.path().join(OsString::from_vec(b"dir-\xff".to_vec()));
    std::fs::create_dir(&native).unwrap();
    std::fs::write(native.join("file"), b"keep").unwrap();
    let alias = temp.path().join("alias");
    symlink(&native, &alias).unwrap();
    let Err(error) = prepare_export(
        &context(),
        vec![alias.join("file").to_str().unwrap().into()],
        TransferSymlinkMode::Preserve,
        Vec::new(),
    )
    .await
    else {
        panic!("a lossy source root location was accepted")
    };
    assert_eq!(error.code(), RpcErrorCode::TransferSourceUnsupported);
    // Preserve the alias spelling here. path_text canonicalizes an existing
    // parent, which would erase the symlink traversal this case exercises.
    let mut open = request(&alias.join("new-file"), 1);
    open.destination = alias.join("new-file").display().to_string();
    let Err(error) = prepare_import(&context(), open).await else {
        panic!("a lossy destination root location was accepted")
    };
    assert_eq!(
        error.cause.code.as_str(),
        "transfer_destination_unsupported"
    );
    assert_eq!(
        partial(&error).destination_state,
        DestinationState::Unchanged
    );
    assert!(!native.join("new-file").exists());
    assert_eq!(std::fs::read(native.join("file")).unwrap(), b"keep");
}

#[cfg(unix)]
#[tokio::test]
async fn replace_removes_native_names_that_only_match_lossy_written_names() {
    use std::ffi::OsString;
    use std::os::unix::ffi::OsStringExt;

    let temp = tempfile::tempdir().unwrap();
    if !supports_native_non_utf8_names(temp.path()) {
        return;
    }
    let destination = temp.path().join("tree");
    std::fs::create_dir(&destination).unwrap();
    let stale = destination.join(OsString::from_vec(b"\xff.txt".to_vec()));
    std::fs::write(&stale, b"stale").unwrap();
    let mut open = request(&destination, 1);
    open.roots[0].kind = RootKind::Directory;
    open.overwrite = TransferOverwrite::Replace;
    let (accept, writer) = prepare_import(&context(), open).await.unwrap();
    writer
        .begin_root(0, accept.root_plan[0].clone())
        .await
        .unwrap();
    writer
        .begin_entry(EntryStart {
            kind: EntryKind::Directory,
            ..file(0)
        })
        .await
        .unwrap();
    writer.end_entry().await.unwrap();
    writer
        .begin_entry(EntryStart {
            rel_path: "\u{fffd}.txt".into(),
            ..file(3)
        })
        .await
        .unwrap();
    writer.write_data(b"new".to_vec()).await.unwrap();
    writer.end_entry().await.unwrap();
    let result = writer.finish().await.unwrap();
    assert_eq!(result.destination_state, DestinationState::Replaced);
    assert!(!stale.exists());
    assert_eq!(
        std::fs::read(destination.join("\u{fffd}.txt")).unwrap(),
        b"new"
    );
    assert_eq!(std::fs::read_dir(&destination).unwrap().count(), 1);
}

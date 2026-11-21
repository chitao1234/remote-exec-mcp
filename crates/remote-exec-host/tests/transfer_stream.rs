use remote_exec_host::transfer::stream::{TransferContext, prepare_import};
use remote_exec_proto::generated::contract::ErrorKind;
use remote_exec_proto::transfer::{TransferCompression, TransferLimits, TransferOverwrite};
use remote_exec_proto::wire_contract::{
    DestinationState, EntryKind, EntryStart, ImportOpen, Root, RootKind, TransferComplete,
    TransferMode, TransferOutcome,
};

fn partial(error: &remote_exec_proto::error::Error) -> &TransferComplete {
    let context = error
        .transfer
        .as_ref()
        .expect("destination failure has a typed outcome");
    let TransferOutcome::Snapshot(partial) = &context.outcome else {
        panic!("destination owner must return its authoritative snapshot");
    };
    partial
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

fn request(destination: &std::path::Path, roots: usize) -> ImportOpen {
    ImportOpen {
        transfer_id: "host-transfer".into(),
        destination: destination.display().to_string(),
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
    assert!(
        error.message.contains("inspecting transfer destination"),
        "{}",
        error.message
    );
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
    let error = writer.begin_entry(file(4)).await.unwrap_err();
    assert_eq!(error.kind, ErrorKind::Conflict);
    assert_eq!(error.code.as_str(), "transfer_destination_exists");
    for alias in [
        "partial",
        "bytes_copied",
        "destination_state",
        "committed_paths",
    ] {
        assert!(
            error.details.get(alias).is_none(),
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
async fn incomplete_file_keeps_actual_bytes_and_the_original_terminal_error() {
    let temp = tempfile::tempdir().unwrap();
    let destination = temp.path().join("partial");
    let (accept, writer) = prepare_import(&context(), request(&destination, 1))
        .await
        .unwrap();
    writer
        .begin_root(0, accept.root_plan[0].clone())
        .await
        .unwrap();
    writer.begin_entry(file(8)).await.unwrap();
    writer.write_data(b"half".to_vec()).await.unwrap();
    let error = writer.end_entry().await.unwrap_err();
    assert_eq!(error.code.as_str(), "bad_request");
    assert_eq!(partial(&error).bytes, 4);
    assert_eq!(partial(&error).files, 0);
    assert_eq!(partial(&error).destination_state, DestinationState::Partial);
    assert_eq!(writer.finish().await.unwrap_err(), error);
    assert_eq!(std::fs::read(destination).unwrap(), b"half");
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
    let error = writer.write_data(b"full".to_vec()).await.unwrap_err();
    assert_eq!(error.kind, ErrorKind::Internal);
    assert_eq!(partial(&error).entries, 0);
    assert_eq!(partial(&error).files, 0);
    assert_eq!(partial(&error).bytes, 0);
    assert!(partial(&error).committed_roots.is_empty());
    assert_eq!(writer.completed().await.unwrap_err(), error);
    assert_eq!(writer.end_entry().await.unwrap_err(), error);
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
    assert_eq!(error.code.as_str(), "bad_request");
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
    writer.cancel();
    assert!(writer.begin_entry(file(1)).await.is_err());
    let error = writer.completed().await.unwrap_err();
    assert_eq!(
        partial(&error).destination_state,
        DestinationState::Unchanged
    );
    assert!(!destination.parent().unwrap().exists());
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
    assert_eq!(error.code.as_str(), "transfer_parent_missing");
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
        assert_eq!(complete.committed_roots, vec![root.display().to_string()]);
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
    let error = writer
        .begin_root(0, accept.root_plan[0].clone())
        .await
        .unwrap_err();
    assert_eq!(error.code.as_str(), "bad_request");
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
    let error = writer
        .begin_root(1, accept.root_plan[1].clone())
        .await
        .unwrap_err();
    assert_eq!(error.code.as_str(), "transfer_destination_exists");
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
    open.roots[0].source_path = Some(destination.display().to_string());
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
    open.roots[0].source_path = Some(source.display().to_string());
    let error = match prepare_import(&context(), open).await {
        Err(error) => error,
        Ok(_) => panic!("a same-instance root hardlink must not be accepted"),
    };
    assert_eq!(error.kind, ErrorKind::Conflict);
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
    assert_eq!(
        summary.committed_roots,
        vec![destination.display().to_string()]
    );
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
    assert_eq!(error.kind, ErrorKind::Internal);
    assert_eq!(partial(&error).files, 2);
    assert_eq!(partial(&error).directories, 0);
    assert_eq!(partial(&error).entries, 2);
    assert_eq!(partial(&error).bytes, 8);
    assert_eq!(partial(&error).destination_state, DestinationState::Partial);
    assert_eq!(
        partial(&error).committed_roots,
        vec![first.display().to_string()]
    );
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
        let error = writer.write_data(compressed).await.unwrap_err();
        assert_eq!(error.kind, ErrorKind::ResourceExhausted);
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
        let error = writer.write_data(compressed).await.unwrap_err();
        assert_eq!(error.kind, ErrorKind::InvalidInput);
        assert_eq!(error.code.as_str(), "bad_request");
        assert_eq!(partial(&error).bytes, 0);
        assert_eq!(std::fs::metadata(destination).unwrap().len(), 0);
    }
}

#[tokio::test]
async fn compressed_payload_preserves_concatenated_frames_and_resets_between_messages() {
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
    let mut first = zstd::bulk::compress(b"first", 3).unwrap();
    first.extend(zstd::bulk::compress(b" part", 3).unwrap());
    writer.write_data(first).await.unwrap();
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
    let error = writer.begin_entry(extra).await.unwrap_err();
    assert_eq!(error.kind, ErrorKind::ResourceExhausted);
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
    let error = writer.begin_entry(entry).await.unwrap_err();
    assert_eq!(error.kind, ErrorKind::ResourceExhausted);
    assert_eq!(
        partial(&error).destination_state,
        DestinationState::Unchanged
    );
    assert!(!temp.path().join("dest").exists());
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
            vec![source.display().to_string()],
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
        vec![source.display().to_string()],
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
async fn disappearing_export_source_reports_failure_without_a_success_terminal() {
    use remote_exec_host::transfer::stream::{ExportEvent, prepare_export, stream_export};
    use remote_exec_proto::rpc::RpcErrorCode;
    use remote_exec_proto::transfer::TransferSymlinkMode;

    let temp = tempfile::tempdir().unwrap();
    let source = temp.path().join("source");
    std::fs::write(&source, b"prepared but not yet streamed").unwrap();
    let prepared = prepare_export(
        &context(),
        vec![source.display().to_string()],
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
        assert_eq!(error.kind, ErrorKind::Internal);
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
async fn raw_pieces_validate_plain_length_before_write_and_wait_for_compressed_end() {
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
            TransferCompression::Zstd => {
                let mut encoded = zstd::bulk::compress(b"first", 1).unwrap();
                encoded.extend(zstd::bulk::compress(b" part!", 1).unwrap());
                encoded
            }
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
    let (accept, writer) = prepare_import(&context(), request(&destination, 1))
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

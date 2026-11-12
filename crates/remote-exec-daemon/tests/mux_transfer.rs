use std::path::Path;

use remote_exec_mux::{read_frame, write_frame, write_json};
use remote_exec_proto::generated::contract::MessageKind;
use remote_exec_proto::transfer::{TransferCompression, TransferOverwrite, TransferSymlinkMode};
use remote_exec_proto::wire_contract::{
    ExportOpen, ImportOpen, Roots, TransferAccept, TransferComplete, TransferMode,
};

mod support;

use support::spawn;
use support::test_helpers::DEFAULT_TEST_TARGET;

async fn run_transfer(
    mux: &support::mux_client::TestMux,
    sources: Vec<String>,
    destination: &Path,
    mode: TransferMode,
    overwrite: TransferOverwrite,
    create_parent: bool,
    compression: TransferCompression,
) -> TransferComplete {
    let mut export = mux.client.open_stream().await.unwrap();
    write_json(
        &mut export,
        MessageKind::ExportOpen,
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
    let roots: Roots = serde_json::from_slice(&body).unwrap();

    let mut import = mux.client.open_stream().await.unwrap();
    write_json(
        &mut import,
        MessageKind::ImportOpen,
        &ImportOpen {
            transfer_id: "mux-transfer".to_string(),
            destination: destination.display().to_string(),
            mode,
            overwrite,
            create_parent,
            roots: roots.roots.clone(),
            source_endpoint_id: roots.source_endpoint_id.clone(),
            compression: roots.compression,
        },
    )
    .await
    .unwrap();
    let (kind, body) = read_frame(&mut import).await.unwrap();
    assert_eq!(kind, MessageKind::TransferAccept);
    let accept: TransferAccept = serde_json::from_slice(&body).unwrap();
    write_json(&mut export, MessageKind::TransferAccept, &accept)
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
                write_json(&mut import, MessageKind::TransferComplete, &marker)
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
    serde_json::from_slice(&body).unwrap()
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
    std::fs::write(&first, "first\n").unwrap();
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
        std::fs::read_to_string(destination.join("first.txt")).unwrap(),
        "first\n"
    );
    assert_eq!(
        std::fs::read_to_string(destination.join("second.txt")).unwrap(),
        "second\n"
    );
    assert_eq!(complete.files, 2);
}

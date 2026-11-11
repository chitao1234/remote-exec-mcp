mod support;

#[cfg(unix)]
use std::process::Command;

use remote_exec_test_support::test_helpers::{
    DEFAULT_TEST_TARGET, TEST_BEARER_SECRET, XP_TEST_TARGET,
};
use rmcp::model::PaginatedRequestParams;
use support::transfer_archive::{
    SINGLE_FILE_ENTRY, decode_archive, raw_tar_file_with_path, read_archive_paths,
    read_single_file_archive,
};

#[tokio::test]
async fn transfer_files_is_listed_for_mcp_clients() {
    let fixture = support::spawners::spawn_broker_with_stub_daemon().await;
    let tools = fixture
        .client
        .list_tools(Some(PaginatedRequestParams::default()))
        .await
        .expect("list tools");

    assert!(
        tools
            .tools
            .iter()
            .any(|tool| tool.name.as_ref() == "remote_transfer_files")
    );
}

#[tokio::test]
async fn transfer_files_copies_local_file_and_reports_summary() {
    let fixture = support::spawners::spawn_broker_with_stub_daemon().await;
    let source = fixture._tempdir.path().join("source.txt");
    let destination = fixture._tempdir.path().join("dest.txt");
    std::fs::write(&source, "hello\n").unwrap();

    let result = transfer_single_source(
        &fixture,
        "local",
        source.display(),
        "local",
        destination.display(),
        Some("fail"),
        false,
    )
    .await;

    assert_eq!(std::fs::read_to_string(&destination).unwrap(), "hello\n");
    assert_eq!(
        result.text_output,
        format!(
            "Transfer complete.\nSource: file `{}` on `local`\nDestination: `{}` on `local`\nFiles copied: 1\nDirectories copied: 0\nBytes copied: 6\nReplaced existing destination: no",
            source.display(),
            destination.display()
        )
    );
    assert_eq!(result.structured_content["source_type"], "file");
    assert_eq!(result.structured_content["files_copied"], 1);
    assert_eq!(result.structured_content["directories_copied"], 0);
    assert_eq!(result.structured_content["bytes_copied"], 6);
    assert_eq!(result.structured_content["replaced"], false);
    assert_eq!(result.structured_content["destination_mode"], "auto");
    assert_eq!(result.structured_content["symlink_mode"], "preserve");
    assert_eq!(
        result.structured_content["resolved_destination"]["path"],
        destination.display().to_string()
    );
}

#[tokio::test]
async fn transfer_files_defaults_to_merge_overwrite() {
    let fixture = support::spawn_broker_with_plain_http_stub_daemon().await;
    let source = fixture._tempdir.path().join("source.txt");
    std::fs::write(&source, "hello default\n").unwrap();

    transfer_single_source(
        &fixture,
        "local",
        source.display(),
        XP_TEST_TARGET,
        "/srv/remote.txt",
        None,
        true,
    )
    .await;

    let capture = fixture
        .last_transfer_import()
        .await
        .expect("transfer import capture");
    assert_eq!(capture.overwrite, "merge");
    assert_eq!(capture.symlink_mode, "preserve");
}

#[cfg(unix)]
#[tokio::test]
async fn transfer_files_skips_local_special_files_with_warning() {
    let fixture = support::spawners::spawn_broker_with_stub_daemon().await;
    let source = fixture._tempdir.path().join("source");
    let destination = fixture._tempdir.path().join("dest");
    std::fs::create_dir_all(&source).unwrap();
    std::fs::write(source.join("regular.txt"), "regular\n").unwrap();
    let fifo = source.join("events.fifo");
    assert!(
        Command::new("mkfifo")
            .arg(&fifo)
            .status()
            .unwrap()
            .success()
    );

    let result = fixture
        .call_tool(
            "transfer_files",
            serde_json::json!({
                "source": {
                    "target": "local",
                    "path": source.display().to_string()
                },
                "destination": {
                    "target": "local",
                    "path": destination.display().to_string()
                },
                "create_parent": false
            }),
        )
        .await;

    assert_eq!(
        std::fs::read_to_string(destination.join("regular.txt")).unwrap(),
        "regular\n"
    );
    assert!(!destination.join("events.fifo").exists());
    assert_eq!(result.structured_content["source_type"], "directory");
    assert_eq!(
        result.structured_content["warnings"][0]["code"],
        "transfer_skipped_unsupported_entry"
    );
    assert!(
        result
            .text_output
            .contains("Skipped unsupported transfer source entry")
    );
    std::fs::remove_file(&fifo).unwrap();
}

#[tokio::test]
async fn transfer_files_excludes_matching_local_directory_entries() {
    let fixture = support::spawners::spawn_broker_with_stub_daemon().await;
    let source = fixture._tempdir.path().join("source");
    let destination = fixture._tempdir.path().join("dest");
    std::fs::create_dir_all(source.join(".git")).unwrap();
    std::fs::create_dir_all(source.join("logs")).unwrap();
    std::fs::create_dir_all(source.join("src")).unwrap();
    std::fs::write(source.join("keep.txt"), "keep\n").unwrap();
    std::fs::write(source.join("top.log"), "drop\n").unwrap();
    std::fs::write(source.join(".git/config"), "secret\n").unwrap();
    std::fs::write(source.join("logs/readme.txt"), "keep\n").unwrap();
    std::fs::write(source.join("logs/app.log"), "drop\n").unwrap();
    std::fs::write(source.join("src/a.rs"), "drop\n").unwrap();
    std::fs::write(source.join("src/z.rs"), "keep\n").unwrap();

    let result = fixture
        .call_tool(
            "transfer_files",
            serde_json::json!({
                "source": {
                    "target": "local",
                    "path": source.display().to_string()
                },
                "destination": {
                    "target": "local",
                    "path": destination.display().to_string()
                },
                "exclude": ["**/*.log", ".git/**", "src/[ab].rs"],
                "create_parent": false
            }),
        )
        .await;

    assert_eq!(
        std::fs::read_to_string(destination.join("keep.txt")).unwrap(),
        "keep\n"
    );
    assert_eq!(
        std::fs::read_to_string(destination.join("logs/readme.txt")).unwrap(),
        "keep\n"
    );
    assert_eq!(
        std::fs::read_to_string(destination.join("src/z.rs")).unwrap(),
        "keep\n"
    );
    assert!(!destination.join("top.log").exists());
    assert!(!destination.join(".git").exists());
    assert!(!destination.join("logs/app.log").exists());
    assert!(!destination.join("src/a.rs").exists());
    assert_eq!(result.structured_content["files_copied"], 3);
}

#[tokio::test]
async fn transfer_files_into_directory_resolves_single_source_basename() {
    let fixture = support::spawn_broker_with_plain_http_stub_daemon().await;
    let source = fixture._tempdir.path().join("artifact.txt");
    std::fs::write(&source, "hello directory mode\n").unwrap();

    let result = fixture
        .call_tool(
            "transfer_files",
            serde_json::json!({
                "source": {
                    "target": "local",
                    "path": source.display().to_string()
                },
                "destination": {
                    "target": XP_TEST_TARGET,
                    "path": "/srv/inbox"
                },
                "destination_mode": "into_directory",
                "overwrite": "merge",
                "create_parent": true
            }),
        )
        .await;

    let capture = fixture
        .last_transfer_import()
        .await
        .expect("transfer import capture");
    assert_eq!(capture.destination_path, "/srv/inbox/artifact.txt");
    assert_eq!(
        result.structured_content["destination"]["path"],
        "/srv/inbox"
    );
    assert_eq!(
        result.structured_content["resolved_destination"]["path"],
        "/srv/inbox/artifact.txt"
    );
    assert_eq!(
        result.structured_content["destination_mode"],
        "into_directory"
    );
}

#[tokio::test]
async fn transfer_files_auto_mode_treats_trailing_separator_as_directory() {
    let fixture = support::spawn_broker_with_plain_http_stub_daemon().await;
    let source = fixture._tempdir.path().join("artifact.txt");
    std::fs::write(&source, "hello auto mode\n").unwrap();

    fixture
        .call_tool(
            "transfer_files",
            serde_json::json!({
                "source": {
                    "target": "local",
                    "path": source.display().to_string()
                },
                "destination": {
                    "target": XP_TEST_TARGET,
                    "path": "C:/srv/inbox/"
                },
                "create_parent": true
            }),
        )
        .await;

    let capture = fixture
        .last_transfer_import()
        .await
        .expect("transfer import capture");
    assert_eq!(capture.destination_path, r"C:\srv\inbox\artifact.txt");
}

#[tokio::test]
async fn transfer_files_auto_mode_treats_existing_directory_as_directory() {
    let fixture = support::spawn_broker_with_plain_http_stub_daemon().await;
    let source = fixture._tempdir.path().join("artifact.txt");
    std::fs::write(&source, "hello cp mode\n").unwrap();
    fixture
        .set_transfer_path_info_response(remote_exec_proto::rpc::TransferPathInfoResponse {
            exists: true,
            is_directory: true,
        })
        .await;

    let result = fixture
        .call_tool(
            "transfer_files",
            serde_json::json!({
                "source": {
                    "target": "local",
                    "path": source.display().to_string()
                },
                "destination": {
                    "target": XP_TEST_TARGET,
                    "path": "C:/srv/inbox"
                },
                "create_parent": true
            }),
        )
        .await;

    let capture = fixture
        .last_transfer_import()
        .await
        .expect("transfer import capture");
    assert_eq!(capture.destination_path, r"C:\srv\inbox\artifact.txt");
    assert_eq!(
        result.structured_content["resolved_destination"]["path"],
        r"C:\srv\inbox\artifact.txt"
    );
}

#[tokio::test]
async fn transfer_files_auto_mode_keeps_missing_single_destination_exact() {
    let fixture = support::spawn_broker_with_plain_http_stub_daemon().await;
    let source = fixture._tempdir.path().join("artifact.txt");
    std::fs::write(&source, "hello exact cp mode\n").unwrap();

    fixture
        .call_tool(
            "transfer_files",
            serde_json::json!({
                "source": {
                    "target": "local",
                    "path": source.display().to_string()
                },
                "destination": {
                    "target": XP_TEST_TARGET,
                    "path": "C:/srv/inbox"
                },
                "create_parent": true
            }),
        )
        .await;

    let capture = fixture
        .last_transfer_import()
        .await
        .expect("transfer import capture");
    assert_eq!(capture.destination_path, "C:/srv/inbox");
}

#[tokio::test]
async fn transfer_files_auto_mode_treats_not_found_path_info_as_missing_exact() {
    let fixture = support::spawn_broker_with_plain_http_stub_daemon().await;
    let source = fixture._tempdir.path().join("artifact.txt");
    std::fs::write(&source, "hello exact cp mode\n").unwrap();
    fixture
        .set_transfer_path_info_error_response(
            axum::http::StatusCode::NOT_FOUND,
            remote_exec_proto::rpc::RpcErrorBody::new(
                remote_exec_proto::rpc::RpcErrorCode::NotFound,
                "path info probe unavailable",
            ),
        )
        .await;

    fixture
        .call_tool(
            "transfer_files",
            serde_json::json!({
                "source": {
                    "target": "local",
                    "path": source.display().to_string()
                },
                "destination": {
                    "target": XP_TEST_TARGET,
                    "path": "C:/srv/inbox"
                },
                "create_parent": true
            }),
        )
        .await;

    let capture = fixture
        .last_transfer_import()
        .await
        .expect("transfer import capture");
    assert_eq!(capture.destination_path, "C:/srv/inbox");
}

#[tokio::test]
async fn transfer_files_auto_mode_does_not_treat_message_only_unknown_endpoint_as_missing() {
    let fixture = support::spawn_broker_with_plain_http_stub_daemon().await;
    let source = fixture._tempdir.path().join("artifact.txt");
    std::fs::write(&source, "hello exact cp mode\n").unwrap();
    fixture
        .set_transfer_path_info_error_response(
            axum::http::StatusCode::BAD_REQUEST,
            remote_exec_proto::rpc::RpcErrorBody::new_raw("", "unknown endpoint"),
        )
        .await;

    let error = fixture
        .call_tool_error(
            "transfer_files",
            serde_json::json!({
                "source": {
                    "target": "local",
                    "path": source.display().to_string()
                },
                "destination": {
                    "target": XP_TEST_TARGET,
                    "path": "C:/srv/inbox"
                },
                "create_parent": true
            }),
        )
        .await;

    assert!(error.contains("unknown endpoint"));
    assert!(fixture.last_transfer_import().await.is_none());
}

#[tokio::test]
async fn transfer_files_rejects_remote_destination_when_daemon_instance_changes_after_planning() {
    let fixture = support::spawn_broker_with_plain_http_stub_daemon().await;
    let source = fixture._tempdir.path().join("artifact.txt");
    std::fs::write(&source, "hello stale plan\n").unwrap();
    fixture
        .set_transfer_path_info_response(remote_exec_proto::rpc::TransferPathInfoResponse {
            exists: true,
            is_directory: true,
        })
        .await;
    fixture
        .set_daemon_instance_after_next_transfer_path_info(
            "daemon-instance-after-transfer-planning",
        )
        .await;
    let error = fixture
        .call_tool_error(
            "transfer_files",
            serde_json::json!({
                "source": {
                    "target": "local",
                    "path": source.display().to_string()
                },
                "destination": {
                    "target": XP_TEST_TARGET,
                    "path": "/srv/inbox"
                },
                "create_parent": true
            }),
        )
        .await;

    assert!(error.contains("daemon instance changed during transfer planning"));
    assert!(fixture.last_transfer_import().await.is_none());
}

#[tokio::test]
async fn transfer_files_uses_bearer_auth_for_remote_imports() {
    let fixture =
        support::spawners::spawn_broker_with_stub_daemon_http_auth(TEST_BEARER_SECRET).await;
    let source = fixture._tempdir.path().join("source.txt");
    std::fs::write(&source, "hello auth\n").unwrap();

    let result = transfer_single_source(
        &fixture,
        "local",
        source.display(),
        DEFAULT_TEST_TARGET,
        "/srv/remote.txt",
        Some("fail"),
        false,
    )
    .await;

    assert_eq!(result.structured_content["source_type"], "file");
    assert_eq!(result.structured_content["files_copied"], 1);
    let capture = fixture
        .last_transfer_import()
        .await
        .expect("transfer import capture");
    assert_eq!(capture.destination_path, "/srv/remote.txt");
    assert_eq!(capture.source_type, "file");
}

#[tokio::test]
async fn transfer_files_uses_bearer_auth_for_remote_exports() {
    let fixture =
        support::spawners::spawn_broker_with_stub_daemon_http_auth(TEST_BEARER_SECRET).await;
    let destination = fixture._tempdir.path().join("download");

    let result = transfer_single_source(
        &fixture,
        DEFAULT_TEST_TARGET,
        "/srv/export",
        "local",
        destination.display(),
        Some("fail"),
        false,
    )
    .await;

    assert_eq!(
        std::fs::read_to_string(destination.join("nested/hello.txt")).unwrap(),
        "hello remote\n"
    );
    assert_eq!(result.structured_content["source_type"], "directory");
    assert_eq!(result.structured_content["files_copied"], 1);
}

#[tokio::test]
async fn transfer_files_forwards_exclude_patterns_to_remote_exports() {
    let fixture = support::spawn_broker_with_plain_http_stub_daemon().await;
    let destination = fixture._tempdir.path().join("copied");

    fixture
        .call_tool(
            "transfer_files",
            serde_json::json!({
                "source": {
                    "target": XP_TEST_TARGET,
                    "path": "/srv/reports"
                },
                "destination": {
                    "target": "local",
                    "path": destination.display().to_string()
                },
                "exclude": ["**/*.log", ".git/**"],
                "create_parent": true
            }),
        )
        .await;

    let capture = fixture
        .last_transfer_export()
        .await
        .expect("transfer export capture");
    assert_eq!(capture.request.path, "/srv/reports");
    assert_eq!(
        serde_json::to_value(&capture.request).unwrap()["exclude"],
        serde_json::json!(["**/*.log", ".git/**"])
    );
}

#[tokio::test]
async fn transfer_files_bundles_multiple_local_sources_into_destination_directory() {
    let fixture = support::spawners::spawn_broker_with_stub_daemon().await;
    let file_source = fixture._tempdir.path().join("alpha.txt");
    let directory_source = fixture._tempdir.path().join("tree");
    let destination = fixture._tempdir.path().join("bundle");
    std::fs::write(&file_source, "alpha\n").unwrap();
    std::fs::create_dir_all(&directory_source).unwrap();
    std::fs::write(directory_source.join("nested.txt"), "nested\n").unwrap();

    let result = fixture
        .call_tool(
            "transfer_files",
            serde_json::json!({
                "sources": [
                    {
                        "target": "local",
                        "path": file_source.display().to_string()
                    },
                    {
                        "target": "local",
                        "path": directory_source.display().to_string()
                    }
                ],
                "destination": {
                    "target": "local",
                    "path": destination.display().to_string()
                },
                "overwrite": "fail",
                "create_parent": false
            }),
        )
        .await;

    assert_eq!(
        std::fs::read_to_string(destination.join("alpha.txt")).unwrap(),
        "alpha\n"
    );
    assert_eq!(
        std::fs::read_to_string(destination.join("tree/nested.txt")).unwrap(),
        "nested\n"
    );
    assert_eq!(
        result.text_output,
        format!(
            "Transfer complete.\nSource: 2 sources\nDestination: `{}` on `local`\nFiles copied: 2\nDirectories copied: 2\nBytes copied: 13\nReplaced existing destination: no",
            destination.display()
        )
    );
    assert_eq!(result.structured_content["source_type"], "multiple");
    assert_eq!(
        result.structured_content["sources"]
            .as_array()
            .unwrap()
            .len(),
        2
    );
    assert_eq!(result.structured_content["files_copied"], 2);
    assert_eq!(result.structured_content["directories_copied"], 2);
    assert!(result.structured_content["source"].is_null());
}

#[tokio::test]
async fn transfer_files_streams_more_sources_than_the_export_concurrency_limit() {
    let fixture = support::spawners::spawn_broker_with_stub_daemon().await;
    let destination = fixture._tempdir.path().join("bundle");
    let sources = (0..5)
        .map(|index| {
            let path = fixture._tempdir.path().join(format!("source-{index}.txt"));
            std::fs::write(&path, format!("source {index}\n")).unwrap();
            serde_json::json!({
                "target": "local",
                "path": path.display().to_string(),
            })
        })
        .collect::<Vec<_>>();

    let result = fixture
        .call_tool(
            "transfer_files",
            serde_json::json!({
                "sources": sources,
                "destination": {
                    "target": "local",
                    "path": destination.display().to_string(),
                },
                "overwrite": "fail",
                "create_parent": false,
            }),
        )
        .await;

    for index in 0..5 {
        assert_eq!(
            std::fs::read_to_string(destination.join(format!("source-{index}.txt"))).unwrap(),
            format!("source {index}\n")
        );
    }
    assert_eq!(result.structured_content["source_type"], "multiple");
    assert_eq!(result.structured_content["files_copied"], 5);
}

#[tokio::test]
async fn transfer_files_multi_source_replace_preserves_unrelated_destination_entries() {
    let fixture = support::spawners::spawn_broker_with_stub_daemon().await;
    let file_source = fixture._tempdir.path().join("alpha.txt");
    let directory_source = fixture._tempdir.path().join("tree");
    let destination = fixture._tempdir.path().join("bundle");
    std::fs::write(&file_source, "alpha\n").unwrap();
    std::fs::create_dir_all(&directory_source).unwrap();
    std::fs::write(directory_source.join("nested.txt"), "nested\n").unwrap();
    std::fs::create_dir_all(destination.join("alpha.txt")).unwrap();
    std::fs::write(destination.join("alpha.txt/old.txt"), "old alpha\n").unwrap();
    std::fs::create_dir_all(destination.join("tree/stale")).unwrap();
    std::fs::write(destination.join("tree/stale/old.txt"), "old tree\n").unwrap();
    std::fs::create_dir_all(destination.join("unrelated")).unwrap();
    std::fs::write(destination.join("unrelated/keep.txt"), "keep\n").unwrap();
    std::fs::write(destination.join("untouched.txt"), "untouched\n").unwrap();

    let result = fixture
        .call_tool(
            "transfer_files",
            serde_json::json!({
                "sources": [
                    {
                        "target": "local",
                        "path": file_source.display().to_string()
                    },
                    {
                        "target": "local",
                        "path": directory_source.display().to_string()
                    }
                ],
                "destination": {
                    "target": "local",
                    "path": destination.display().to_string()
                },
                "overwrite": "replace",
                "create_parent": true
            }),
        )
        .await;

    assert_eq!(
        std::fs::read_to_string(destination.join("alpha.txt")).unwrap(),
        "alpha\n"
    );
    assert_eq!(
        std::fs::read_to_string(destination.join("tree/nested.txt")).unwrap(),
        "nested\n"
    );
    assert_eq!(
        std::fs::read_to_string(destination.join("unrelated/keep.txt")).unwrap(),
        "keep\n"
    );
    assert_eq!(
        std::fs::read_to_string(destination.join("untouched.txt")).unwrap(),
        "untouched\n"
    );
    assert!(!destination.join("tree/stale/old.txt").exists());
    assert_eq!(result.structured_content["source_type"], "multiple");
    assert_eq!(result.structured_content["replaced"], true);
}

#[cfg(windows)]
#[tokio::test]
async fn transfer_files_copies_local_file_using_msys_style_windows_paths() {
    let fixture = support::spawners::spawn_broker_with_stub_daemon().await;
    let source = fixture._tempdir.path().join("source.txt");
    let destination = fixture._tempdir.path().join("dest.txt");
    std::fs::write(&source, "hello\n").unwrap();

    let result = fixture
        .call_tool(
            "transfer_files",
            serde_json::json!({
                "source": {
                    "target": "local",
                    "path": support::test_helpers::msys_style_path(&source)
                },
                "destination": {
                    "target": "local",
                    "path": support::test_helpers::msys_style_path(&destination)
                },
                "overwrite": "fail",
                "create_parent": false
            }),
        )
        .await;

    assert_eq!(std::fs::read_to_string(&destination).unwrap(), "hello\n");
    assert_eq!(result.structured_content["source_type"], "file");
    assert_eq!(result.structured_content["files_copied"], 1);
}

#[tokio::test]
async fn transfer_files_copies_local_directory_to_plain_http_remote() {
    let fixture = support::spawn_broker_with_plain_http_stub_daemon().await;
    let source = fixture._tempdir.path().join("source");
    std::fs::create_dir_all(source.join("nested/empty")).unwrap();
    std::fs::write(source.join("nested/hello.txt"), "hello remote\n").unwrap();

    let result = fixture
        .call_tool(
            "transfer_files",
            serde_json::json!({
                "source": {
                    "target": "local",
                    "path": source.display().to_string()
                },
                "destination": {
                    "target": XP_TEST_TARGET,
                    "path": "C:/dest/tree"
                },
                "overwrite": "replace",
                "create_parent": true
            }),
        )
        .await;

    let capture = fixture
        .last_transfer_import()
        .await
        .expect("transfer import");
    assert_eq!(capture.destination_path, "C:/dest/tree");
    assert_eq!(capture.source_type, "directory");
    assert_eq!(capture.overwrite, "replace");
    assert_eq!(capture.create_parent, "true");
    assert!(capture.body_len > 0);
    assert_eq!(
        result.text_output,
        format!(
            "Transfer complete.\nSource: directory `{}` on `local`\nDestination: `C:/dest/tree` on `builder-xp`\nFiles copied: 1\nDirectories copied: 3\nBytes copied: 13\nReplaced existing destination: yes",
            source.display()
        )
    );
    assert_eq!(result.structured_content["source_type"], "directory");
    assert_eq!(result.structured_content["files_copied"], 1);
    assert_eq!(result.structured_content["directories_copied"], 3);
    assert_eq!(result.structured_content["replaced"], true);
}

#[tokio::test]
async fn transfer_files_bundles_multiple_local_sources_for_plain_http_remote_import() {
    let fixture = support::spawn_broker_with_plain_http_stub_daemon().await;
    let file_source = fixture._tempdir.path().join("alpha.txt");
    let directory_source = fixture._tempdir.path().join("tree");
    std::fs::write(&file_source, "alpha\n").unwrap();
    std::fs::create_dir_all(&directory_source).unwrap();
    std::fs::write(directory_source.join("nested.txt"), "nested\n").unwrap();

    let result = fixture
        .call_tool(
            "transfer_files",
            serde_json::json!({
                "sources": [
                    {
                        "target": "local",
                        "path": file_source.display().to_string()
                    },
                    {
                        "target": "local",
                        "path": directory_source.display().to_string()
                    }
                ],
                "destination": {
                    "target": XP_TEST_TARGET,
                    "path": "C:/dest/bundle"
                },
                "overwrite": "replace",
                "create_parent": true
            }),
        )
        .await;

    let capture = fixture
        .last_transfer_import()
        .await
        .expect("transfer import");
    assert_eq!(capture.destination_path, "C:/dest/bundle");
    assert_eq!(capture.source_type, "multiple");
    assert_eq!(capture.compression, "none");
    let paths = read_archive_paths(&capture.body, &capture.compression);
    assert!(paths.contains(&"alpha.txt".to_string()));
    assert!(paths.contains(&"tree".to_string()));
    assert!(paths.contains(&"tree/nested.txt".to_string()));
    assert_eq!(result.structured_content["source_type"], "multiple");
    assert_eq!(result.structured_content["files_copied"], 2);
}

#[tokio::test]
async fn transfer_files_copies_local_file_to_plain_http_remote_as_single_file_tar() {
    let fixture = support::spawn_broker_with_plain_http_stub_daemon().await;
    let source = fixture._tempdir.path().join("source.txt");
    std::fs::write(&source, "hello xp\n").unwrap();

    let result = transfer_single_source(
        &fixture,
        "local",
        source.display(),
        XP_TEST_TARGET,
        "C:/dest/file.txt",
        Some("fail"),
        true,
    )
    .await;

    let capture = fixture
        .last_transfer_import()
        .await
        .expect("transfer import");
    assert_eq!(capture.destination_path, "C:/dest/file.txt");
    assert_eq!(capture.source_type, "file");
    let (path, body) = read_single_file_archive(&capture.body);
    assert_eq!(path, SINGLE_FILE_ENTRY);
    assert_eq!(body, b"hello xp\n");
    assert_eq!(capture.body_len, capture.body.len());
    assert_eq!(result.structured_content["source_type"], "file");
    assert_eq!(result.structured_content["files_copied"], 1);
    assert_eq!(result.structured_content["directories_copied"], 0);
    assert_eq!(result.structured_content["bytes_copied"], 9);
    assert_eq!(result.structured_content["replaced"], false);
}

#[tokio::test]
async fn transfer_files_auto_negotiates_zstd_when_supported() {
    let fixture = support::spawners::spawn_broker_with_stub_daemon().await;
    let source = fixture._tempdir.path().join("source.txt");
    std::fs::write(&source, "hello zstd\n").unwrap();

    let result = transfer_single_source(
        &fixture,
        "local",
        source.display(),
        DEFAULT_TEST_TARGET,
        "/tmp/dest.txt",
        Some("fail"),
        true,
    )
    .await;

    let capture = fixture
        .last_transfer_import()
        .await
        .expect("transfer import");
    assert_eq!(capture.compression, "zstd");
    let decoded = decode_archive(&capture.body, &capture.compression);
    let (path, body) = read_single_file_archive(&decoded);
    assert_eq!(path, SINGLE_FILE_ENTRY);
    assert_eq!(body, b"hello zstd\n");
    assert_eq!(result.structured_content["source_type"], "file");
}

#[tokio::test]
async fn transfer_files_skips_zstd_for_known_compressed_source_names() {
    let fixture = support::spawners::spawn_broker_with_stub_daemon().await;
    let source = fixture._tempdir.path().join("source.zip");
    std::fs::write(&source, "already compressed bytes\n").unwrap();

    transfer_single_source(
        &fixture,
        "local",
        source.display(),
        DEFAULT_TEST_TARGET,
        "/tmp/dest.zip",
        Some("fail"),
        true,
    )
    .await;

    let capture = fixture
        .last_transfer_import()
        .await
        .expect("transfer import");
    assert_eq!(capture.compression, "none");
    let (path, body) = read_single_file_archive(&capture.body);
    assert_eq!(path, SINGLE_FILE_ENTRY);
    assert_eq!(body, b"already compressed bytes\n");
}

#[tokio::test]
async fn transfer_files_falls_back_to_none_when_target_does_not_support_compression() {
    let fixture = support::spawn_broker_with_plain_http_stub_daemon().await;
    let source = fixture._tempdir.path().join("source.txt");
    std::fs::write(&source, "hello xp\n").unwrap();

    let result = transfer_single_source(
        &fixture,
        "local",
        source.display(),
        XP_TEST_TARGET,
        "C:/dest/file.txt",
        Some("fail"),
        true,
    )
    .await;

    let capture = fixture
        .last_transfer_import()
        .await
        .expect("transfer import");
    assert_eq!(capture.compression, "none");
    assert_eq!(result.structured_content["source_type"], "file");
}

#[tokio::test]
async fn transfer_files_rejects_public_compression_field() {
    let fixture = support::spawners::spawn_broker_with_stub_daemon().await;
    let source = fixture._tempdir.path().join("source.txt");
    std::fs::write(&source, "hello zstd\n").unwrap();

    let arguments = serde_json::json!({
        "source": {
            "target": "local",
            "path": source.display().to_string()
        },
        "destination": {
            "target": DEFAULT_TEST_TARGET,
            "path": "/tmp/dest.txt"
        },
        "overwrite": "fail",
        "create_parent": true,
        "compression": "zstd"
    });
    let error = fixture.call_tool_error("transfer_files", arguments).await;

    assert!(error.contains("unknown field `compression`"), "{error}");
}

#[tokio::test]
async fn transfer_files_copies_plain_http_remote_file_to_local_from_single_file_tar() {
    let fixture = support::spawn_broker_with_plain_http_stub_daemon().await;
    fixture
        .set_transfer_export_file_response(b"hello xp\n")
        .await;
    let destination = fixture._tempdir.path().join("dest.txt");

    let result = transfer_single_source(
        &fixture,
        XP_TEST_TARGET,
        "C:/remote/file.txt",
        "local",
        destination.display(),
        Some("replace"),
        true,
    )
    .await;

    assert_eq!(std::fs::read_to_string(&destination).unwrap(), "hello xp\n");
    assert_eq!(result.structured_content["source_type"], "file");
    assert_eq!(result.structured_content["files_copied"], 1);
    assert_eq!(result.structured_content["directories_copied"], 0);
    assert_eq!(result.structured_content["bytes_copied"], 9);
    assert_eq!(result.structured_content["replaced"], false);
}

#[tokio::test]
async fn transfer_files_copies_plain_http_remote_directory_to_local() {
    let fixture = support::spawn_broker_with_plain_http_stub_daemon().await;
    let destination = fixture._tempdir.path().join("dest");

    let result = transfer_single_source(
        &fixture,
        XP_TEST_TARGET,
        "C:/remote-exec/tree",
        "local",
        destination.display(),
        Some("replace"),
        true,
    )
    .await;

    assert_eq!(result.structured_content["source_type"], "directory");
    assert_eq!(result.structured_content["files_copied"], 1);
    assert_eq!(result.structured_content["directories_copied"], 3);
    assert_eq!(result.structured_content["replaced"], false);
    assert_eq!(
        std::fs::read_to_string(destination.join("nested/hello.txt")).unwrap(),
        "hello remote\n"
    );
    assert!(destination.join("nested/empty").is_dir());
}

#[tokio::test]
async fn transfer_files_rejects_remote_directory_entries_that_escape_local_destination() {
    let fixture = support::spawn_broker_with_plain_http_stub_daemon().await;
    fixture
        .set_transfer_export_directory_response(raw_tar_file_with_path("../escape.txt", b"owned\n"))
        .await;
    let destination = fixture._tempdir.path().join("dest");
    let escaped = fixture._tempdir.path().join("escape.txt");

    let error = fixture
        .call_tool_error(
            "transfer_files",
            serde_json::json!({
                "source": {
                    "target": XP_TEST_TARGET,
                    "path": "C:/remote-exec/tree"
                },
                "destination": {
                    "target": "local",
                    "path": destination.display().to_string()
                },
                "overwrite": "replace",
                "create_parent": true
            }),
        )
        .await;

    assert!(
        error.contains("archive path")
            || error.contains("escapes destination")
            || error.contains("unsupported entry")
    );
    assert!(!escaped.exists());
}

#[tokio::test]
async fn transfer_files_rejects_same_local_path_before_mutation() {
    let fixture = support::spawners::spawn_broker_with_stub_daemon().await;
    let source = fixture._tempdir.path().join("same.txt");
    std::fs::write(&source, "hello\n").unwrap();

    let error = transfer_single_source_error(
        &fixture,
        "local",
        source.display(),
        "local",
        source.display(),
        Some("replace"),
        false,
    )
    .await;

    assert!(error.contains("source and destination must differ"));
    assert_eq!(std::fs::read_to_string(&source).unwrap(), "hello\n");
}

#[tokio::test]
async fn transfer_files_local_relay_uses_remote_transfer_endpoints() {
    let fixture = support::spawners::spawn_broker_with_stub_daemon_and_extra_config(
        "local = \"builder-a\"\nenable_transfer_compression = false",
    )
    .await;
    fixture
        .set_transfer_export_file_response(b"relay payload\n")
        .await;
    fixture
        .set_transfer_path_info_response(remote_exec_proto::rpc::TransferPathInfoResponse {
            exists: true,
            is_directory: false,
        })
        .await;

    let result = transfer_single_source(
        &fixture,
        "local",
        "/relay/source.txt",
        "local",
        "/relay/dest.txt",
        Some("replace"),
        true,
    )
    .await;
    assert_eq!(result.structured_content["source_type"], "file");
    assert_eq!(
        fixture.last_transfer_export().await.unwrap().request.path,
        "/relay/source.txt"
    );
    assert_eq!(
        fixture
            .last_transfer_import()
            .await
            .unwrap()
            .destination_path,
        "/relay/dest.txt"
    );
}

#[tokio::test]
async fn transfer_files_rejects_exact_normalized_windows_remote_duplicates_on_non_windows_hosts() {
    let fixture = support::spawners::spawn_broker_with_stub_daemon_platform("windows", false).await;

    let error = transfer_single_source_error(
        &fixture,
        DEFAULT_TEST_TARGET,
        "C:/Work/Artifact.txt",
        DEFAULT_TEST_TARGET,
        r"C:\Work\Artifact.txt",
        Some("replace"),
        true,
    )
    .await;

    assert!(error.contains("source and destination must differ"));
}

#[tokio::test]
async fn transfer_files_allows_case_only_windows_remote_path_differences_on_non_windows_hosts() {
    let fixture = support::spawn_broker_with_plain_http_stub_daemon().await;

    let result = transfer_single_source(
        &fixture,
        XP_TEST_TARGET,
        "C:/Work/Artifact.txt",
        XP_TEST_TARGET,
        r"c:\work\artifact.txt",
        Some("replace"),
        true,
    )
    .await;

    let export = fixture
        .last_transfer_export()
        .await
        .expect("transfer export");
    let import = fixture
        .last_transfer_import()
        .await
        .expect("transfer import");
    assert_eq!(export.request.path, "C:/Work/Artifact.txt");
    assert_eq!(import.destination_path, r"c:\work\artifact.txt");
    assert_eq!(result.structured_content["source_type"], "directory");
}

#[tokio::test]
async fn transfer_files_rejects_msys_and_cygwin_windows_remote_duplicates_after_syntax_normalization()
 {
    let fixture = support::spawners::spawn_broker_with_stub_daemon_platform("windows", false).await;

    let error = transfer_single_source_error(
        &fixture,
        DEFAULT_TEST_TARGET,
        "/c/Work/Artifact.txt",
        DEFAULT_TEST_TARGET,
        "/cygdrive/c/Work/Artifact.txt",
        Some("replace"),
        true,
    )
    .await;

    assert!(error.contains("source and destination must differ"));
}

#[tokio::test]
async fn transfer_files_allows_case_only_single_slash_windows_remote_paths_for_synthetic_posix_roots()
 {
    let fixture = support::spawn_broker_with_plain_http_stub_daemon().await;

    let result = transfer_single_source(
        &fixture,
        XP_TEST_TARGET,
        "/tmp/Artifact.txt",
        XP_TEST_TARGET,
        "/tmp/artifact.txt",
        Some("replace"),
        true,
    )
    .await;

    let export = fixture
        .last_transfer_export()
        .await
        .expect("transfer export");
    let import = fixture
        .last_transfer_import()
        .await
        .expect("transfer import");
    assert_eq!(export.request.path, "/tmp/Artifact.txt");
    assert_eq!(import.destination_path, "/tmp/artifact.txt");
    assert_eq!(result.structured_content["source_type"], "directory");
}

#[cfg(unix)]
#[tokio::test]
async fn transfer_files_still_rejects_windows_paths_for_unix_local_endpoints() {
    let fixture = support::spawners::spawn_broker_with_stub_daemon().await;

    let error = transfer_single_source_error(
        &fixture,
        "local",
        "C:/Work/Artifact.txt",
        "local",
        "/tmp/out.txt",
        Some("fail"),
        true,
    )
    .await;

    assert!(error.contains("is not absolute"));
}

fn transfer_single_source_payload(
    source_target: &str,
    source_path: impl ToString,
    destination_target: &str,
    destination_path: impl ToString,
    overwrite: Option<&str>,
    create_parent: bool,
) -> serde_json::Value {
    let mut payload = serde_json::json!({
        "source": {
            "target": source_target,
            "path": source_path.to_string()
        },
        "destination": {
            "target": destination_target,
            "path": destination_path.to_string()
        },
        "create_parent": create_parent
    });
    if let Some(overwrite) = overwrite {
        payload["overwrite"] = serde_json::Value::String(overwrite.to_string());
    }
    payload
}

async fn transfer_single_source(
    fixture: &support::fixture::BrokerFixture,
    source_target: &str,
    source_path: impl ToString,
    destination_target: &str,
    destination_path: impl ToString,
    overwrite: Option<&str>,
    create_parent: bool,
) -> support::fixture::ToolResult {
    fixture
        .call_tool(
            "transfer_files",
            transfer_single_source_payload(
                source_target,
                source_path,
                destination_target,
                destination_path,
                overwrite,
                create_parent,
            ),
        )
        .await
}

async fn transfer_single_source_error(
    fixture: &support::fixture::BrokerFixture,
    source_target: &str,
    source_path: impl ToString,
    destination_target: &str,
    destination_path: impl ToString,
    overwrite: Option<&str>,
    create_parent: bool,
) -> String {
    fixture
        .call_tool_error(
            "transfer_files",
            transfer_single_source_payload(
                source_target,
                source_path,
                destination_target,
                destination_path,
                overwrite,
                create_parent,
            ),
        )
        .await
}

#[tokio::test]
async fn transfer_files_applies_host_sandbox_to_local_endpoints() {
    let fixture = support::spawners::spawn_broker_with_local_target_and_host_sandbox_for_workdir(
        |local_workdir| {
            let allow = toml::Value::Array(vec![toml::Value::String(
                local_workdir.join("allowed").display().to_string(),
            )]);
            format!(
                r#"[host_sandbox.read]
allow = {allow}
"#
            )
        },
    )
    .await;
    let blocked_source = fixture.local_workdir().join("blocked/source.txt");
    let allowed_destination = fixture.local_workdir().join("allowed/dest.txt");
    std::fs::create_dir_all(blocked_source.parent().unwrap()).unwrap();
    std::fs::create_dir_all(allowed_destination.parent().unwrap()).unwrap();
    std::fs::write(&blocked_source, "hello\n").unwrap();

    let error = fixture
        .call_tool_error(
            "transfer_files",
            serde_json::json!({
                "source": {
                    "target": "local",
                    "path": blocked_source.display().to_string()
                },
                "destination": {
                    "target": "local",
                    "path": allowed_destination.display().to_string()
                },
                "overwrite": "fail",
                "create_parent": false
            }),
        )
        .await;

    assert!(error.contains("read access"), "{error}");
    assert_eq!(std::fs::read_to_string(&blocked_source).unwrap(), "hello\n");
    assert!(!allowed_destination.exists());
}

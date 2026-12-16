mod support;

#[cfg(unix)]
use std::process::Command;

use rmcp::model::PaginatedRequestParams;
use support::fixture::ToolResult;
use support::test_helpers::DEFAULT_TEST_TARGET;

fn local_dir(fixture: &support::fixture::BrokerFixture) -> std::path::PathBuf {
    let path = fixture.local_workdir();
    std::fs::create_dir_all(&path).unwrap();
    path
}

fn authorized_path(value: &std::path::Path) -> String {
    let mut missing = Vec::new();
    let mut probe = value.parent().unwrap_or(value);
    if let Some(name) = value.file_name() {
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

fn transfer_payload(
    source: &std::path::Path,
    destination: &std::path::Path,
    overwrite: Option<&str>,
    create_parent: bool,
) -> serde_json::Value {
    let mut payload = serde_json::json!({
        "source": {
            "target": "local",
            "path": authorized_path(source)
        },
        "destination": {
            "target": "local",
            "path": authorized_path(destination)
        },
        "destination_symlink_mode": "replace",
        "create_parent": create_parent
    });
    if let Some(overwrite) = overwrite {
        payload["overwrite"] = serde_json::Value::String(overwrite.to_string());
    }
    payload
}

async fn transfer(
    fixture: &support::fixture::BrokerFixture,
    source: &std::path::Path,
    destination: &std::path::Path,
    overwrite: Option<&str>,
    create_parent: bool,
) -> ToolResult {
    fixture
        .call_tool(
            "transfer_files",
            transfer_payload(source, destination, overwrite, create_parent),
        )
        .await
}

#[tokio::test]
async fn transfer_files_is_listed_for_mcp_clients() {
    let fixture = support::spawners::spawn_broker_with_stub_daemon().await;
    let tools = fixture
        .client
        .list_tools(Some(PaginatedRequestParams::default()))
        .await
        .expect("list tools");

    let transfer = tools
        .tools
        .iter()
        .find(|tool| tool.name.as_ref() == "remote_transfer_files")
        .expect("transfer_files tool is listed");
    let schema = serde_json::to_value(&transfer.input_schema).unwrap();
    assert_eq!(schema["properties"]["create_parent"]["default"], false);
    assert!(
        !schema["required"]
            .as_array()
            .unwrap()
            .iter()
            .any(|field| field == "create_parent")
    );
    assert_eq!(
        schema["properties"]["destination_symlink_mode"]["default"],
        "follow"
    );
    assert_eq!(
        schema["$defs"]["TransferDestinationSymlinkMode"]["oneOf"][0]["const"],
        "follow"
    );
    assert_eq!(
        schema["$defs"]["TransferDestinationSymlinkMode"]["oneOf"][1]["const"],
        "replace"
    );
    fixture.shutdown().await;
}

#[tokio::test]
async fn unsupported_transfer_endpoints_are_reported_and_rejected_before_opening_streams() {
    let fixture = support::spawners::spawn_broker_with_stub_daemon_without_transfer_support().await;
    let missing_source = local_dir(&fixture).join("missing-source.txt");
    let destination = local_dir(&fixture).join("destination.txt");
    for (source_target, destination_target, side, code) in [
        (
            DEFAULT_TEST_TARGET,
            "local",
            "source",
            "transfer_source_unsupported",
        ),
        (
            "local",
            DEFAULT_TEST_TARGET,
            "destination",
            "transfer_destination_unsupported",
        ),
    ] {
        let result = fixture
            .call_tool_error_result(
                "transfer_files",
                serde_json::json!({
                    "source": {"target": source_target, "path": authorized_path(&missing_source)},
                    "destination": {"target": destination_target, "path": authorized_path(&destination)},
                    "create_parent": false,
                }),
            )
            .await;
        let error = &result.structured_content["error"];
        assert_eq!(error["code"], code, "{error}");
        assert_eq!(error["target"], DEFAULT_TEST_TARGET, "{error}");
        assert_eq!(error["details"]["side"], side, "{error}");
        assert_eq!(
            error["details"]["reason"], "transfer_not_supported",
            "{error}"
        );
    }
    assert!(!destination.exists());
    let targets = fixture
        .call_tool("list_targets", serde_json::json!({}))
        .await;
    let target = targets.structured_content["targets"]
        .as_array()
        .unwrap()
        .iter()
        .find(|target| target["name"] == DEFAULT_TEST_TARGET)
        .unwrap();
    assert_eq!(target["daemon_info"]["supports_transfer"], false);
    assert!(targets.text_output().contains("transfer_files=no"));
    fixture.shutdown().await;
}

#[tokio::test]
async fn transfer_to_legacy_daemon_explains_unsupported_destination_symlink_mode() {
    let fixture = support::spawners::spawn_broker_with_stub_daemon().await;
    let missing_source = local_dir(&fixture).join("missing-source.txt");
    let destination = local_dir(&fixture).join("destination.txt");
    let result = fixture
        .call_tool_error_result(
            "transfer_files",
            serde_json::json!({
                "source": {"target": "local", "path": authorized_path(&missing_source)},
                "destination": {"target": DEFAULT_TEST_TARGET, "path": authorized_path(&destination)},
                "create_parent": false,
            }),
        )
        .await;
    let error = &result.structured_content["error"];
    assert_eq!(error["code"], "transfer_destination_unsupported", "{error}");
    assert_eq!(
        error["details"]["reason"], "destination_symlink_mode_unsupported",
        "{error}"
    );
    let expected = "`destination_symlink_mode=follow` is not supported on protocol version 7.0.";
    assert!(
        error["message"].as_str().unwrap().starts_with(expected),
        "{error}"
    );
    assert!(result.text_output().contains(expected));
    fixture.shutdown().await;
}

#[tokio::test]
async fn transfer_files_copies_local_file_and_reports_summary() {
    let fixture = support::spawners::spawn_broker_with_stub_daemon().await;
    let source = local_dir(&fixture).join("source.txt");
    let destination = local_dir(&fixture).join("dest.txt");
    std::fs::write(&source, "hello\n").unwrap();

    let result = transfer(&fixture, &source, &destination, Some("fail"), false).await;

    assert_eq!(std::fs::read_to_string(&destination).unwrap(), "hello\n");
    assert_eq!(
        result.text_output(),
        format!(
            "Transfer complete.\nSource: file `{}` on `local`\nDestination: `{}` on `local`\nDestination state: created\nResolved destination mode: exact\nDestination symlink mode: replace\nCommitted paths: {}\nFiles copied: 1\nDirectories copied: 0\nBytes copied: 6",
            authorized_path(&source),
            authorized_path(&destination),
            authorized_path(&destination)
        )
    );
    assert_eq!(result.structured_content["destination_state"], "created");
    assert_eq!(
        result.structured_content["resolved_destination_mode"],
        "exact"
    );
    assert_eq!(
        result.structured_content["committed_paths"],
        serde_json::json!([authorized_path(&destination)])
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
        authorized_path(&destination)
    );
    fixture.shutdown().await;
}

#[tokio::test]
async fn transfer_files_defaults_to_merge_overwrite() {
    let fixture = support::spawners::spawn_broker_with_stub_daemon().await;
    let source = local_dir(&fixture).join("source.txt");
    let destination = local_dir(&fixture).join("dest.txt");
    std::fs::write(&source, "new\n").unwrap();
    std::fs::write(&destination, "old\n").unwrap();

    let result = transfer(&fixture, &source, &destination, None, false).await;

    assert_eq!(std::fs::read_to_string(&destination).unwrap(), "new\n");
    assert_eq!(result.structured_content["replaced"], false);
    assert_eq!(result.structured_content["destination_state"], "merged");
    fixture.shutdown().await;
}

#[tokio::test]
async fn transfer_files_requires_an_opt_in_to_create_missing_parents() {
    let fixture = support::spawners::spawn_broker_with_stub_daemon().await;
    let directory = local_dir(&fixture);
    let source = directory.join("source.txt");
    let parent = directory.join("missing");
    let destination = parent.join("dest.txt");
    std::fs::write(&source, "hello\n").unwrap();

    let result = fixture
        .call_tool_error_result(
            "transfer_files",
            serde_json::json!({
                "source": { "target": "local", "path": authorized_path(&source) },
                "destination": { "target": "local", "path": authorized_path(&destination) }
            }),
        )
        .await;

    assert_eq!(
        result.structured_content["error"]["code"],
        "transfer_parent_missing",
        "{}",
        result.text_output()
    );
    assert!(!parent.exists());
    fixture.shutdown().await;
}

#[cfg(unix)]
#[tokio::test]
async fn transfer_files_replace_distinguishes_native_names_from_replacement_characters() {
    use std::ffi::OsString;
    use std::os::unix::ffi::OsStringExt;

    let probe = tempfile::tempdir().unwrap();
    let probe_path = probe
        .path()
        .join(OsString::from_vec(b"non-utf8-probe-\xff".to_vec()));
    if std::fs::write(&probe_path, []).is_err() {
        return;
    }
    let _ = std::fs::remove_file(probe_path);

    let fixture = support::spawners::spawn_broker_with_stub_daemon().await;
    let source = local_dir(&fixture).join("source");
    let destination = local_dir(&fixture).join("destination");
    std::fs::create_dir(&source).unwrap();
    std::fs::create_dir(&destination).unwrap();
    let name = "\u{fffd}.txt";
    let stale = destination.join(OsString::from_vec(b"\xff.txt".to_vec()));
    std::fs::write(source.join(name), b"new").unwrap();
    std::fs::write(&stale, b"stale").unwrap();

    let result = fixture
        .call_tool(
            "transfer_files",
            serde_json::json!({
                "source": {"target": "local", "path": authorized_path(&source)},
                "destination": {"target": "local", "path": authorized_path(&destination)},
                "destination_mode": "exact",
                "overwrite": "replace",
                "create_parent": false
            }),
        )
        .await;

    assert_eq!(result.structured_content["destination_state"], "replaced");
    assert_eq!(std::fs::read(destination.join(name)).unwrap(), b"new");
    assert!(!stale.exists());
    assert_eq!(std::fs::read_dir(&destination).unwrap().count(), 1);
    fixture.shutdown().await;
}

#[tokio::test]
async fn transfer_files_into_directory_resolves_single_source_basename() {
    let fixture = support::spawners::spawn_broker_with_stub_daemon().await;
    let source = local_dir(&fixture).join("artifact.txt");
    let destination = local_dir(&fixture).join("inbox");
    std::fs::write(&source, "artifact\n").unwrap();
    std::fs::create_dir_all(&destination).unwrap();

    let result = fixture
        .call_tool(
            "transfer_files",
            serde_json::json!({
                "source": {
                    "target": "local",
                    "path": authorized_path(&source)
                },
                "destination": {
                    "target": "local",
                    "path": authorized_path(&destination)
                },
                "destination_mode": "into_directory",
                "overwrite": "merge",
                "create_parent": true
            }),
        )
        .await;

    assert_eq!(
        std::fs::read_to_string(destination.join("artifact.txt")).unwrap(),
        "artifact\n"
    );
    assert_eq!(
        result.structured_content["resolved_destination"]["path"],
        authorized_path(&destination.join("artifact.txt"))
    );
    assert_eq!(
        result.structured_content["destination_mode"],
        "into_directory"
    );
    assert_eq!(
        result.structured_content["resolved_destination_mode"],
        "into_directory"
    );
    assert_eq!(
        result.structured_content["committed_paths"],
        serde_json::json!([authorized_path(&destination.join("artifact.txt"))])
    );
    fixture.shutdown().await;
}

#[tokio::test]
async fn transfer_files_auto_mode_treats_existing_directory_as_directory() {
    let fixture = support::spawners::spawn_broker_with_stub_daemon().await;
    let source = local_dir(&fixture).join("source.txt");
    let destination = local_dir(&fixture).join("inbox");
    std::fs::write(&source, "auto\n").unwrap();
    std::fs::create_dir_all(&destination).unwrap();

    let result = transfer(&fixture, &source, &destination, None, false).await;

    assert_eq!(
        std::fs::read_to_string(destination.join("source.txt")).unwrap(),
        "auto\n"
    );
    assert_eq!(
        result.structured_content["resolved_destination"]["path"],
        authorized_path(&destination.join("source.txt"))
    );
    fixture.shutdown().await;
}

#[tokio::test]
async fn transfer_files_excludes_matching_local_directory_entries() {
    let fixture = support::spawners::spawn_broker_with_stub_daemon().await;
    let source = local_dir(&fixture).join("source");
    let destination = local_dir(&fixture).join("dest");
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
                    "path": authorized_path(&source)
                },
                "destination": {
                    "target": "local",
                    "path": authorized_path(&destination)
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
    assert!(!destination.join("logs/app.log").exists());
    assert!(!destination.join(".git").exists());
    assert!(!destination.join("src/a.rs").exists());
    assert_eq!(result.structured_content["source_type"], "directory");
    fixture.shutdown().await;
}

#[cfg(unix)]
#[tokio::test]
async fn transfer_files_skips_local_special_files_with_warning() {
    let fixture = support::spawners::spawn_broker_with_stub_daemon().await;
    let source = local_dir(&fixture).join("source");
    let destination = local_dir(&fixture).join("dest");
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

    let result = transfer(&fixture, &source, &destination, None, false).await;

    assert_eq!(
        std::fs::read_to_string(destination.join("regular.txt")).unwrap(),
        "regular\n"
    );
    assert!(!destination.join("events.fifo").exists());
    assert_eq!(
        result.structured_content["warnings"][0]["code"],
        "transfer_skipped_unsupported_entry"
    );
    assert!(
        result
            .text_output()
            .contains("Skipped unsupported transfer source entry")
    );
    std::fs::remove_file(&fifo).unwrap();
    fixture.shutdown().await;
}

#[tokio::test]
async fn transfer_files_bundles_multiple_local_sources_into_destination_directory() {
    let fixture = support::spawners::spawn_broker_with_stub_daemon().await;
    let file_source = local_dir(&fixture).join("alpha.txt");
    let directory_source = local_dir(&fixture).join("tree");
    let destination = local_dir(&fixture).join("bundle");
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
                        "path": authorized_path(&file_source)
                    },
                    {
                        "target": "local",
                        "path": authorized_path(&directory_source)
                    }
                ],
                "destination": {
                    "target": "local",
                    "path": authorized_path(&destination)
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
    assert_eq!(result.structured_content["source_type"], "multiple");
    assert_eq!(result.structured_content["files_copied"], 2);
    assert_eq!(result.structured_content["directories_copied"], 1);
    fixture.shutdown().await;
}

#[tokio::test]
async fn transfer_files_multi_source_replace_preserves_unrelated_destination_entries() {
    let fixture = support::spawners::spawn_broker_with_stub_daemon().await;
    let file_source = local_dir(&fixture).join("alpha.txt");
    let directory_source = local_dir(&fixture).join("tree");
    let destination = local_dir(&fixture).join("bundle");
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
                        "path": authorized_path(&file_source)
                    },
                    {
                        "target": "local",
                        "path": authorized_path(&directory_source)
                    }
                ],
                "destination": {
                    "target": "local",
                    "path": authorized_path(&destination)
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
    fixture.shutdown().await;
}

#[tokio::test]
async fn transfer_files_rejects_same_local_path_before_mutation() {
    let fixture = support::spawners::spawn_broker_with_stub_daemon().await;
    let path = local_dir(&fixture).join("same.txt");
    std::fs::write(&path, "same\n").unwrap();

    let error = fixture
        .call_tool_error_result(
            "transfer_files",
            transfer_payload(&path, &path, Some("fail"), false),
        )
        .await;

    assert_eq!(
        error.structured_content["error"]["code"],
        "bad_request",
        "{}",
        error.text_output()
    );
    assert_eq!(std::fs::read_to_string(&path).unwrap(), "same\n");
    fixture.shutdown().await;
}

#[cfg(unix)]
#[tokio::test]
async fn transfer_source_io_failure_retains_the_native_cause() {
    let fixture = support::spawners::spawn_broker_with_stub_daemon().await;
    let dir = local_dir(&fixture);
    let parent = dir.join("file");
    std::fs::write(&parent, "not a directory").unwrap();
    let source = parent.join("source");
    let destination = dir.join("destination");
    let native_code = std::fs::symlink_metadata(&source)
        .unwrap_err()
        .raw_os_error()
        .unwrap();
    let result = fixture
        .call_tool_error_result(
            "transfer_files",
            transfer_payload(&source, &destination, None, false),
        )
        .await;

    let error = &result.structured_content["error"];
    assert_eq!(
        error["code"],
        "file_read_failed",
        "{}",
        result.text_output()
    );
    assert_eq!(error["details"]["phase"], "source_read");
    assert_eq!(error["details"]["os_code"], native_code);
    assert!(!destination.exists());
    fixture.shutdown().await;
}

#[tokio::test]
async fn transfer_files_rejects_public_compression_field() {
    let fixture = support::spawners::spawn_broker_with_stub_daemon().await;
    let source = local_dir(&fixture).join("source.txt");
    std::fs::write(&source, "hello zstd\n").unwrap();

    let error = fixture
        .call_tool_error(
            "transfer_files",
            serde_json::json!({
                "source": {
                    "target": "local",
                    "path": authorized_path(&source)
                },
                "destination": {
                    "target": "local",
                    "path": authorized_path(&local_dir(&fixture).join("dest.txt"))
                },
                "overwrite": "fail",
                "create_parent": true,
                "compression": "zstd"
            }),
        )
        .await;

    assert!(error.contains("unknown field `compression`"), "{error}");
    fixture.shutdown().await;
}

#[cfg(not(windows))]
#[tokio::test]
async fn transfer_files_rejects_windows_paths_for_unix_local_endpoints() {
    let fixture = support::spawners::spawn_broker_with_stub_daemon().await;

    let error = fixture
        .call_tool_error_result(
            "transfer_files",
            serde_json::json!({
                "source": {
                    "target": "local",
                    "path": "C:/Work/Artifact.txt"
                },
                "destination": {
                    "target": "local",
                    "path": "/tmp/out.txt"
                },
                "overwrite": "fail",
                "create_parent": true
            }),
        )
        .await;

    assert_eq!(
        error.structured_content["error"]["code"],
        "transfer_path_not_absolute",
        "{}",
        error.text_output()
    );
    fixture.shutdown().await;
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
    let blocked_source = local_dir(&fixture).join("blocked/source.txt");
    let allowed_destination = local_dir(&fixture).join("allowed/dest.txt");
    std::fs::create_dir_all(blocked_source.parent().unwrap()).unwrap();
    std::fs::create_dir_all(allowed_destination.parent().unwrap()).unwrap();
    std::fs::write(&blocked_source, "hello\n").unwrap();

    let error = fixture
        .call_tool_error_result(
            "transfer_files",
            serde_json::json!({
                "source": {
                    "target": "local",
                    "path": authorized_path(&blocked_source)
                },
                "destination": {
                    "target": "local",
                    "path": authorized_path(&allowed_destination)
                },
                "overwrite": "fail",
                "create_parent": false
            }),
        )
        .await;

    assert_eq!(
        error.structured_content["error"]["code"],
        "sandbox_denied",
        "{}",
        error.text_output()
    );
    assert_eq!(std::fs::read_to_string(&blocked_source).unwrap(), "hello\n");
    assert!(!allowed_destination.exists());
    fixture.shutdown().await;
}

#[tokio::test]
async fn transfer_files_round_trips_a_large_file() {
    let fixture = support::spawners::spawn_broker_with_stub_daemon().await;
    let source = local_dir(&fixture).join("large.bin");
    let destination = local_dir(&fixture).join("large-copy.bin");
    let contents: Vec<u8> = (0..200_000).map(|index| (index % 251) as u8).collect();
    std::fs::write(&source, &contents).unwrap();

    let result = transfer(&fixture, &source, &destination, Some("fail"), false).await;

    assert_eq!(std::fs::read(&destination).unwrap(), contents);
    assert_eq!(
        result.structured_content["bytes_copied"],
        contents.len() as u64
    );
    assert_eq!(
        result.structured_content["resolved_destination"]["path"],
        authorized_path(&destination)
    );
    fixture.shutdown().await;
}

#[tokio::test]
async fn transfer_files_enforces_actual_local_byte_limits_and_reports_partial_snapshot() {
    let fixture = support::spawners::spawn_broker_with_local_target_and_extra_config(
        "[local.transfer_limits]\nmax_archive_bytes = 4\nmax_entry_bytes = 2",
    )
    .await;
    let source = local_dir(&fixture).join("too-large.txt");
    let destination = local_dir(&fixture).join("dest.txt");
    std::fs::write(&source, "three").unwrap();
    let result = fixture
        .raw_call_tool(
            "transfer_files",
            transfer_payload(&source, &destination, None, false),
        )
        .await;
    assert!(result.is_error, "{}", result.text_output());
    assert_eq!(
        result.structured_content["error"]["kind"],
        "resource_exhausted"
    );
    assert_eq!(
        result.structured_content["transfer"]["destination"]["kind"],
        "snapshot"
    );
    let partial = &result.structured_content["transfer"]["destination"]["value"];
    assert_eq!(partial["destination_state"], "partial");
    assert_eq!(partial["files"], 0);
    assert_eq!(partial["bytes"], 0);
    assert_eq!(std::fs::read(&destination).unwrap(), b"");
    fixture.shutdown().await;
}

#[tokio::test]
async fn transfer_files_rejects_equivalent_local_file_before_truncating_eight_mib_source() {
    let fixture = support::spawners::spawn_broker_local_only().await;
    let directory = local_dir(&fixture);
    let source = directory.join("large.bin");
    let contents: Vec<u8> = (0..8 * 1024 * 1024)
        .map(|index| (index % 251) as u8)
        .collect();
    std::fs::write(&source, &contents).unwrap();
    let alias = directory.join(".").join("large.bin");
    let input =
        support::transfer::exact_transfer("local", &source, "local", &alias, "merge", false);
    let result = fixture.raw_call_tool("transfer_files", input).await;
    assert!(result.is_error, "{}", result.text_output());
    assert_eq!(result.structured_content["error"]["kind"], "conflict");
    assert_eq!(
        result.structured_content["transfer"]["destination"]["value"]["destination_state"],
        "unchanged"
    );
    #[cfg(unix)]
    {
        let followed = directory.join("source-link");
        std::os::unix::fs::symlink(&source, &followed).unwrap();
        let mut input =
            support::transfer::exact_transfer("local", &followed, "local", &source, "merge", false);
        input["symlink_mode"] = "follow".into();
        let result = fixture.raw_call_tool("transfer_files", input).await;
        assert!(result.is_error, "{}", result.text_output());
        assert_eq!(result.structured_content["error"]["kind"], "conflict");
    }
    assert_eq!(
        std::fs::metadata(&source).unwrap().len(),
        contents.len() as u64
    );
    assert_eq!(std::fs::read(&source).unwrap(), contents);
    fixture.shutdown().await;
}

#[tokio::test]
async fn transfer_files_rejects_directory_overlap_before_creating_parent_or_pruning_source() {
    let fixture = support::spawners::spawn_broker_local_only().await;
    let tree = local_dir(&fixture).join("tree");
    let nested = tree.join("nested");
    std::fs::create_dir_all(&nested).unwrap();
    std::fs::write(tree.join("keep.txt"), "keep").unwrap();
    std::fs::write(nested.join("child.txt"), "child").unwrap();
    let cases = vec![
        (tree.clone(), tree.join(".")),
        (tree.clone(), tree.join("new-parent/destination")),
        (nested.clone(), tree.clone()),
    ];
    for (source, destination) in cases {
        let input = support::transfer::exact_transfer(
            "local",
            &source,
            "local",
            &destination,
            "replace",
            true,
        );
        let result = fixture.raw_call_tool("transfer_files", input).await;
        assert!(result.is_error, "{}", result.text_output());
        assert_eq!(result.structured_content["error"]["kind"], "conflict");
        assert_eq!(
            result.structured_content["transfer"]["destination"]["value"]["destination_state"],
            "unchanged"
        );
        assert_eq!(std::fs::read(tree.join("keep.txt")).unwrap(), b"keep");
        assert_eq!(std::fs::read(nested.join("child.txt")).unwrap(), b"child");
        assert!(!tree.join("new-parent").exists());
    }
    fixture.shutdown().await;
}

#[tokio::test]
async fn transfer_files_replace_authorizes_denied_descendants_for_prune_and_type_change() {
    let fixture =
        support::spawners::spawn_broker_with_local_target_and_host_sandbox_for_workdir(|workdir| {
            let denied = toml::Value::Array(vec![
                toml::Value::String(workdir.join("pruned/protected").display().to_string()),
                toml::Value::String(workdir.join("type-change/protected").display().to_string()),
            ]);
            format!("[host_sandbox.write]\ndeny = {denied}")
        })
        .await;
    let root = local_dir(&fixture);
    let source_tree = root.join("source-tree");
    std::fs::create_dir_all(&source_tree).unwrap();
    std::fs::write(source_tree.join("new.txt"), "new").unwrap();
    let source_file = root.join("source-file");
    std::fs::write(&source_file, "replacement").unwrap();
    for (source, destination) in [
        (source_tree, root.join("pruned")),
        (source_file, root.join("type-change")),
    ] {
        std::fs::create_dir_all(destination.join("protected")).unwrap();
        std::fs::write(destination.join("protected/secret.txt"), "secret").unwrap();
        let input = support::transfer::exact_transfer(
            "local",
            &source,
            "local",
            &destination,
            "replace",
            false,
        );
        let result = fixture.raw_call_tool("transfer_files", input).await;
        assert!(result.is_error, "{}", result.text_output());
        assert_eq!(
            result.structured_content["error"]["kind"],
            "permission_denied"
        );
        assert_eq!(
            std::fs::read(destination.join("protected/secret.txt")).unwrap(),
            b"secret"
        );
    }
    fixture.shutdown().await;
}

#[cfg(unix)]
#[tokio::test]
async fn transfer_files_replaces_destination_symlink_without_writing_its_referent() {
    let fixture = support::spawners::spawn_broker_local_only().await;
    let root = local_dir(&fixture);
    let source = root.join("source.txt");
    let outside = fixture._tempdir.path().join("outside.txt");
    std::fs::write(&source, "incoming").unwrap();
    std::fs::write(&outside, "outside").unwrap();
    for overwrite in ["merge", "replace"] {
        let destination = root.join(format!("destination-{overwrite}"));
        std::os::unix::fs::symlink(&outside, &destination).unwrap();
        let result = transfer(&fixture, &source, &destination, Some(overwrite), false).await;
        assert_eq!(result.structured_content["files_copied"], 1);
        assert!(
            !std::fs::symlink_metadata(&destination)
                .unwrap()
                .file_type()
                .is_symlink()
        );
        assert_eq!(std::fs::read(&destination).unwrap(), b"incoming");
        assert_eq!(std::fs::read(&outside).unwrap(), b"outside");
    }
    fixture.shutdown().await;
}

#[cfg(unix)]
#[tokio::test]
async fn transfer_files_default_destination_symlink_mode_follows_file_and_directory_targets() {
    let fixture = support::spawners::spawn_broker_local_only().await;
    let root = local_dir(&fixture);
    let source = root.join("source.txt");
    std::fs::write(&source, "incoming").unwrap();

    let file_target = root.join("file-target.txt");
    let file_link = root.join("file-link");
    std::fs::write(&file_target, "old").unwrap();
    std::os::unix::fs::symlink(&file_target, &file_link).unwrap();
    let file_result = fixture
        .call_tool(
            "transfer_files",
            serde_json::json!({
                "source": {"target": "local", "path": source.display().to_string()},
                "destination": {"target": "local", "path": file_link.display().to_string()},
                "create_parent": false
            }),
        )
        .await;
    assert_eq!(
        file_result.structured_content["destination_symlink_mode"],
        "follow"
    );
    assert_eq!(std::fs::read(&file_target).unwrap(), b"incoming");
    assert!(
        std::fs::symlink_metadata(&file_link)
            .unwrap()
            .file_type()
            .is_symlink()
    );

    let directory_target = root.join("directory-target");
    let directory_link = root.join("directory-link");
    std::fs::create_dir_all(&directory_target).unwrap();
    std::os::unix::fs::symlink(&directory_target, &directory_link).unwrap();
    let directory_result = fixture
        .call_tool(
            "transfer_files",
            serde_json::json!({
                "source": {"target": "local", "path": source.display().to_string()},
                "destination": {"target": "local", "path": directory_link.display().to_string()},
                "create_parent": false
            }),
        )
        .await;
    assert_eq!(
        directory_result.structured_content["resolved_destination_mode"],
        "into_directory"
    );
    assert_eq!(
        std::fs::read(directory_target.join("source.txt")).unwrap(),
        b"incoming"
    );
    assert!(
        std::fs::symlink_metadata(&directory_link)
            .unwrap()
            .file_type()
            .is_symlink()
    );
    fixture.shutdown().await;
}

#[cfg(unix)]
#[tokio::test]
async fn transfer_files_fail_treats_a_dangling_destination_symlink_as_existing() {
    let fixture = support::spawners::spawn_broker_local_only().await;
    let root = local_dir(&fixture);
    let source = root.join("source.txt");
    let destination = root.join("dangling");
    let referent = root.join("missing-referent");
    std::fs::write(&source, "incoming").unwrap();
    std::os::unix::fs::symlink(&referent, &destination).unwrap();
    let result = fixture
        .raw_call_tool(
            "transfer_files",
            transfer_payload(&source, &destination, Some("fail"), false),
        )
        .await;
    assert!(result.is_error, "{}", result.text_output());
    assert_eq!(result.structured_content["error"]["kind"], "conflict");
    assert_eq!(
        result.structured_content["transfer"]["destination"]["value"]["destination_state"],
        "unchanged"
    );
    assert!(
        std::fs::symlink_metadata(&destination)
            .unwrap()
            .file_type()
            .is_symlink()
    );
    assert!(!referent.exists());
    fixture.shutdown().await;
}

#[cfg(unix)]
#[tokio::test]
async fn transfer_files_replaces_a_symlink_to_source_directory_as_a_leaf() {
    let fixture = support::spawners::spawn_broker_local_only().await;
    let tree = local_dir(&fixture).join("source-tree");
    let destination = local_dir(&fixture).join("destination-link");
    std::fs::create_dir_all(&tree).unwrap();
    std::fs::write(tree.join("keep.txt"), "keep").unwrap();
    std::os::unix::fs::symlink(&tree, &destination).unwrap();
    let mut input =
        support::transfer::exact_transfer("local", &tree, "local", &destination, "replace", false);
    input["destination_symlink_mode"] = "replace".into();
    fixture.call_tool("transfer_files", input).await;
    assert!(
        !std::fs::symlink_metadata(&destination)
            .unwrap()
            .file_type()
            .is_symlink()
    );
    assert_eq!(
        std::fs::read(destination.join("keep.txt")).unwrap(),
        b"keep"
    );
    assert_eq!(std::fs::read(tree.join("keep.txt")).unwrap(), b"keep");
    std::fs::write(destination.join("keep.txt"), "independent").unwrap();
    assert_eq!(std::fs::read(tree.join("keep.txt")).unwrap(), b"keep");
    fixture.shutdown().await;
}

#[cfg(unix)]
#[tokio::test]
async fn transfer_files_follow_copies_sibling_aliases_and_rejects_an_ancestor_cycle() {
    let fixture = support::spawners::spawn_broker_local_only().await;
    let root = local_dir(&fixture);
    let source = root.join("source");
    std::fs::create_dir_all(source.join("real")).unwrap();
    std::fs::write(source.join("real/contents.txt"), "contents").unwrap();
    std::os::unix::fs::symlink("real", source.join("first-alias")).unwrap();
    std::os::unix::fs::symlink("real", source.join("second-alias")).unwrap();
    let destination = root.join("copied");
    let mut input =
        support::transfer::exact_transfer("local", &source, "local", &destination, "fail", false);
    input["symlink_mode"] = "follow".into();
    fixture.call_tool("transfer_files", input).await;
    for directory in ["real", "first-alias", "second-alias"] {
        assert_eq!(
            std::fs::read(destination.join(directory).join("contents.txt")).unwrap(),
            b"contents"
        );
        assert!(
            !std::fs::symlink_metadata(destination.join(directory))
                .unwrap()
                .file_type()
                .is_symlink()
        );
    }
    std::os::unix::fs::symlink("..", source.join("real/cycle")).unwrap();
    let mut input = support::transfer::exact_transfer(
        "local",
        &source,
        "local",
        &root.join("cycle-copy"),
        "fail",
        false,
    );
    input["symlink_mode"] = "follow".into();
    let result = fixture.raw_call_tool("transfer_files", input).await;
    assert!(result.is_error, "{}", result.text_output());
    assert!(
        result.text_output().contains("cycle"),
        "{}",
        result.text_output()
    );
    fixture.shutdown().await;
}

#[cfg(unix)]
#[tokio::test]
async fn transfer_files_preserves_posix_backslash_components_and_root_names() {
    let fixture = support::spawners::spawn_broker_local_only().await;
    let root = local_dir(&fixture);
    let source = root.join("root\\name");
    std::fs::create_dir_all(source.join("a")).unwrap();
    std::fs::write(source.join("a\\b"), "backslash").unwrap();
    std::fs::write(source.join("a/b"), "nested").unwrap();
    let destination = root.join("container");
    let mut input =
        support::transfer::exact_transfer("local", &source, "local", &destination, "fail", true);
    input["destination_mode"] = "into_directory".into();
    let result = fixture.call_tool("transfer_files", input).await;
    let copied = destination.join("root\\name");
    assert_eq!(std::fs::read(copied.join("a\\b")).unwrap(), b"backslash");
    assert_eq!(std::fs::read(copied.join("a/b")).unwrap(), b"nested");
    assert_eq!(
        result.structured_content["committed_paths"],
        serde_json::json!([authorized_path(&copied)])
    );
    fixture.shutdown().await;
}

#[cfg(unix)]
#[tokio::test]
async fn transfer_files_finalizes_readonly_directory_modes_after_children_and_replace_prune() {
    let fixture = support::spawners::spawn_broker_local_only().await;
    let root = local_dir(&fixture);
    let source = root.join("readonly-tree");
    std::fs::create_dir_all(source.join("nested")).unwrap();
    std::fs::write(source.join("nested/contents.txt"), "contents").unwrap();
    support::transfer::make_directory_readonly(&source.join("nested"));
    support::transfer::make_directory_readonly(&source);
    for overwrite in ["fail", "replace"] {
        let destination = root.join(format!("copied-{overwrite}"));
        if overwrite == "replace" {
            std::fs::create_dir_all(destination.join("nested/stale")).unwrap();
            std::fs::write(destination.join("nested/stale/old.txt"), "old").unwrap();
        }
        fixture
            .call_tool(
                "transfer_files",
                support::transfer::exact_transfer(
                    "local",
                    &source,
                    "local",
                    &destination,
                    overwrite,
                    false,
                ),
            )
            .await;
        assert_eq!(
            std::fs::read(destination.join("nested/contents.txt")).unwrap(),
            b"contents"
        );
        assert!(!destination.join("nested/stale").exists());
        support::transfer::assert_readonly_directory(&destination);
        support::transfer::assert_readonly_directory(&destination.join("nested"));
        support::transfer::restore_writable_directory(&destination);
        support::transfer::restore_writable_directory(&destination.join("nested"));
    }
    support::transfer::restore_writable_directory(&source);
    support::transfer::restore_writable_directory(&source.join("nested"));
    fixture.shutdown().await;
}

#[tokio::test]
async fn transfer_files_counts_empty_entries_across_roots_and_keeps_limits_private() {
    let fixture = support::spawners::spawn_broker_with_local_target_and_extra_config(
        "[local.transfer_limits]\nmax_entries = 3",
    )
    .await;
    let root = local_dir(&fixture);
    let first = root.join("first");
    let second = root.join("second");
    for directory in [&first, &second] {
        std::fs::create_dir_all(directory).unwrap();
        std::fs::write(directory.join("empty.txt"), b"").unwrap();
    }
    let mut input = support::transfer::exact_transfer(
        "local",
        &first,
        "local",
        &root.join("copy"),
        "fail",
        true,
    );
    fixture.call_tool("transfer_files", input.clone()).await;
    input.as_object_mut().unwrap().remove("source");
    input["sources"] = serde_json::json!([
        {"target": "local", "path": first.display().to_string()},
        {"target": "local", "path": second.display().to_string()}
    ]);
    input["destination"]["path"] = root.join("multi").display().to_string().into();
    input["destination_mode"] = "into_directory".into();
    let result = fixture.raw_call_tool("transfer_files", input).await;
    assert!(result.is_error, "{}", result.text_output());
    assert_eq!(
        result.structured_content["error"]["kind"],
        "resource_exhausted"
    );
    assert!(
        result.text_output().contains("max_entries"),
        "{}",
        result.text_output()
    );
    assert!(result.structured_content["transfer"]["destination"]["value"].is_object());
    assert_eq!(
        std::fs::metadata(root.join("multi/first/empty.txt"))
            .unwrap()
            .len(),
        0
    );
    assert!(!root.join("multi/second/empty.txt").exists());
    let targets = fixture
        .call_tool("list_targets", serde_json::json!({}))
        .await;
    support::transfer::assert_no_transfer_limits(&targets.structured_content);
    fixture.shutdown().await;
}

#[cfg(unix)]
#[tokio::test]
async fn transfer_files_counts_preserved_symlinks_as_entries() {
    let fixture = support::spawners::spawn_broker_with_local_target_and_extra_config(
        "[local.transfer_limits]\nmax_entries = 2",
    )
    .await;
    let root = local_dir(&fixture);
    let source = root.join("source");
    std::fs::create_dir_all(&source).unwrap();
    std::os::unix::fs::symlink("missing", source.join("first-link")).unwrap();
    fixture
        .call_tool(
            "transfer_files",
            support::transfer::exact_transfer(
                "local",
                &source,
                "local",
                &root.join("one-link"),
                "fail",
                false,
            ),
        )
        .await;
    std::os::unix::fs::symlink("missing", source.join("second-link")).unwrap();
    let result = fixture
        .raw_call_tool(
            "transfer_files",
            support::transfer::exact_transfer(
                "local",
                &source,
                "local",
                &root.join("two-links"),
                "fail",
                false,
            ),
        )
        .await;
    assert!(result.is_error, "{}", result.text_output());
    assert_eq!(
        result.structured_content["error"]["kind"],
        "resource_exhausted"
    );
    assert!(
        result.text_output().contains("max_entries"),
        "{}",
        result.text_output()
    );
    fixture.shutdown().await;
}

#[tokio::test]
async fn transfer_files_path_budget_counts_wire_utf8_bytes() {
    let fixture = support::spawners::spawn_broker_with_local_target_and_extra_config(
        "[local.transfer_limits]\nmax_path_bytes = 3",
    )
    .await;
    let root = local_dir(&fixture);
    let source = root.join("s");
    std::fs::create_dir_all(&source).unwrap();
    let within = source.join("éa");
    std::fs::write(&within, "within").unwrap();
    fixture
        .call_tool(
            "transfer_files",
            support::transfer::exact_transfer(
                "local",
                &source,
                "local",
                &root.join("d"),
                "fail",
                false,
            ),
        )
        .await;
    assert_eq!(std::fs::read(root.join("d/éa")).unwrap(), b"within");
    std::fs::write(source.join("éé"), "over").unwrap();
    let result = fixture
        .raw_call_tool(
            "transfer_files",
            support::transfer::exact_transfer(
                "local",
                &source,
                "local",
                &root.join("e"),
                "fail",
                false,
            ),
        )
        .await;
    assert!(result.is_error, "{}", result.text_output());
    assert_eq!(
        result.structured_content["error"]["kind"],
        "resource_exhausted"
    );
    assert!(
        result.text_output().contains("max_path_bytes"),
        "{}",
        result.text_output()
    );
    assert!(result.structured_content["transfer"]["destination"]["value"].is_object());
    assert!(!root.join("e/éé").exists());
    fixture.shutdown().await;
}

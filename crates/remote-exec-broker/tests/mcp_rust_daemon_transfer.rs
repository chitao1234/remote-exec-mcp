#![allow(dead_code, unused_imports)]

#[path = "multi_target/support.rs"]
mod support;

use support::spawn_mux_cluster;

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

#[tokio::test]
async fn transfer_files_streams_from_local_to_remote_daemon() {
    let cluster = spawn_mux_cluster().await;
    let source = cluster.broker._tempdir.path().join("local.txt");
    let destination = cluster.daemon_b.workdir.join("remote.txt");
    std::fs::write(&source, "local payload\n").unwrap();

    let result = cluster
        .broker
        .call_tool(
            "transfer_files",
            serde_json::json!({
                "source": {
                    "target": "local",
                    "path": path_text(&source)
                },
                "destination": {
                    "target": cluster.daemon_b.target,
                    "path": path_text(&destination)
                },
                "destination_mode": "exact",
                "create_parent": true
            }),
        )
        .await;

    assert_eq!(
        std::fs::read_to_string(&destination).unwrap(),
        "local payload\n"
    );
    assert_eq!(result.structured_content["files_copied"], 1);
    cluster.shutdown().await;
}

#[tokio::test]
async fn transfer_files_streams_from_remote_daemon_to_local() {
    let cluster = spawn_mux_cluster().await;
    let source = cluster.daemon_a.workdir.join("remote.txt");
    let destination = cluster.broker._tempdir.path().join("local.txt");
    std::fs::write(&source, "remote payload\n").unwrap();

    let result = cluster
        .broker
        .call_tool(
            "transfer_files",
            serde_json::json!({
                "source": {
                    "target": cluster.daemon_a.target,
                    "path": path_text(&source)
                },
                "destination": {
                    "target": "local",
                    "path": path_text(&destination)
                },
                "destination_mode": "exact",
                "create_parent": true
            }),
        )
        .await;

    assert_eq!(
        std::fs::read_to_string(&destination).unwrap(),
        "remote payload\n"
    );
    assert_eq!(result.structured_content["files_copied"], 1);
    cluster.shutdown().await;
}

#[tokio::test]
async fn transfer_files_streams_directory_between_rust_daemons() {
    let cluster = spawn_mux_cluster().await;
    let source = cluster.daemon_a.workdir.join("source");
    let destination = cluster.daemon_b.workdir.join("dest");
    std::fs::create_dir_all(source.join("nested")).unwrap();
    std::fs::write(source.join("top.txt"), "top\n").unwrap();
    std::fs::write(source.join("nested/child.txt"), "child\n").unwrap();

    let result = cluster
        .broker
        .call_tool(
            "transfer_files",
            serde_json::json!({
                "source": {
                    "target": cluster.daemon_a.target,
                    "path": path_text(&source)
                },
                "destination": {
                    "target": cluster.daemon_b.target,
                    "path": path_text(&destination)
                },
                "create_parent": false
            }),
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
    assert_eq!(result.structured_content["files_copied"], 2);
    assert_eq!(result.structured_content["directories_copied"], 2);
    assert_eq!(result.structured_content["source_type"], "directory");
    assert_eq!(
        result.structured_content["resolved_destination"]["path"],
        path_text(&destination)
    );
    cluster.shutdown().await;
}

#[cfg(unix)]
#[tokio::test]
async fn transfer_files_rejects_non_utf8_remote_names_and_keeps_the_target_usable() {
    use std::ffi::OsString;
    use std::os::unix::ffi::OsStringExt;
    use support::shared::transfer::exact_transfer;

    let cluster = spawn_mux_cluster().await;
    let source = cluster.daemon_a.workdir.join("source");
    let destination = cluster.daemon_b.workdir.join("destination");
    std::fs::create_dir(&source).unwrap();
    let native_name = OsString::from_vec(b"bad-\xff.txt".to_vec());
    if std::fs::write(source.join(&native_name), b"must retain its name").is_err() {
        cluster.shutdown().await;
        return;
    }

    let result = cluster
        .broker
        .raw_call_tool(
            "transfer_files",
            exact_transfer(
                &cluster.daemon_a.target,
                &source,
                &cluster.daemon_b.target,
                &destination,
                "merge",
                false,
            ),
        )
        .await;
    assert!(result.is_error, "{}", result.text_output());
    assert_eq!(
        result.structured_content["error"]["code"], "transfer_source_unsupported",
        "{}",
        result.structured_content
    );
    assert_eq!(
        result.structured_content["error"]["details"]["reason"],
        "non_utf8_path"
    );
    assert!(!destination.join("bad-\u{fffd}.txt").exists());
    assert_eq!(
        std::fs::read(source.join(&native_name)).unwrap(),
        b"must retain its name"
    );

    let ordinary = cluster.daemon_a.workdir.join("ordinary.txt");
    let copied = cluster.daemon_b.workdir.join("copied.txt");
    std::fs::write(&ordinary, b"still usable").unwrap();
    let recovered = cluster
        .broker
        .call_tool(
            "transfer_files",
            exact_transfer(
                &cluster.daemon_a.target,
                &ordinary,
                &cluster.daemon_b.target,
                &copied,
                "fail",
                false,
            ),
        )
        .await;
    assert_eq!(recovered.structured_content["files_copied"], 1);
    assert_eq!(std::fs::read(&copied).unwrap(), b"still usable");
    cluster.shutdown().await;
}

#[cfg(unix)]
#[tokio::test]
async fn transfer_files_applies_rust_daemon_root_symlink_modes_and_reports_skipped_children() {
    use std::io::ErrorKind;
    use std::os::unix::fs::symlink;
    use support::shared::transfer::exact_transfer;

    let cluster = spawn_mux_cluster().await;
    let source = cluster.daemon_a.workdir.join("source");
    std::fs::create_dir(&source).unwrap();
    std::fs::write(source.join("target"), b"payload").unwrap();
    let link = source.join("link");
    symlink("target", &link).unwrap();

    for mode in ["preserve", "follow", "skip"] {
        let destination = cluster.daemon_b.workdir.join(mode);
        let mut input = exact_transfer(
            cluster.daemon_a.target.as_str(),
            &link,
            cluster.daemon_b.target.as_str(),
            &destination,
            "merge",
            false,
        );
        input["symlink_mode"] = mode.into();
        let result = cluster.broker.raw_call_tool("transfer_files", input).await;
        if mode == "skip" {
            assert!(result.is_error, "{}", result.text_output());
            assert_eq!(
                result.structured_content["error"]["code"],
                "transfer_source_unsupported"
            );
            assert_eq!(
                std::fs::symlink_metadata(destination).unwrap_err().kind(),
                ErrorKind::NotFound
            );
        } else {
            assert!(!result.is_error, "{}", result.text_output());
            assert_eq!(result.structured_content["files_copied"], 1);
            if mode == "preserve" {
                assert_eq!(
                    std::fs::read_link(destination).unwrap(),
                    std::path::Path::new("target")
                );
            } else {
                assert!(std::fs::symlink_metadata(&destination).unwrap().is_file());
                assert_eq!(std::fs::read(destination).unwrap(), b"payload");
            }
        }
    }

    let destination = cluster.daemon_b.workdir.join("tree");
    let mut input = exact_transfer(
        cluster.daemon_a.target.as_str(),
        &source,
        cluster.daemon_b.target.as_str(),
        &destination,
        "merge",
        false,
    );
    input["symlink_mode"] = "skip".into();
    let result = cluster.broker.call_tool("transfer_files", input).await;
    assert_eq!(result.structured_content["files_copied"], 1);
    assert_eq!(
        std::fs::read(destination.join("target")).unwrap(),
        b"payload"
    );
    assert_eq!(
        std::fs::symlink_metadata(destination.join("link"))
            .unwrap_err()
            .kind(),
        ErrorKind::NotFound
    );
    let warnings = result.structured_content["warnings"].as_array().unwrap();
    assert_eq!(warnings.len(), 1);
    assert_eq!(warnings[0]["code"], "transfer_skipped_symlink");
    assert!(warnings[0]["message"].as_str().unwrap().contains("link"));
    cluster.shutdown().await;
}

#[tokio::test]
async fn transfer_files_places_multiple_remote_sources_into_destination_directory() {
    let cluster = spawn_mux_cluster().await;
    let first = cluster.daemon_a.workdir.join("first.txt");
    let second = cluster.daemon_a.workdir.join("second.txt");
    let destination = cluster.daemon_b.workdir.join("bundle");
    std::fs::write(&first, "first\n").unwrap();
    std::fs::write(&second, "second\n").unwrap();

    let result = cluster
        .broker
        .call_tool(
            "transfer_files",
            serde_json::json!({
                "sources": [
                    {
                        "target": cluster.daemon_a.target,
                        "path": path_text(&first)
                    },
                    {
                        "target": cluster.daemon_a.target,
                        "path": path_text(&second)
                    }
                ],
                "destination": {
                    "target": cluster.daemon_b.target,
                    "path": path_text(&destination)
                },
                "overwrite": "fail",
                "create_parent": false
            }),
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
    assert_eq!(result.structured_content["source_type"], "multiple");
    assert_eq!(result.structured_content["files_copied"], 2);
    cluster.shutdown().await;
}

#[tokio::test]
async fn transfer_files_rejects_mixed_source_targets() {
    let cluster = spawn_mux_cluster().await;
    let first = cluster.daemon_a.workdir.join("first.txt");
    let second = cluster.daemon_b.workdir.join("second.txt");
    std::fs::write(&first, "first\n").unwrap();
    std::fs::write(&second, "second\n").unwrap();
    let destination = cluster.daemon_b.workdir.join("bundle");

    let error = cluster
        .broker
        .call_tool_error(
            "transfer_files",
            serde_json::json!({
                "sources": [
                    {
                        "target": cluster.daemon_a.target,
                        "path": path_text(&first)
                    },
                    {
                        "target": cluster.daemon_b.target,
                        "path": path_text(&second)
                    }
                ],
                "destination": {
                    "target": cluster.daemon_b.target,
                    "path": path_text(&destination)
                },
                "create_parent": true
            }),
        )
        .await;

    assert!(error.contains("same target"), "{error}");
    cluster.shutdown().await;
}

#[tokio::test]
async fn transfer_files_fail_reports_partial_committed_roots() {
    let cluster = spawn_mux_cluster().await;
    let first = cluster.daemon_a.workdir.join("first.txt");
    let second = cluster.daemon_a.workdir.join("second.txt");
    let destination = cluster.daemon_b.workdir.join("bundle");
    std::fs::create_dir_all(&destination).unwrap();
    std::fs::write(&first, "first\n").unwrap();
    std::fs::write(&second, "second\n").unwrap();
    std::fs::write(destination.join("second.txt"), "existing\n").unwrap();

    let result = cluster
        .broker
        .raw_call_tool(
            "transfer_files",
            serde_json::json!({
                "sources": [
                    {
                        "target": cluster.daemon_a.target,
                        "path": path_text(&first)
                    },
                    {
                        "target": cluster.daemon_a.target,
                        "path": path_text(&second)
                    }
                ],
                "destination": {
                    "target": cluster.daemon_b.target,
                    "path": path_text(&destination)
                },
                "overwrite": "fail",
                "create_parent": false
            }),
        )
        .await;

    assert!(result.is_error, "{}", result.text_output());
    let outcome = &result.structured_content["transfer"]["destination"];
    assert_eq!(outcome["kind"], "snapshot");
    assert_eq!(outcome["value"]["destination_state"], "partial");
    let committed = outcome["value"]["committed_roots"].as_array().unwrap();
    assert_eq!(committed.len(), 1);
    assert_eq!(committed[0], path_text(&destination.join("first.txt")));
    assert_eq!(
        std::fs::read_to_string(destination.join("first.txt")).unwrap(),
        "first\n"
    );
    assert_eq!(
        std::fs::read_to_string(destination.join("second.txt")).unwrap(),
        "existing\n"
    );
    cluster.shutdown().await;
}

#[tokio::test]
async fn transfer_files_replace_removes_unwritten_remote_entries() {
    let cluster = spawn_mux_cluster().await;
    let source = cluster.daemon_a.workdir.join("source");
    let destination = cluster.daemon_b.workdir.join("dest");
    std::fs::create_dir_all(&source).unwrap();
    std::fs::create_dir_all(destination.join("stale")).unwrap();
    std::fs::write(source.join("keep.txt"), "keep\n").unwrap();
    std::fs::write(destination.join("keep.txt"), "old\n").unwrap();
    std::fs::write(destination.join("stale/old.txt"), "old\n").unwrap();

    let result = cluster
        .broker
        .call_tool(
            "transfer_files",
            serde_json::json!({
                "source": {
                    "target": cluster.daemon_a.target,
                    "path": path_text(&source)
                },
                "destination": {
                    "target": cluster.daemon_b.target,
                    "path": path_text(&destination)
                },
                "destination_mode": "exact",
                "overwrite": "replace",
                "create_parent": false
            }),
        )
        .await;

    assert_eq!(
        std::fs::read_to_string(destination.join("keep.txt")).unwrap(),
        "keep\n"
    );
    assert!(!destination.join("stale").exists());
    assert_eq!(result.structured_content["replaced"], true);
    cluster.shutdown().await;
}

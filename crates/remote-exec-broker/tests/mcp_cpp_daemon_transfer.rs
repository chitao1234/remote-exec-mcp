#[path = "support/mod.rs"]
mod support;

use remote_exec_broker::ToolResponse;
use support::cpp_daemon::{CPP_TARGET, CppDaemonBrokerFixture};

#[tokio::test]
async fn transfer_files_streams_directory_over_cpp_mux() {
    let Some(fixture) = CppDaemonBrokerFixture::spawn_mux().await else {
        return;
    };

    let source = fixture.daemon_workdir().join("source-tree");
    let destination = fixture.daemon_workdir().join("copied-tree");
    std::fs::create_dir_all(source.join("nested")).unwrap();
    std::fs::write(source.join("top.txt"), "top\n").unwrap();
    std::fs::write(source.join("nested/child.txt"), "child\n").unwrap();

    let result = fixture
        .client
        .call_tool(
            "transfer_files",
            &serde_json::json!({
                "source": {
                    "target": CPP_TARGET,
                    "path": source.display().to_string()
                },
                "destination": {
                    "target": CPP_TARGET,
                    "path": destination.display().to_string()
                },
                "create_parent": true
            }),
        )
        .await
        .unwrap();

    assert_tool_ok(&result, "transfer_files");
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
}

#[tokio::test]
async fn transfer_files_replaces_existing_directory_over_cpp_mux() {
    let Some(fixture) = CppDaemonBrokerFixture::spawn_mux().await else {
        return;
    };

    let source = fixture.daemon_workdir().join("source-tree");
    let destination = fixture.daemon_workdir().join("copied-tree");
    std::fs::create_dir_all(&source).unwrap();
    std::fs::create_dir_all(destination.join("stale")).unwrap();
    std::fs::write(source.join("keep.txt"), "keep\n").unwrap();
    std::fs::write(destination.join("keep.txt"), "old\n").unwrap();
    std::fs::write(destination.join("stale/old.txt"), "old\n").unwrap();

    let result = fixture
        .client
        .call_tool(
            "transfer_files",
            &serde_json::json!({
                "source": {
                    "target": CPP_TARGET,
                    "path": source.display().to_string()
                },
                "destination": {
                    "target": CPP_TARGET,
                    "path": destination.display().to_string()
                },
                "destination_mode": "exact",
                "overwrite": "replace",
                "create_parent": true
            }),
        )
        .await
        .unwrap();

    assert_tool_ok(&result, "transfer_files");
    assert_eq!(
        std::fs::read_to_string(destination.join("keep.txt")).unwrap(),
        "keep\n"
    );
    assert!(!destination.join("stale").exists());
    assert_eq!(result.structured_content["replaced"], true);
}

fn assert_tool_ok(result: &ToolResponse, tool: &str) {
    assert!(!result.is_error, "{tool} failed: {}", result.text_output);
}

#[cfg(unix)]
#[tokio::test]
async fn transfer_files_preserves_symlinks_over_cpp_mux() {
    let Some(fixture) = CppDaemonBrokerFixture::spawn_mux().await else {
        return;
    };

    let source = fixture.daemon_workdir().join("source-tree");
    let destination = fixture.daemon_workdir().join("copied-tree");
    std::fs::create_dir_all(&source).unwrap();
    std::fs::write(source.join("top.txt"), "top\n").unwrap();
    std::os::unix::fs::symlink("top.txt", source.join("link.txt")).unwrap();

    let result = fixture
        .client
        .call_tool(
            "transfer_files",
            &serde_json::json!({
                "source": {
                    "target": CPP_TARGET,
                    "path": source.display().to_string()
                },
                "destination": {
                    "target": CPP_TARGET,
                    "path": destination.display().to_string()
                },
                "destination_mode": "exact",
                "overwrite": "merge",
                "create_parent": true
            }),
        )
        .await
        .unwrap();

    assert_tool_ok(&result, "transfer_files");
    assert_eq!(
        std::fs::read_to_string(destination.join("top.txt")).unwrap(),
        "top\n"
    );
    let link = std::fs::symlink_metadata(destination.join("link.txt")).unwrap();
    assert!(link.file_type().is_symlink());
    assert_eq!(
        std::fs::read_link(destination.join("link.txt")).unwrap(),
        std::path::PathBuf::from("top.txt")
    );
    assert_eq!(result.structured_content["files_copied"], 2);
}

#[tokio::test]
async fn transfer_files_cpp_rejects_equivalent_roots_before_mutation() {
    let Some(fixture) = CppDaemonBrokerFixture::spawn_mux().await else {
        return;
    };
    let root = fixture.daemon_workdir();
    let source = root.join("source.bin");
    let contents = vec![0x63; 256 * 1024];
    std::fs::write(&source, &contents).unwrap();
    let tree = root.join("tree");
    std::fs::create_dir_all(&tree).unwrap();
    std::fs::write(tree.join("keep.txt"), "keep").unwrap();
    for (source, destination) in [
        (source.clone(), root.join(".").join("source.bin")),
        (tree.clone(), tree.join("new-parent/destination")),
    ] {
        let result = fixture
            .client
            .call_tool(
                "transfer_files",
                &support::transfer::exact_transfer(
                    CPP_TARGET,
                    &source,
                    CPP_TARGET,
                    &destination,
                    "replace",
                    true,
                ),
            )
            .await
            .unwrap();
        assert!(result.is_error, "{}", result.text_output);
        assert_eq!(result.structured_content["error"]["kind"], "conflict");
        assert_eq!(
            result.structured_content["error"]["details"]["partial"]["destination_state"],
            "unchanged"
        );
    }
    assert_eq!(std::fs::read(&source).unwrap(), contents);
    assert_eq!(std::fs::read(tree.join("keep.txt")).unwrap(), b"keep");
    assert!(!tree.join("new-parent").exists());
}

#[tokio::test]
async fn transfer_files_cpp_replace_preserves_denied_descendants() {
    let Some(fixture) =
        CppDaemonBrokerFixture::spawn_mux_with_daemon_config_for_workdir(|workdir| {
            format!(
                "sandbox_write_deny = {};{}\n",
                workdir.join("pruned/protected").display(),
                workdir.join("type-change/protected").display()
            )
        })
        .await
    else {
        return;
    };
    let root = fixture.daemon_workdir();
    let source_tree = fixture.local_workdir().join("source-tree");
    std::fs::create_dir_all(&source_tree).unwrap();
    std::fs::write(source_tree.join("new.txt"), "new").unwrap();
    let source_file = fixture.local_workdir().join("source-file");
    std::fs::write(&source_file, "replacement").unwrap();
    for (source, destination) in [
        (source_tree, root.join("pruned")),
        (source_file, root.join("type-change")),
    ] {
        std::fs::create_dir_all(destination.join("protected")).unwrap();
        std::fs::write(destination.join("protected/secret.txt"), "secret").unwrap();
        let result = fixture
            .client
            .call_tool(
                "transfer_files",
                &support::transfer::exact_transfer(
                    "local",
                    &source,
                    CPP_TARGET,
                    &destination,
                    "replace",
                    false,
                ),
            )
            .await
            .unwrap();
        assert!(result.is_error, "{}", result.text_output);
        assert_eq!(
            result.structured_content["error"]["kind"],
            "permission_denied"
        );
        assert_eq!(
            std::fs::read(destination.join("protected/secret.txt")).unwrap(),
            b"secret"
        );
    }
}

#[cfg(unix)]
#[tokio::test]
async fn transfer_files_cpp_replaces_symlink_leaf_and_fail_preserves_dangling_link() {
    let Some(fixture) = CppDaemonBrokerFixture::spawn_mux().await else {
        return;
    };
    let source = fixture.local_workdir().join("source.txt");
    let outside = fixture.local_workdir().join("outside.txt");
    std::fs::write(&source, "incoming").unwrap();
    std::fs::write(&outside, "outside").unwrap();
    for overwrite in ["merge", "replace"] {
        let destination = fixture
            .daemon_workdir()
            .join(format!("destination-{overwrite}"));
        std::os::unix::fs::symlink(&outside, &destination).unwrap();
        let result = fixture
            .client
            .call_tool(
                "transfer_files",
                &support::transfer::exact_transfer(
                    "local",
                    &source,
                    CPP_TARGET,
                    &destination,
                    overwrite,
                    false,
                ),
            )
            .await
            .unwrap();
        assert_tool_ok(&result, "transfer_files");
        assert!(
            !std::fs::symlink_metadata(&destination)
                .unwrap()
                .file_type()
                .is_symlink()
        );
        assert_eq!(std::fs::read(&destination).unwrap(), b"incoming");
        assert_eq!(std::fs::read(&outside).unwrap(), b"outside");
    }
    let destination = fixture.daemon_workdir().join("dangling");
    let referent = fixture.local_workdir().join("missing-referent");
    std::os::unix::fs::symlink(&referent, &destination).unwrap();
    let result = fixture
        .client
        .call_tool(
            "transfer_files",
            &support::transfer::exact_transfer(
                "local",
                &source,
                CPP_TARGET,
                &destination,
                "fail",
                false,
            ),
        )
        .await
        .unwrap();
    assert!(result.is_error, "{}", result.text_output);
    assert_eq!(result.structured_content["error"]["kind"], "conflict");
    assert_eq!(
        result.structured_content["error"]["details"]["partial"]["destination_state"],
        "unchanged"
    );
    assert!(
        std::fs::symlink_metadata(&destination)
            .unwrap()
            .file_type()
            .is_symlink()
    );
    assert!(!referent.exists());
}

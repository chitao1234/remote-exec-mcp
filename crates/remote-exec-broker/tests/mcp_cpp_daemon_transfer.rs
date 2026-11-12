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

#[path = "support/mod.rs"]
mod support;

use remote_exec_broker::ToolResponse;
use support::cpp_daemon::{CPP_TARGET, CppDaemonBrokerFixture};

#[tokio::test]
#[ignore = "requires a built C++ daemon; run this target with --ignored"]
async fn transfer_files_streams_directory_over_cpp_mux() {
    let fixture = CppDaemonBrokerFixture::spawn_mux().await;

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

    // Cross the implementation boundary too: a C++ -> C++ roundtrip can hide
    // incorrect platform metadata that only the Rust importer applies.
    let downloaded = fixture.local_workdir().join("downloaded-tree");
    let result = fixture
        .client
        .call_tool(
            "transfer_files",
            &support::transfer::exact_transfer(
                CPP_TARGET,
                &destination,
                "local",
                &downloaded,
                "fail",
                false,
            ),
        )
        .await
        .unwrap();
    assert_tool_ok(&result, "transfer_files from C++ to Rust");
    assert_eq!(std::fs::read(downloaded.join("top.txt")).unwrap(), b"top\n");
    assert_eq!(
        std::fs::read(downloaded.join("nested/child.txt")).unwrap(),
        b"child\n"
    );
    assert_eq!(std::fs::read_dir(&downloaded).unwrap().count(), 2);
    assert_eq!(
        std::fs::read_dir(downloaded.join("nested"))
            .unwrap()
            .count(),
        1
    );
    fixture.shutdown().await;
}

#[tokio::test]
#[ignore = "requires a built C++ daemon; run this target with --ignored"]
async fn transfer_files_replaces_existing_directory_over_cpp_mux() {
    let fixture = CppDaemonBrokerFixture::spawn_mux().await;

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
    fixture.shutdown().await;
}

fn assert_tool_ok(result: &ToolResponse, tool: &str) {
    assert!(!result.is_error, "{tool} failed: {}", result.text_output());
}

#[cfg(unix)]
#[tokio::test]
#[ignore = "requires a built C++ daemon with system GBK iconv support"]
async fn cpp_posix_filename_encoding_crosses_mcp_and_rust_transfer_boundaries() {
    use std::ffi::OsStr;
    use std::os::unix::ffi::OsStrExt;

    let fixture =
        CppDaemonBrokerFixture::spawn_mux_with_daemon_config("posix_filename_encoding = GBK\n")
            .await;
    let native_root = fixture
        .daemon_workdir()
        .join(OsStr::from_bytes(b"\xD6\xD0\xCE\xC4"));
    let wire_root = fixture.daemon_workdir().join("中文");
    if let Err(error) = std::fs::create_dir(&native_root) {
        if error.raw_os_error() == Some(nix::libc::EILSEQ) {
            eprintln!("[ SKIPPED ] non-UTF-8 filename integration test (filesystem limitation)");
            fixture.shutdown().await;
            return;
        }
        panic!("unable to create native non-UTF-8 test directory: {error}");
    }
    // C2 A3 is valid in both encodings: GBK gives 拢, UTF-8 gives £.
    // The daemon must consistently use its selected codeset for this name.
    let native_name = OsStr::from_bytes(b"\xC2\xA3.txt");
    std::fs::write(native_root.join(native_name), b"native bytes\n").unwrap();
    std::os::unix::fs::symlink(native_name, native_root.join("link")).unwrap();

    let patched = fixture
        .client
        .call_tool(
            "apply_patch",
            &serde_json::json!({
                "target": CPP_TARGET,
                "workdir": wire_root,
                "input": "*** Begin Patch\n*** Add File: 新.txt\n+patched\n*** End Patch\n",
            }),
        )
        .await
        .unwrap();
    assert_tool_ok(&patched, "patch native filename");
    assert!(patched.text_output().contains("新.txt"));
    assert_eq!(
        std::fs::read(native_root.join(OsStr::from_bytes(b"\xD0\xC2.txt"))).unwrap(),
        b"patched\n"
    );

    let executed = fixture
        .client
        .call_tool(
            "exec_command",
            &serde_json::json!({
                "target": CPP_TARGET, "workdir": wire_root,
                "cmd": "printf cwd-ok > exec-marker; printf cwd-ok",
                "login": false, "yield_time_ms": 5000,
            }),
        )
        .await
        .unwrap();
    assert_tool_ok(&executed, "exec native workdir");
    assert!(executed.text_output().contains("cwd-ok"));
    assert_eq!(
        std::fs::read(native_root.join("exec-marker")).unwrap(),
        b"cwd-ok"
    );

    let rejected = fixture
        .client
        .call_tool(
            "exec_command",
            &serde_json::json!({
                "target": CPP_TARGET, "workdir": fixture.daemon_workdir().join("😀"),
                "cmd": "printf must-not-run", "login": false,
            }),
        )
        .await
        .unwrap();
    assert!(rejected.is_error);
    assert_eq!(
        rejected.structured_content["error"]["code"],
        "invalid_workdir"
    );
    assert_eq!(
        rejected.structured_content["error"]["details"]["reason"],
        "filename_encoding"
    );

    let downloaded = fixture.local_workdir().join("中文");
    let result = fixture
        .client
        .call_tool(
            "transfer_files",
            &support::transfer::exact_transfer(
                CPP_TARGET,
                &wire_root,
                "local",
                &downloaded,
                "fail",
                false,
            ),
        )
        .await
        .unwrap();
    assert_tool_ok(&result, "GBK C++ to UTF-8 Rust");
    assert_eq!(
        std::fs::read(downloaded.join("拢.txt")).unwrap(),
        b"native bytes\n"
    );
    assert!(!downloaded.join("£.txt").exists());
    assert_eq!(
        std::fs::read_link(downloaded.join("link")).unwrap(),
        std::path::Path::new("拢.txt")
    );

    let received = fixture.daemon_workdir().join("received");
    let uploaded = fixture
        .client
        .call_tool(
            "transfer_files",
            &serde_json::json!({
                "source": {"target": "local", "path": downloaded},
                "destination": {"target": CPP_TARGET, "path": received},
                "destination_mode": "into_directory", "create_parent": true,
            }),
        )
        .await
        .unwrap();
    assert_tool_ok(&uploaded, "UTF-8 Rust to GBK C++");
    let received_root = received.join(OsStr::from_bytes(b"\xD6\xD0\xCE\xC4"));
    assert_eq!(
        std::fs::read(received_root.join(native_name)).unwrap(),
        b"native bytes\n"
    );
    assert_eq!(
        std::fs::read_link(received_root.join("link"))
            .unwrap()
            .as_os_str(),
        native_name
    );
    assert_eq!(
        uploaded.structured_content["committed_paths"][0],
        received.join("中文").to_str().unwrap()
    );

    let copied = fixture.daemon_workdir().join("中文-copy");
    let result = fixture
        .client
        .call_tool(
            "transfer_files",
            &support::transfer::exact_transfer(
                CPP_TARGET, &wire_root, CPP_TARGET, &copied, "fail", false,
            ),
        )
        .await
        .unwrap();
    assert_tool_ok(&result, "GBK same endpoint copy");
    assert_eq!(
        std::fs::read(
            fixture
                .daemon_workdir()
                .join(OsStr::from_bytes(b"\xD6\xD0\xCE\xC4-copy"))
                .join(native_name),
        )
        .unwrap(),
        b"native bytes\n"
    );
    fixture.shutdown().await;
}

#[tokio::test]
#[ignore = "requires a built C++ daemon; run this target with --ignored"]
async fn concurrent_large_transfers_share_the_cpp_link_with_a_control_request() {
    let fixture = CppDaemonBrokerFixture::spawn_mux().await;
    let source = fixture.daemon_workdir().join("large-source.bin");
    let uploaded = fixture.daemon_workdir().join("large-upload.bin");
    let downloaded = fixture.local_workdir().join("large-download.bin");
    let expected = vec![0x73; 12 * 1024 * 1024 + 17];
    std::fs::write(&source, &expected).unwrap();
    let upload =
        support::transfer::exact_transfer("local", &source, CPP_TARGET, &uploaded, "merge", true);
    let download =
        support::transfer::exact_transfer(CPP_TARGET, &source, "local", &downloaded, "merge", true);
    let command = serde_json::json!({
        "target": CPP_TARGET,
        "cmd": if cfg!(windows) { "echo shared-link-ready" } else { "printf shared-link-ready" },
        "login": false,
        "yield_time_ms": 5000,
    });
    let (upload, download, control) =
        tokio::time::timeout(std::time::Duration::from_secs(30), async {
            tokio::join!(
                fixture.client.call_tool("transfer_files", &upload),
                fixture.client.call_tool("transfer_files", &download),
                fixture.client.call_tool("exec_command", &command),
            )
        })
        .await
        .expect("both transfer directions and a control request must finish on one link");
    assert_tool_ok(&upload.unwrap(), "large upload");
    assert_tool_ok(&download.unwrap(), "large download");
    let control = control.unwrap();
    assert_tool_ok(&control, "exec during transfer");
    assert!(control.text_output().contains("shared-link-ready"));
    assert_eq!(std::fs::read(uploaded).unwrap(), expected);
    assert_eq!(std::fs::read(downloaded).unwrap(), expected);
    fixture.shutdown().await;
}

#[cfg(unix)]
#[tokio::test]
#[ignore = "requires a built C++ daemon; run this target with --ignored"]
async fn skipped_entry_diagnostics_do_not_hide_a_completed_transfer() {
    let fixture = CppDaemonBrokerFixture::spawn_mux().await;
    // Exercise both Rust host and C++ exporters through the public broker tool.
    for target in ["local", CPP_TARGET] {
        let source = fixture.daemon_workdir().join(format!("warnings-{target}"));
        let destination = fixture
            .daemon_workdir()
            .join(format!("warnings-copy-{target}"));
        std::fs::create_dir_all(&source).unwrap();
        std::fs::write(
            source.join("retained.txt"),
            "copied despite skipped entries",
        )
        .unwrap();
        for i in 0..600 {
            std::os::unix::fs::symlink("retained.txt", source.join(format!("link-{i}"))).unwrap();
        }
        let result = fixture
            .client
            .call_tool(
                "transfer_files",
                &serde_json::json!({
                    "source": { "target": target, "path": source },
                    "destination": { "target": "local", "path": destination },
                    "symlink_mode": "skip",
                    "create_parent": true,
                }),
            )
            .await
            .unwrap();
        assert_tool_ok(&result, "transfer_files");
        assert_eq!(
            std::fs::read_to_string(destination.join("retained.txt")).unwrap(),
            "copied despite skipped entries"
        );
        let warnings = result.structured_content["warnings"].as_array().unwrap();
        assert!(warnings.len() < 600);
        assert_eq!(
            warnings
                .iter()
                .filter(|warning| warning["code"] == "transfer_warnings_omitted")
                .count(),
            1
        );
        assert!(
            result
                .text_output()
                .contains("additional transfer warnings")
        );
    }
    fixture.shutdown().await;
}

#[cfg(unix)]
#[tokio::test]
#[ignore = "requires a built C++ daemon; run this target with --ignored"]
async fn transfer_files_preserves_symlinks_over_cpp_mux() {
    let fixture = CppDaemonBrokerFixture::spawn_mux().await;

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
    fixture.shutdown().await;
}

#[tokio::test]
#[ignore = "requires a built C++ daemon; run this target with --ignored"]
async fn transfer_files_cpp_rejects_equivalent_roots_before_mutation() {
    let fixture = CppDaemonBrokerFixture::spawn_mux().await;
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
        assert!(result.is_error, "{}", result.text_output());
        assert_eq!(result.structured_content["error"]["kind"], "conflict");
        assert_eq!(
            result.structured_content["transfer"]["destination"]["value"]["destination_state"],
            "unchanged"
        );
    }
    assert_eq!(std::fs::read(&source).unwrap(), contents);
    assert_eq!(std::fs::read(tree.join("keep.txt")).unwrap(), b"keep");
    assert!(!tree.join("new-parent").exists());
    fixture.shutdown().await;
}

#[tokio::test]
#[ignore = "requires a built C++ daemon; run this target with --ignored"]
async fn transfer_files_cpp_replace_preserves_denied_descendants() {
    let fixture = CppDaemonBrokerFixture::spawn_mux_with_daemon_config_for_workdir(|workdir| {
        format!(
            "sandbox_write_deny = {};{}\n",
            workdir.join("pruned/protected").display(),
            workdir.join("type-change/protected").display()
        )
    })
    .await;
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
#[ignore = "requires a built C++ daemon; run this target with --ignored"]
async fn transfer_files_cpp_replaces_symlink_leaf_and_fail_preserves_dangling_link() {
    let fixture = CppDaemonBrokerFixture::spawn_mux().await;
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
#[ignore = "requires a built C++ daemon; run this target with --ignored"]
async fn transfer_files_cpp_followed_root_file_delivers_the_whole_target() {
    let fixture = CppDaemonBrokerFixture::spawn_mux().await;
    let source = fixture.daemon_workdir().join("link");
    let target = fixture.daemon_workdir().join("target");
    let contents = b"0123456789abcdefghijklmnopqrstuvwxyz";
    std::fs::write(&target, contents).unwrap();
    std::os::unix::fs::symlink("target", &source).unwrap();
    let destination = fixture.local_workdir().join("copied.txt");
    let mut input = support::transfer::exact_transfer(
        CPP_TARGET,
        &source,
        "local",
        &destination,
        "fail",
        false,
    );
    input["symlink_mode"] = "follow".into();
    let result = fixture
        .client
        .call_tool("transfer_files", &input)
        .await
        .unwrap();
    assert_tool_ok(&result, "transfer_files");
    assert_eq!(std::fs::read(&destination).unwrap(), contents);
    assert_eq!(result.structured_content["bytes_copied"], 36);
    fixture.shutdown().await;
}

#[cfg(unix)]
#[tokio::test]
#[ignore = "requires a built C++ daemon; run this target with --ignored"]
async fn transfer_files_cpp_follow_copies_sibling_aliases_and_rejects_a_cycle() {
    let fixture = CppDaemonBrokerFixture::spawn_mux().await;
    let source = fixture.daemon_workdir().join("source");
    std::fs::create_dir_all(source.join("real")).unwrap();
    std::fs::write(source.join("real/contents.txt"), "contents").unwrap();
    std::os::unix::fs::symlink("real", source.join("first-alias")).unwrap();
    std::os::unix::fs::symlink("real", source.join("second-alias")).unwrap();
    let destination = fixture.local_workdir().join("copied");
    let mut input = support::transfer::exact_transfer(
        CPP_TARGET,
        &source,
        "local",
        &destination,
        "fail",
        false,
    );
    input["symlink_mode"] = "follow".into();
    let result = fixture
        .client
        .call_tool("transfer_files", &input)
        .await
        .unwrap();
    assert_tool_ok(&result, "transfer_files");
    for directory in ["real", "first-alias", "second-alias"] {
        assert_eq!(
            std::fs::read(destination.join(directory).join("contents.txt")).unwrap(),
            b"contents"
        );
    }
    std::os::unix::fs::symlink("..", source.join("real/cycle")).unwrap();
    let mut input = support::transfer::exact_transfer(
        CPP_TARGET,
        &source,
        "local",
        &fixture.local_workdir().join("cycle-copy"),
        "fail",
        false,
    );
    input["symlink_mode"] = "follow".into();
    let result = fixture
        .client
        .call_tool("transfer_files", &input)
        .await
        .unwrap();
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
#[ignore = "requires a built C++ daemon; run this target with --ignored"]
async fn transfer_files_preserves_posix_backslash_names_in_both_cpp_directions() {
    let fixture = CppDaemonBrokerFixture::spawn_mux().await;
    let source = fixture.local_workdir().join("root\\name");
    std::fs::create_dir_all(source.join("a")).unwrap();
    std::fs::write(source.join("a\\b"), "backslash").unwrap();
    std::fs::write(source.join("a/b"), "nested").unwrap();
    let container = fixture.daemon_workdir().join("container");
    let mut input =
        support::transfer::exact_transfer("local", &source, CPP_TARGET, &container, "fail", true);
    input["destination_mode"] = "into_directory".into();
    let result = fixture
        .client
        .call_tool("transfer_files", &input)
        .await
        .unwrap();
    assert_tool_ok(&result, "transfer_files");
    let remote = container.join("root\\name");
    assert_eq!(std::fs::read(remote.join("a\\b")).unwrap(), b"backslash");
    assert_eq!(std::fs::read(remote.join("a/b")).unwrap(), b"nested");
    let restored = fixture.local_workdir().join("restored");
    let result = fixture
        .client
        .call_tool(
            "transfer_files",
            &support::transfer::exact_transfer(
                CPP_TARGET, &remote, "local", &restored, "fail", false,
            ),
        )
        .await
        .unwrap();
    assert_tool_ok(&result, "transfer_files");
    assert_eq!(std::fs::read(restored.join("a\\b")).unwrap(), b"backslash");
    assert_eq!(std::fs::read(restored.join("a/b")).unwrap(), b"nested");
    fixture.shutdown().await;
}

#[cfg(unix)]
#[tokio::test]
#[ignore = "requires a built C++ daemon; run this target with --ignored"]
async fn transfer_files_preserves_readonly_directory_modes_in_both_cpp_directions() {
    let fixture = CppDaemonBrokerFixture::spawn_mux().await;
    let source = fixture.local_workdir().join("readonly-tree");
    std::fs::create_dir_all(source.join("nested")).unwrap();
    std::fs::write(source.join("nested/contents.txt"), "contents").unwrap();
    support::transfer::make_directory_readonly(&source.join("nested"));
    support::transfer::make_directory_readonly(&source);
    let remote = fixture.daemon_workdir().join("copied");
    std::fs::create_dir_all(remote.join("nested/stale")).unwrap();
    std::fs::write(remote.join("nested/stale/old.txt"), "old").unwrap();
    let result = fixture
        .client
        .call_tool(
            "transfer_files",
            &support::transfer::exact_transfer(
                "local", &source, CPP_TARGET, &remote, "replace", false,
            ),
        )
        .await
        .unwrap();
    assert_tool_ok(&result, "transfer_files");
    assert!(!remote.join("nested/stale").exists());
    support::transfer::assert_readonly_directory(&remote);
    support::transfer::assert_readonly_directory(&remote.join("nested"));
    let restored = fixture.local_workdir().join("restored");
    let result = fixture
        .client
        .call_tool(
            "transfer_files",
            &support::transfer::exact_transfer(
                CPP_TARGET, &remote, "local", &restored, "fail", false,
            ),
        )
        .await
        .unwrap();
    assert_tool_ok(&result, "transfer_files");
    assert_eq!(
        std::fs::read(restored.join("nested/contents.txt")).unwrap(),
        b"contents"
    );
    support::transfer::assert_readonly_directory(&restored);
    support::transfer::assert_readonly_directory(&restored.join("nested"));
    for tree in [&source, &remote, &restored] {
        support::transfer::restore_writable_directory(tree);
        support::transfer::restore_writable_directory(&tree.join("nested"));
    }
    fixture.shutdown().await;
}

#[cfg(unix)]
#[tokio::test]
#[ignore = "requires a built C++ daemon; run this target with --ignored"]
async fn transfer_files_cpp_default_destination_symlink_mode_follows_file_and_directory_targets() {
    let fixture = CppDaemonBrokerFixture::spawn_mux().await;
    let local = fixture.local_workdir();
    let remote = fixture.daemon_workdir();

    let file_source = local.join("file-source.txt");
    let file_target = remote.join("file-target.txt");
    let file_link = remote.join("file-link");
    std::fs::write(&file_source, "file-through-link").unwrap();
    std::fs::write(&file_target, "old").unwrap();
    std::os::unix::fs::symlink(&file_target, &file_link).unwrap();
    let file_result = fixture
        .client
        .call_tool(
            "transfer_files",
            &serde_json::json!({
                "source": {"target": "local", "path": file_source.display().to_string()},
                "destination": {"target": CPP_TARGET, "path": file_link.display().to_string()},
                "create_parent": false
            }),
        )
        .await
        .unwrap();
    assert_tool_ok(
        &file_result,
        "transfer file through C++ destination symlink",
    );
    assert_eq!(
        file_result.structured_content["destination_symlink_mode"],
        "follow"
    );
    assert_eq!(std::fs::read(&file_target).unwrap(), b"file-through-link");
    assert!(
        std::fs::symlink_metadata(&file_link)
            .unwrap()
            .file_type()
            .is_symlink()
    );

    let directory_source = local.join("directory-source");
    let directory_target = remote.join("directory-target");
    let directory_link = remote.join("directory-link");
    std::fs::create_dir_all(&directory_source).unwrap();
    std::fs::write(directory_source.join("child.txt"), "directory-through-link").unwrap();
    std::fs::create_dir_all(&directory_target).unwrap();
    std::os::unix::fs::symlink(&directory_target, &directory_link).unwrap();
    let directory_result = fixture
        .client
        .call_tool(
            "transfer_files",
            &serde_json::json!({
                "source": {"target": "local", "path": directory_source.display().to_string()},
                "destination": {"target": CPP_TARGET, "path": directory_link.display().to_string()},
                "create_parent": false
            }),
        )
        .await
        .unwrap();
    assert_tool_ok(
        &directory_result,
        "transfer directory through C++ destination symlink",
    );
    assert_eq!(
        directory_result.structured_content["resolved_destination_mode"],
        "into_directory"
    );
    assert_eq!(
        std::fs::read(directory_target.join("directory-source/child.txt")).unwrap(),
        b"directory-through-link"
    );
    assert!(
        std::fs::symlink_metadata(&directory_link)
            .unwrap()
            .file_type()
            .is_symlink()
    );
    fixture.shutdown().await;
}

#[tokio::test]
#[ignore = "requires a built C++ daemon; run this target with --ignored"]
async fn transfer_files_entry_budget_is_enforced_by_the_endpoint_that_owns_it() {
    for (source_target, destination_target, daemon_limit, local_limit) in [
        (CPP_TARGET, "local", 2, 20),
        ("local", CPP_TARGET, 2, 20),
        (CPP_TARGET, "local", 20, 2),
        ("local", CPP_TARGET, 20, 2),
    ] {
        let fixture = CppDaemonBrokerFixture::spawn_with_daemon_and_broker_config(
            &format!("transfer_max_entries = {daemon_limit}\n"),
            &format!("[local.transfer_limits]\nmax_entries = {local_limit}\n"),
        )
        .await;
        let source_root = if source_target == CPP_TARGET {
            fixture.daemon_workdir()
        } else {
            fixture.local_workdir()
        };
        let destination_root = if destination_target == CPP_TARGET {
            fixture.daemon_workdir()
        } else {
            fixture.local_workdir()
        };
        let source = source_root.join("s");
        std::fs::create_dir_all(&source).unwrap();
        std::fs::write(source.join("a"), b"").unwrap();
        std::fs::write(source.join("b"), b"").unwrap();
        let destination = destination_root.join("d");
        let result = fixture
            .client
            .call_tool(
                "transfer_files",
                &support::transfer::exact_transfer(
                    source_target,
                    &source,
                    destination_target,
                    &destination,
                    "fail",
                    false,
                ),
            )
            .await
            .unwrap();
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
        let partial = &result.structured_content["transfer"]["destination"]["value"];
        assert!(partial.is_object(), "{}", result.structured_content);
        let completed_files = partial["files"].as_u64().unwrap();
        assert!(completed_files <= 1, "{}", result.structured_content);
        let written = [destination.join("a"), destination.join("b")]
            .iter()
            .filter(|path| path.exists())
            .count();
        assert_eq!(written as u64, completed_files);
        assert!(written < 2);
        let listed = fixture
            .client
            .call_tool("list_targets", &serde_json::json!({}))
            .await
            .unwrap();
        assert_tool_ok(&listed, "list_targets");
        support::transfer::assert_no_transfer_limits(&listed.structured_content);
        fixture.shutdown().await;
    }
}

#[tokio::test]
#[ignore = "requires a built C++ daemon; run this target with --ignored"]
async fn transfer_files_cpp_path_budget_applies_at_source_and_destination() {
    for (source_target, destination_target) in [(CPP_TARGET, "local"), ("local", CPP_TARGET)] {
        let fixture =
            CppDaemonBrokerFixture::spawn_mux_with_daemon_config("transfer_max_path_bytes = 3\n")
                .await;
        let source_root = if source_target == CPP_TARGET {
            fixture.daemon_workdir()
        } else {
            fixture.local_workdir()
        };
        let destination_root = if destination_target == CPP_TARGET {
            fixture.daemon_workdir()
        } else {
            fixture.local_workdir()
        };
        let source = source_root.join("s");
        std::fs::create_dir_all(&source).unwrap();
        std::fs::write(source.join("aaa"), "within").unwrap();
        let destination = destination_root.join("d");
        let result = fixture
            .client
            .call_tool(
                "transfer_files",
                &support::transfer::exact_transfer(
                    source_target,
                    &source,
                    destination_target,
                    &destination,
                    "fail",
                    false,
                ),
            )
            .await
            .unwrap();
        assert_tool_ok(&result, "transfer_files");
        std::fs::write(source.join("long"), "over").unwrap();
        let destination = destination_root.join("e");
        let result = fixture
            .client
            .call_tool(
                "transfer_files",
                &support::transfer::exact_transfer(
                    source_target,
                    &source,
                    destination_target,
                    &destination,
                    "fail",
                    false,
                ),
            )
            .await
            .unwrap();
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
        assert!(!destination.join("long").exists());
        fixture.shutdown().await;
    }
}

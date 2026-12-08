#![cfg(unix)]
#![allow(dead_code, unused_imports)]

//! C89 and Rust daemon transfer interoperability.
//!
//! ```sh
//! make -C crates/remote-exec-daemon-c89 posix
//! cargo test -p remote-exec-broker --test mcp_c89_rust_daemon_transfer -- --ignored
//! ```

#[path = "multi_target/support.rs"]
mod support;

use std::path::PathBuf;
use std::process::Stdio;
use std::time::Duration;

use serde_json::{Value, json};
use support::DaemonFixture;
use support::shared::broker_process::BrokerProcess;

const C89_TARGET: &str = "c89-target";
const RUST_TARGET: &str = "rust-target";
const C89_DAEMON_ID: &str = "00000000-0000-4000-8000-0000000000c1";

fn daemon_binary() -> PathBuf {
    if let Some(path) = std::env::var_os("REMOTE_EXEC_C89_DAEMON").map(PathBuf::from) {
        assert!(
            path.is_file(),
            "REMOTE_EXEC_C89_DAEMON is not a file: {}",
            path.display()
        );
        return path;
    }
    let path = std::path::Path::new(env!("CARGO_MANIFEST_DIR"))
        .join("../remote-exec-daemon-c89/build/posix/bin/remote-exec-daemon-c89");
    assert!(
        path.is_file(),
        "build the C89 POSIX daemon with `make -C crates/remote-exec-daemon-c89 posix`: {}",
        path.display()
    );
    path
}

struct MixedDeployment {
    tempdir: tempfile::TempDir,
    broker: BrokerProcess,
    c89: tokio::process::Child,
    rust: DaemonFixture,
}

impl MixedDeployment {
    async fn spawn() -> Self {
        let tempdir = tempfile::tempdir().expect("tempdir");
        let rust = DaemonFixture::spawn_mux(RUST_TARGET).await;
        let broker_config = tempdir.path().join("broker.toml");
        let broker_state = tempdir.path().join("broker-state");
        std::fs::write(
            &broker_config,
            format!(
                "state_dir = \"{}\"\n\n[targets.\"{C89_TARGET}\"]\nbase_url = \"reverse://\"\nexpected_daemon_name = \"{C89_TARGET}\"\n\n{}\n[reverse]\nlisten = \"127.0.0.1:0\"\ntransport = \"http\"\nallow_insecure_http = true\n",
                broker_state.display(),
                rust.target_config_fragment()
            ),
        )
        .expect("write broker config");

        let broker = BrokerProcess::spawn(&broker_config, &tempdir.path().join("broker.log")).await;

        let daemon_config = tempdir.path().join("daemon-c89.ini");
        std::fs::write(
            &daemon_config,
            format!(
                "target = {C89_TARGET}\nconnection_mode = reverse\nreverse_broker_host = 127.0.0.1\nreverse_broker_port = {}\nreverse_transport = http\nreverse_allow_insecure_http = true\ndaemon_id = {C89_DAEMON_ID}\nlog_level = info\n",
                broker.reverse_addr().port()
            ),
        )
        .expect("write daemon config");

        let mut command = tokio::process::Command::new(daemon_binary());
        command
            .arg(&daemon_config)
            .stdin(Stdio::null())
            .stdout(Stdio::piped())
            .stderr(Stdio::piped())
            .kill_on_drop(true);
        support::shared::apply_quiet_test_logging(&mut command);
        let c89 = command.spawn().expect("spawn C89 daemon");

        let deployment = Self {
            tempdir,
            broker,
            c89,
            rust,
        };
        deployment.wait_healthy().await;
        deployment
    }

    async fn wait_healthy(&self) {
        let deadline = tokio::time::Instant::now() + Duration::from_secs(10);
        loop {
            let result = self
                .broker
                .call_tool("list_targets", &json!({}))
                .await
                .expect("list_targets");
            assert!(!result.is_error, "{}", result.text_output());
            let targets = result.structured_content["targets"]
                .as_array()
                .expect("targets array");
            let healthy = [C89_TARGET, RUST_TARGET].iter().all(|name| {
                targets
                    .iter()
                    .any(|target| target["name"] == *name && target["healthy"] == true)
            });
            if healthy {
                return;
            }
            assert!(
                tokio::time::Instant::now() < deadline,
                "transfer targets did not become healthy:\n{}",
                self.broker.logs()
            );
            tokio::time::sleep(Duration::from_millis(50)).await;
        }
    }

    fn root(&self) -> &std::path::Path {
        self.tempdir.path()
    }

    fn rust(&self) -> &DaemonFixture {
        &self.rust
    }

    async fn transfer(&self, arguments: Value) -> Value {
        let result = self
            .broker
            .call_tool("transfer_files", &arguments)
            .await
            .expect("transfer_files");
        if result.is_error {
            eprintln!("broker log:\n{}", self.broker.logs());
        }
        assert!(!result.is_error, "{}", result.text_output());
        result.structured_content
    }
}

impl Drop for MixedDeployment {
    fn drop(&mut self) {
        let _ = self.c89.start_kill();
    }
}

#[tokio::test]
#[ignore = "requires the built C89 POSIX daemon"]
async fn c89_rust_transfer_file_both_directions() {
    let deployment = MixedDeployment::spawn().await;
    let root = deployment.root();
    let rust_workdir = deployment.rust().workdir.clone();

    let rust_source = rust_workdir.join("rust-to-c89.txt");
    let c89_destination = root.join("c89-from-rust.txt");
    std::fs::write(&rust_source, b"from rust").expect("write rust source");
    let result = deployment
        .transfer(json!({
            "source": {"target": RUST_TARGET, "path": rust_source.display().to_string()},
            "destination": {"target": C89_TARGET, "path": c89_destination.display().to_string()},
            "overwrite": "fail",
            "destination_mode": "exact",
            "create_parent": true
        }))
        .await;
    assert_eq!(
        std::fs::read_to_string(&c89_destination).expect("read c89 destination"),
        "from rust"
    );
    assert_eq!(result["files_copied"], 1);
    assert_eq!(result["destination_state"], "created");

    let c89_source = root.join("c89-to-rust.txt");
    let rust_destination = rust_workdir.join("rust-from-c89.txt");
    std::fs::write(&c89_source, b"from c89").expect("write c89 source");
    let result = deployment
        .transfer(json!({
            "source": {"target": C89_TARGET, "path": c89_source.display().to_string()},
            "destination": {"target": RUST_TARGET, "path": rust_destination.display().to_string()},
            "overwrite": "fail",
            "destination_mode": "exact",
            "create_parent": true
        }))
        .await;
    assert_eq!(
        std::fs::read_to_string(&rust_destination).expect("read rust destination"),
        "from c89"
    );
    assert_eq!(result["files_copied"], 1);
    assert_eq!(result["destination_state"], "created");
}

#[tokio::test]
#[ignore = "requires the built C89 POSIX daemon"]
async fn c89_rust_transfer_directory_both_directions() {
    let deployment = MixedDeployment::spawn().await;
    let root = deployment.root();
    let rust_workdir = deployment.rust().workdir.clone();

    let rust_source = rust_workdir.join("rust-directory-source");
    let c89_destination = root.join("c89-directory-destination");
    std::fs::create_dir_all(rust_source.join("sub")).expect("create rust source dir");
    std::fs::write(rust_source.join("keep.txt"), b"rust keep").expect("write rust keep");
    std::fs::write(rust_source.join("skip.log"), b"rust skip").expect("write rust skip");
    std::fs::write(rust_source.join("sub/nested.txt"), b"rust nested").expect("write rust nested");
    let result = deployment
        .transfer(json!({
            "source": {"target": RUST_TARGET, "path": rust_source.display().to_string()},
            "destination": {"target": C89_TARGET, "path": c89_destination.display().to_string()},
            "exclude": ["*.log"],
            "overwrite": "merge",
            "destination_mode": "exact",
            "create_parent": true
        }))
        .await;
    assert_eq!(
        std::fs::read_to_string(c89_destination.join("keep.txt")).expect("read c89 keep"),
        "rust keep"
    );
    assert_eq!(
        std::fs::read_to_string(c89_destination.join("sub/nested.txt")).expect("read c89 nested"),
        "rust nested"
    );
    assert!(!c89_destination.join("skip.log").exists());
    assert_eq!(result["files_copied"], 2);

    let c89_source = root.join("c89-directory-source");
    let rust_destination = rust_workdir.join("rust-directory-destination");
    std::fs::create_dir_all(c89_source.join("sub")).expect("create c89 source dir");
    std::fs::write(c89_source.join("keep.txt"), b"c89 keep").expect("write c89 keep");
    std::fs::write(c89_source.join("skip.log"), b"c89 skip").expect("write c89 skip");
    std::fs::write(c89_source.join("sub/nested.txt"), b"c89 nested").expect("write c89 nested");
    let result = deployment
        .transfer(json!({
            "source": {"target": C89_TARGET, "path": c89_source.display().to_string()},
            "destination": {"target": RUST_TARGET, "path": rust_destination.display().to_string()},
            "exclude": ["*.log"],
            "overwrite": "merge",
            "destination_mode": "exact",
            "create_parent": true
        }))
        .await;
    assert_eq!(
        std::fs::read_to_string(rust_destination.join("keep.txt")).expect("read rust keep"),
        "c89 keep"
    );
    assert_eq!(
        std::fs::read_to_string(rust_destination.join("sub/nested.txt")).expect("read rust nested"),
        "c89 nested"
    );
    assert!(!rust_destination.join("skip.log").exists());
    assert_eq!(result["files_copied"], 2);
}

#[tokio::test]
#[ignore = "requires the built C89 POSIX daemon"]
async fn c89_rust_transfer_multi_source_and_overwrite() {
    let deployment = MixedDeployment::spawn().await;
    let root = deployment.root();
    let rust_workdir = deployment.rust().workdir.clone();

    let rust_a = rust_workdir.join("rust-multi-a.txt");
    let rust_b = rust_workdir.join("rust-multi-b.txt");
    let c89_destination = root.join("c89-multi-destination");
    std::fs::write(&rust_a, b"rust a").expect("write rust a");
    std::fs::write(&rust_b, b"rust b").expect("write rust b");
    let result = deployment
        .transfer(json!({
            "sources": [
                {"target": RUST_TARGET, "path": rust_a.display().to_string()},
                {"target": RUST_TARGET, "path": rust_b.display().to_string()}
            ],
            "destination": {"target": C89_TARGET, "path": c89_destination.display().to_string()},
            "overwrite": "merge",
            "destination_mode": "into_directory",
            "create_parent": true
        }))
        .await;
    assert_eq!(
        std::fs::read_to_string(c89_destination.join("rust-multi-a.txt")).expect("read c89 a"),
        "rust a"
    );
    assert_eq!(
        std::fs::read_to_string(c89_destination.join("rust-multi-b.txt")).expect("read c89 b"),
        "rust b"
    );
    assert_eq!(result["source_type"], "multiple");
    assert_eq!(result["files_copied"], 2);

    let c89_source = root.join("c89-overwrite-source.txt");
    let rust_destination = rust_workdir.join("rust-overwrite-destination.txt");
    std::fs::write(&c89_source, b"new content").expect("write c89 overwrite source");
    std::fs::write(&rust_destination, b"old content").expect("write rust overwrite destination");
    let result = deployment
        .transfer(json!({
            "source": {"target": C89_TARGET, "path": c89_source.display().to_string()},
            "destination": {"target": RUST_TARGET, "path": rust_destination.display().to_string()},
            "overwrite": "merge",
            "destination_mode": "exact",
            "create_parent": false
        }))
        .await;
    assert_eq!(
        std::fs::read_to_string(&rust_destination).expect("read rust overwrite destination"),
        "new content"
    );
    assert_eq!(result["destination_state"], "merged");
}

#[tokio::test]
#[ignore = "requires the built C89 POSIX daemon"]
async fn c89_destination_symlink_policies() {
    use std::os::unix::fs::symlink;

    let deployment = MixedDeployment::spawn().await;
    let root = deployment.root();
    let source = deployment.rust().workdir.join("symlink-source.txt");
    std::fs::write(&source, b"incoming").unwrap();
    let file_target = root.join("actual-target.txt");
    std::fs::write(&file_target, b"old").unwrap();
    let file_link = root.join("different-link-name");
    symlink(&file_target, &file_link).unwrap();

    let result = deployment
        .transfer(json!({
            "source": {"target": RUST_TARGET, "path": source},
            "destination": {"target": C89_TARGET, "path": file_link},
            "create_parent": false,
            "overwrite": "merge",
            "destination_mode": "exact"
        }))
        .await;
    assert_eq!(result["destination_symlink_mode"], "follow");
    assert_eq!(result["resolved_destination"]["path"], json!(file_target));
    assert_eq!(result["committed_paths"], json!([file_target]));
    assert_eq!(std::fs::read(&file_target).unwrap(), b"incoming");
    assert!(std::fs::symlink_metadata(&file_link).unwrap().is_symlink());

    for overwrite in ["merge", "replace"] {
        for dangling in [false, true] {
            let referent = root.join(format!("referent-{overwrite}-{dangling}"));
            if !dangling {
                std::fs::write(&referent, b"untouched").unwrap();
            }
            let link = root.join(format!("replace-{overwrite}-{dangling}"));
            symlink(&referent, &link).unwrap();
            let result = deployment
                .transfer(json!({
                    "source": {"target": RUST_TARGET, "path": source},
                    "destination": {"target": C89_TARGET, "path": link},
                    "destination_symlink_mode": "replace",
                    "create_parent": false,
                    "overwrite": overwrite,
                    "destination_mode": "exact"
                }))
                .await;
            assert_eq!(result["resolved_destination"]["path"], json!(link));
            assert_eq!(std::fs::read(&link).unwrap(), b"incoming");
            assert!(!std::fs::symlink_metadata(&link).unwrap().is_symlink());
            if dangling {
                assert!(!referent.exists());
            } else {
                assert_eq!(std::fs::read(&referent).unwrap(), b"untouched");
            }
        }
    }

    let directory_target = root.join("actual-directory");
    let directory_link = root.join("directory-link");
    std::fs::create_dir(&directory_target).unwrap();
    symlink(&directory_target, &directory_link).unwrap();
    let result = deployment
        .transfer(json!({
            "source": {"target": RUST_TARGET, "path": source},
            "destination": {"target": C89_TARGET, "path": directory_link},
            "create_parent": false,
            "overwrite": "merge"
        }))
        .await;
    assert_eq!(result["resolved_destination_mode"], "into_directory");
    assert_eq!(
        std::fs::read(directory_target.join("symlink-source.txt")).unwrap(),
        b"incoming"
    );
    assert!(
        std::fs::symlink_metadata(&directory_link)
            .unwrap()
            .is_symlink()
    );

    let dangling = root.join("dangling-follow");
    let missing_target = root.join("must-remain-missing");
    symlink(&missing_target, &dangling).unwrap();
    for (overwrite, code) in [
        ("fail", "transfer_destination_exists"),
        ("merge", "internal_error"),
        ("replace", "internal_error"),
    ] {
        let result = deployment
            .broker
            .call_tool(
                "transfer_files",
                &json!({
                    "source": {"target": RUST_TARGET, "path": source},
                    "destination": {"target": C89_TARGET, "path": dangling},
                    "destination_symlink_mode": "follow",
                    "overwrite": overwrite,
                    "create_parent": true
                }),
            )
            .await
            .unwrap();
        assert!(result.is_error, "{}", result.text_output());
        let error = &result.structured_content["error"];
        assert_eq!(error["code"], code, "{error}");
        if overwrite != "fail" {
            assert_eq!(error["kind"], "internal", "{error}");
            assert_eq!(error["details"]["system_error"], "not_found", "{error}");
            assert_eq!(error["details"]["native_error_domain"], "errno", "{error}");
            let native = error["details"]["os_code"].as_i64().unwrap() as i32;
            assert_eq!(
                std::io::Error::from_raw_os_error(native).kind(),
                std::io::ErrorKind::NotFound,
                "{error}"
            );
        }
        assert_eq!(
            result.structured_content["transfer"]["destination"]["value"]["destination_state"],
            "unchanged"
        );
        assert!(!missing_target.exists());
    }

    // Replacing an alias to a source on the same daemon must not count as
    // writing the source itself. Follow must detect the actual overlap.
    let same_source = root.join("same-source");
    let same_link = root.join("same-link");
    std::fs::write(&same_source, b"same source").unwrap();
    symlink(&same_source, &same_link).unwrap();
    let overlap = deployment
        .broker
        .call_tool(
            "transfer_files",
            &json!({
                "source": {"target": C89_TARGET, "path": same_source},
                "destination": {"target": C89_TARGET, "path": same_link},
                "destination_symlink_mode": "follow",
                "destination_mode": "exact",
                "create_parent": false,
            "overwrite": "merge"
            }),
        )
        .await
        .unwrap();
    assert!(overlap.is_error, "{}", overlap.text_output());
    assert_eq!(
        overlap.structured_content["error"]["code"],
        "transfer_destination_exists"
    );
    deployment
        .transfer(json!({
            "source": {"target": C89_TARGET, "path": same_source},
            "destination": {"target": C89_TARGET, "path": same_link},
            "destination_symlink_mode": "replace",
            "destination_mode": "exact",
            "create_parent": false,
            "overwrite": "merge"
        }))
        .await;
    assert!(!std::fs::symlink_metadata(&same_link).unwrap().is_symlink());
    assert_eq!(std::fs::read(&same_source).unwrap(), b"same source");
}

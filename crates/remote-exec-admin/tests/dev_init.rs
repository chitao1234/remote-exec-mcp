use std::path::Path;
use std::process::Output;

mod support;
use support::*;

fn run_dev_init(out_dir: &Path, target: &str) -> Output {
    admin()
        .args(["certs", "dev-init", "--out-dir"])
        .arg(out_dir)
        .args(["--target", target])
        .output()
        .expect("dev-init should run")
}

#[test]
fn dev_init_writes_expected_files_and_config_snippets() {
    let tempdir = tempfile::tempdir().expect("tempdir");
    let out_dir = tempdir.path().join("certs");

    let output = admin()
        .args(["certs", "dev-init", "--out-dir"])
        .arg(&out_dir)
        .args([
            "--target",
            "builder-a",
            "--san",
            "builder-a=dns:builder-a.example.com",
            "--san",
            "builder-a=ip:10.0.0.12",
            "--target",
            "builder-b",
        ])
        .output()
        .expect("dev-init should run");

    assert_success(&output);

    assert!(out_dir.join("ca.pem").exists());
    assert!(out_dir.join("ca.key").exists());
    assert!(out_dir.join("broker.pem").exists());
    assert!(out_dir.join("broker.key").exists());
    assert!(out_dir.join("certs-manifest.json").exists());
    assert!(out_dir.join("daemons").join("builder-a.pem").exists());
    assert!(out_dir.join("daemons").join("builder-a.key").exists());
    assert!(!out_dir.join("reverse").exists());

    let stdout = String::from_utf8_lossy(&output.stdout);
    let manifest: remote_exec_pki::DevInitManifest =
        serde_json::from_slice(&std::fs::read(out_dir.join("certs-manifest.json")).unwrap())
            .unwrap();
    assert_eq!(
        uuid::Uuid::parse_str(&manifest.broker_id)
            .unwrap()
            .hyphenated()
            .to_string(),
        manifest.broker_id,
    );
    assert_eq!(
        certificate(&manifest.broker.cert_pem).principals,
        [remote_exec_pki::Principal::broker(&manifest.broker_id)],
    );
    for target in ["builder-a", "builder-b"] {
        let daemon = &manifest.daemons[target];
        assert_eq!(
            uuid::Uuid::parse_str(&daemon.daemon_id)
                .unwrap()
                .hyphenated()
                .to_string(),
            daemon.daemon_id,
        );
        assert_eq!(
            certificate(daemon.cert_pem()).principals,
            [remote_exec_pki::Principal::daemon(&daemon.daemon_id)],
        );
        assert!(stdout.contains(&format!("expected_daemon_id = \"{}\"", daemon.daemon_id)));
        assert!(stdout.contains(&format!("\ndaemon_id = \"{}\"", daemon.daemon_id)));
    }
    assert_ne!(
        manifest.daemons["builder-a"].daemon_id,
        manifest.daemons["builder-b"].daemon_id
    );
    assert!(stdout.contains("client_cert_pem"));
    assert!(stdout.contains(&format!("broker_id = \"{}\"", manifest.broker_id)));
    assert!(stdout.contains(&format!("allowed_brokers = [\"{}\"]", manifest.broker_id)));
    assert!(stdout.contains("cert_pem"));
    assert!(stdout.contains("builder-a.example.com"));
    assert!(stdout.contains("# base_url = \"https://builder-a.example.com:9443\""));
    assert!(stdout.contains("#   base_url = \"reverse://\""));
    assert!(stdout.contains("# listen = \"0.0.0.0:9443\""));
    assert!(stdout.contains("[reverse]"));
    assert!(stdout.contains("reverse listener"));
    assert!(stdout.contains("# [reverse.tls]"));
    assert!(stdout.contains("# server_name = \"remote-exec-broker\""));
    assert!(!stdout.contains("Reverse broker cert"));
    assert!(!stdout.contains("\nbase_url = \"https://builder-a.example.com:9443\""));
    assert!(!stdout.contains("\nlisten = \"0.0.0.0:9443\""));
}

#[test]
fn dev_init_accepts_legacy_daemon_san_alias() {
    let tempdir = tempfile::tempdir().expect("tempdir");
    let out_dir = tempdir.path().join("certs");

    let output = admin()
        .args(["certs", "dev-init", "--out-dir"])
        .arg(&out_dir)
        .args([
            "--target",
            "builder-a",
            "--daemon-san",
            "builder-a=dns:builder-a.example.com",
        ])
        .output()
        .expect("dev-init should run");

    assert_success(&output);
    let stdout = String::from_utf8_lossy(&output.stdout);
    assert!(stdout.contains("builder-a.example.com"));
}

#[test]
fn dev_init_requires_force_to_overwrite_existing_files() {
    let tempdir = tempfile::tempdir().expect("tempdir");
    let out_dir = tempdir.path().join("certs");

    let first = run_dev_init(&out_dir, "builder-a");
    assert_success(&first);

    let second = run_dev_init(&out_dir, "builder-a");
    assert_failure_contains(&second, "--force");
}

#[test]
fn dev_init_reuses_ca_from_previous_bundle_directory() {
    let tempdir = tempfile::tempdir().expect("tempdir");
    let source_dir = tempdir.path().join("source");
    let reused_dir = tempdir.path().join("reused");

    let first = run_dev_init(&source_dir, "builder-a");
    assert_success(&first);

    let second = admin()
        .args(["certs", "dev-init", "--out-dir"])
        .arg(&reused_dir)
        .args([
            "--target",
            "builder-b",
            "--key-algorithm",
            "ecdsa-p384",
            "--reuse-ca-from-dir",
        ])
        .arg(&source_dir)
        .output()
        .expect("reused dev-init");
    assert_success(&second);

    assert_eq!(
        std::fs::read_to_string(source_dir.join("ca.pem")).unwrap(),
        std::fs::read_to_string(reused_dir.join("ca.pem")).unwrap()
    );
    assert_eq!(
        std::fs::read_to_string(source_dir.join("ca.key")).unwrap(),
        std::fs::read_to_string(reused_dir.join("ca.key")).unwrap()
    );
    assert!(reused_dir.join("broker.pem").exists());
    assert!(reused_dir.join("daemons").join("builder-b.pem").exists());
    assert_eq!(
        certificate(&reused_dir.join("ca.pem")).key_algorithm,
        "ecdsa-p256"
    );
    assert_eq!(
        certificate(&reused_dir.join("broker.pem")).key_algorithm,
        "ecdsa-p384"
    );
}

#[test]
fn dev_init_reuses_ca_from_explicit_pem_paths() {
    let tempdir = tempfile::tempdir().expect("tempdir");
    let source_dir = tempdir.path().join("source");
    let reused_dir = tempdir.path().join("reused");

    let first = run_dev_init(&source_dir, "builder-a");
    assert_success(&first);

    let second = admin()
        .args(["certs", "dev-init", "--out-dir"])
        .arg(&reused_dir)
        .args(["--target", "builder-b", "--reuse-ca-cert-pem"])
        .arg(source_dir.join("ca.pem"))
        .args(["--reuse-ca-key-pem"])
        .arg(source_dir.join("ca.key"))
        .output()
        .expect("explicit CA reuse");
    assert_success(&second);

    assert_eq!(
        std::fs::read_to_string(source_dir.join("ca.pem")).unwrap(),
        std::fs::read_to_string(reused_dir.join("ca.pem")).unwrap()
    );
}

#[test]
fn dev_init_rejects_partial_or_mixed_reuse_ca_inputs() {
    let tempdir = tempfile::tempdir().expect("tempdir");
    let source_dir = tempdir.path().join("source");
    let first = run_dev_init(&source_dir, "builder-a");
    assert_success(&first);

    let partial = admin()
        .args(["certs", "dev-init", "--out-dir"])
        .arg(tempdir.path().join("partial"))
        .args(["--target", "builder-a", "--reuse-ca-cert-pem"])
        .arg(source_dir.join("ca.pem"))
        .output()
        .expect("partial reuse");
    assert_failure_contains(&partial, "--reuse-ca-key-pem");

    let mixed = admin()
        .args(["certs", "dev-init", "--out-dir"])
        .arg(tempdir.path().join("mixed"))
        .args(["--target", "builder-a", "--reuse-ca-from-dir"])
        .arg(&source_dir)
        .args(["--reuse-ca-cert-pem"])
        .arg(source_dir.join("ca.pem"))
        .args(["--reuse-ca-key-pem"])
        .arg(source_dir.join("ca.key"))
        .output()
        .expect("mixed reuse");
    assert_failure_contains(&mixed, "--reuse-ca-from-dir");
}

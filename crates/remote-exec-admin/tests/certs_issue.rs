mod support;
use support::*;

#[test]
fn init_ca_writes_only_ca_files() {
    let tempdir = tempfile::tempdir().expect("tempdir");
    let out_dir = tempdir.path().join("ca");

    init_ca(&out_dir);
    assert!(out_dir.join("ca.pem").exists());
    assert!(out_dir.join("ca.key").exists());
    assert!(!out_dir.join("broker.pem").exists());
    assert!(!out_dir.join("certs-manifest.json").exists());
    let ca = certificate(&out_dir.join("ca.pem"));
    assert_eq!(ca.key_algorithm, "ecdsa-p256");
    assert_validity_days(&ca, 3650);
}

#[test]
fn issue_broker_uses_existing_ca_and_writes_only_broker_files() {
    let tempdir = tempfile::tempdir().expect("tempdir");
    let ca_dir = tempdir.path().join("ca");
    let broker_dir = tempdir.path().join("broker");
    let broker_id = "00000000-0000-4000-8000-0000000000A1";

    init_ca(&ca_dir);

    let output = admin()
        .args(["certs", "issue-broker", "--ca-cert-pem"])
        .arg(ca_dir.join("ca.pem"))
        .args(["--ca-key-pem"])
        .arg(ca_dir.join("ca.key"))
        .args(["--out-dir"])
        .arg(&broker_dir)
        .args(["--broker-id", broker_id])
        .output()
        .expect("issue-broker runs");

    assert_success(&output);
    assert!(String::from_utf8_lossy(&output.stdout).contains(&format!("Broker id: {broker_id}")));
    assert!(broker_dir.join("broker.pem").exists());
    assert!(broker_dir.join("broker.key").exists());
    assert!(!broker_dir.join("certs-manifest.json").exists());
    let broker = certificate(&broker_dir.join("broker.pem"));
    assert_eq!(broker.key_algorithm, "ecdsa-p256");
    assert_validity_days(&broker, 365);
    assert_eq!(broker.sans, ["dns:remote-exec-broker"]);
}

#[test]
fn issue_broker_rejects_uuid_spellings_that_require_uri_escaping() {
    let tempdir = tempfile::tempdir().expect("tempdir");
    let ca_dir = tempdir.path().join("ca");
    let broker_dir = tempdir.path().join("broker");
    init_ca(&ca_dir);
    for broker_id in [
        "urn:uuid:00000000-0000-4000-8000-0000000000a1",
        "{00000000-0000-4000-8000-0000000000a1}",
    ] {
        let output = admin()
            .args(["certs", "issue-broker", "--ca-cert-pem"])
            .arg(ca_dir.join("ca.pem"))
            .arg("--ca-key-pem")
            .arg(ca_dir.join("ca.key"))
            .arg("--out-dir")
            .arg(&broker_dir)
            .args(["--broker-id", broker_id])
            .output()
            .expect("issue-broker runs");
        assert!(!output.status.success());
        let stderr = String::from_utf8_lossy(&output.stderr);
        assert!(stderr.contains("invalid broker_id"), "{stderr}");
        assert!(stderr.contains("URI path segment"), "{stderr}");
        assert!(
            !broker_dir.exists(),
            "invalid identity must fail before writing leaf files"
        );
    }
}

#[test]
fn issue_daemon_writes_target_named_leaf_files() {
    let tempdir = tempfile::tempdir().expect("tempdir");
    let ca_dir = tempdir.path().join("ca");
    let daemon_dir = tempdir.path().join("daemon");

    init_ca(&ca_dir);

    let output = admin()
        .args(["certs", "issue-daemon", "--ca-cert-pem"])
        .arg(ca_dir.join("ca.pem"))
        .args(["--ca-key-pem"])
        .arg(ca_dir.join("ca.key"))
        .args(["--out-dir"])
        .arg(&daemon_dir)
        .args(["--target", "builder-a", "--key-algorithm", "ecdsa-p384"])
        .output()
        .expect("issue-daemon runs");

    assert_success(&output);
    assert!(daemon_dir.join("builder-a.pem").exists());
    assert!(daemon_dir.join("builder-a.key").exists());
    assert!(!daemon_dir.join("certs-manifest.json").exists());
    let daemon = certificate(&daemon_dir.join("builder-a.pem"));
    assert_eq!(daemon.key_algorithm, "ecdsa-p384");
    assert_validity_days(&daemon, 365);
}

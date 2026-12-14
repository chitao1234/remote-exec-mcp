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
    let canonical_id = uuid::Uuid::parse_str(broker_id)
        .unwrap()
        .hyphenated()
        .to_string();
    assert!(
        String::from_utf8_lossy(&output.stdout).contains(&format!("Broker id: {canonical_id}"))
    );
    assert!(broker_dir.join("broker.pem").exists());
    assert!(broker_dir.join("broker.key").exists());
    assert!(!broker_dir.join("certs-manifest.json").exists());
    let broker = certificate(&broker_dir.join("broker.pem"));
    assert_eq!(broker.key_algorithm, "ecdsa-p256");
    assert_validity_days(&broker, 365);
    assert_eq!(broker.sans, ["dns:remote-exec-broker"]);
}

#[test]
fn issue_broker_normalizes_uuid_spellings_to_bare_principals() {
    let tempdir = tempfile::tempdir().expect("tempdir");
    let ca_dir = tempdir.path().join("ca");
    init_ca(&ca_dir);
    let canonical_id = "00000000-0000-4000-8000-0000000000a1";
    for (index, broker_id) in [
        "urn:uuid:00000000-0000-4000-8000-0000000000a1",
        "{00000000-0000-4000-8000-0000000000a1}",
        "000000000000400080000000000000a1",
    ]
    .into_iter()
    .enumerate()
    {
        let broker_dir = tempdir.path().join(format!("broker-{index}"));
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
        assert_success(&output);
        assert!(
            String::from_utf8_lossy(&output.stdout).contains(&format!("Broker id: {canonical_id}"))
        );
        let cert = certificate(&broker_dir.join("broker.pem"));
        assert_eq!(
            cert.principals,
            [remote_exec_pki::Principal::broker(canonical_id)]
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
        .args([
            "--target",
            "builder-a",
            "--daemon-id",
            "{00000000-0000-4000-8000-0000000000B1}",
            "--key-algorithm",
            "ecdsa-p384",
        ])
        .output()
        .expect("issue-daemon runs");

    assert_success(&output);
    let canonical_id = "00000000-0000-4000-8000-0000000000b1";
    assert!(
        String::from_utf8_lossy(&output.stdout).contains(&format!("Daemon id: {canonical_id}"))
    );
    assert!(daemon_dir.join("builder-a.pem").exists());
    assert!(daemon_dir.join("builder-a.key").exists());
    assert!(!daemon_dir.join("certs-manifest.json").exists());
    let daemon = certificate(&daemon_dir.join("builder-a.pem"));
    assert_eq!(daemon.key_algorithm, "ecdsa-p384");
    assert_validity_days(&daemon, 365);
    assert_eq!(
        daemon.principals,
        [remote_exec_pki::Principal::daemon(canonical_id)]
    );
}

#[test]
fn identity_only_issuance_omits_endpoint_sans_and_preserves_each_role() {
    let tempdir = tempfile::tempdir().unwrap();
    let ca_dir = tempdir.path().join("ca");
    init_ca(&ca_dir);
    for (command, role, id) in [
        ("issue-broker", "broker", BROKER_ID),
        ("issue-daemon", "daemon", DAEMON_ID),
    ] {
        let out_dir = tempdir.path().join(role);
        let mut cli = issue_command(command, &ca_dir, &out_dir);
        cli.arg("--identity-only");
        let (certificate_name, expected_principal) = if role == "broker" {
            cli.args(["--broker-id", id]);
            ("broker.pem", remote_exec_pki::Principal::broker(id))
        } else {
            cli.args(["--daemon-id", id, "--target", "worker"]);
            ("worker.pem", remote_exec_pki::Principal::daemon(id))
        };
        assert_success(&cli.output().unwrap());
        let facts = certificate(&out_dir.join(certificate_name));
        assert!(facts.sans.is_empty());
        assert_eq!(facts.principals, [expected_principal]);

        let output = cli
            .args(["--san", "dns:worker.example.com"])
            .output()
            .unwrap();
        assert_failure_contains(&output, "cannot be used with");
    }
}

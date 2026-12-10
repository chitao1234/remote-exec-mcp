use std::fs;

mod support;
use support::*;

#[test]
fn rsa_bundle_uses_rsa_everywhere_and_reports_actual_broker_sans() {
    let dir = tempfile::tempdir().unwrap();
    let out = dir.path().join("rsa");
    let output = admin()
        .args(["certs", "dev-init", "--out-dir"])
        .arg(&out)
        .args([
            "--target",
            "builder-a",
            "--key-algorithm",
            "rsa-2048",
            "--broker-id",
            BROKER_ID,
            "--daemon-id",
            &format!("builder-a={DAEMON_ID}"),
            "--broker-san",
            "ip:192.0.2.8",
            "--broker-san",
            "dns:reverse.example.net",
            "--san",
            "builder-a=dns:daemon.example.net",
            "--ca-validity-days",
            "3",
            "--validity-days",
            "20",
        ])
        .output()
        .unwrap();
    assert_success(&output);
    let ca = certificate(&out.join("ca.pem"));
    let broker = certificate(&out.join("broker.pem"));
    let daemon = certificate(&out.join("daemons/builder-a.pem"));
    for cert in [&ca, &broker, &daemon] {
        assert_eq!(cert.key_algorithm, "rsa-2048");
        assert_eq!(cert.signature_algorithm, "1.2.840.113549.1.1.11");
        assert_eq!(
            cert.not_after, ca.not_after,
            "leaf lifetime must stop at CA expiry"
        );
    }
    for stem in ["ca", "broker", "daemons/builder-a"] {
        let cert = fs::read_to_string(out.join(format!("{stem}.pem"))).unwrap();
        let key = remote_exec_pki::PrivateKeyPem::new(
            fs::read_to_string(out.join(format!("{stem}.key"))).unwrap(),
        );
        assert_eq!(
            remote_exec_pki::inspect_certificate(&cert, Some(key.as_str()))
                .unwrap()
                .private_key_matches,
            Some(true)
        );
    }
    assert_eq!(broker.sans, ["ip:192.0.2.8", "dns:reverse.example.net"]);
    assert_eq!(daemon.sans, ["dns:daemon.example.net"]);
    assert_eq!(
        broker.principals,
        [remote_exec_pki::Principal::broker(BROKER_ID)]
    );
    assert_eq!(
        daemon.principals,
        [remote_exec_pki::Principal::daemon(DAEMON_ID)]
    );
    let stdout = String::from_utf8_lossy(&output.stdout);
    assert!(stdout.contains("# server_name = \"reverse.example.net\""));
    assert!(stdout.contains("Broker SANs: ip:192.0.2.8, dns:reverse.example.net"));
    let manifest: serde_json::Value =
        serde_json::from_slice(&fs::read(out.join("certs-manifest.json")).unwrap()).unwrap();
    assert_eq!(
        manifest["broker_sans"],
        serde_json::json!([
            {"Ip": "192.0.2.8"}, {"Dns": "reverse.example.net"}
        ])
    );
}

#[test]
fn dev_init_can_mix_ca_and_leaf_algorithms_and_set_leaf_validity() {
    let dir = tempfile::tempdir().unwrap();
    let out = dir.path().join("mixed");
    let output = admin()
        .args(["certs", "dev-init", "--out-dir"])
        .arg(&out)
        .args([
            "--target",
            "builder-a",
            "--key-algorithm",
            "ecdsa-p384",
            "--ca-key-algorithm",
            "ecdsa-p256",
            "--validity-days",
            "7",
        ])
        .output()
        .unwrap();
    assert_success(&output);
    let ca = certificate(&out.join("ca.pem"));
    assert_eq!(ca.key_algorithm, "ecdsa-p256");
    assert_validity_days(&ca, 3650);
    for leaf in [out.join("broker.pem"), out.join("daemons/builder-a.pem")] {
        let leaf = certificate(&leaf);
        assert_eq!(leaf.key_algorithm, "ecdsa-p384");
        assert_validity_days(&leaf, 7);
        assert!(leaf.not_after < ca.not_after);
    }
}

#[test]
fn reused_ca_rejects_explicit_ca_options_before_reading_or_writing_files() {
    let dir = tempfile::tempdir().unwrap();
    for reuse_from_dir in [true, false] {
        for option in [
            ["--ca-key-algorithm", "ecdsa-p256"],
            ["--ca-validity-days", "3650"],
        ] {
            let out = dir
                .path()
                .join(format!("rejected-{reuse_from_dir}-{}", option[0]));
            let mut command = admin();
            command
                .args(["certs", "dev-init", "--out-dir"])
                .arg(&out)
                .args(["--target", "builder-a"]);
            if reuse_from_dir {
                command
                    .arg("--reuse-ca-from-dir")
                    .arg(dir.path().join("absent"));
            } else {
                command
                    .arg("--reuse-ca-cert-pem")
                    .arg(dir.path().join("absent.pem"))
                    .arg("--reuse-ca-key-pem")
                    .arg(dir.path().join("absent.key"));
            }
            let output = command.args(option).output().unwrap();
            assert_failure_contains(&output, option[0]);
            assert_failure_contains(
                &output,
                if reuse_from_dir {
                    "--reuse-ca-from-dir"
                } else {
                    "--reuse-ca-cert-pem"
                },
            );
            assert!(!out.exists());
            assert!(output.stdout.is_empty());
        }
    }
}

#[test]
fn init_ca_reuses_a_private_key_without_requiring_an_owner_id() {
    let dir = tempfile::tempdir().unwrap();
    let key = dir.path().join("key.pem");
    fs::write(&key, RSA_KEY).unwrap();
    let out = dir.path().join("ca");
    let output = admin()
        .args(["certs", "init-ca", "--out-dir"])
        .arg(&out)
        .arg("--key-pem")
        .arg(&key)
        .args(["--validity-days", "11"])
        .output()
        .unwrap();
    assert_success(&output);
    let cert = certificate(&out.join("ca.pem"));
    assert_eq!(cert.key_algorithm, "rsa-2048");
    assert_validity_days(&cert, 11);
    let inspected = admin()
        .args(["certs", "inspect", "--cert-pem"])
        .arg(out.join("ca.pem"))
        .arg("--key-pem")
        .arg(&key)
        .arg("--json")
        .output()
        .unwrap();
    assert_success(&inspected);
    let inspected: serde_json::Value = serde_json::from_slice(&inspected.stdout).unwrap();
    assert_eq!(inspected["private_key_matches"], true);
    assert_eq!(inspected["is_ca"], true);
}

#[test]
fn issuer_commands_keep_reused_keys_and_explicit_principals_while_updating_sans() {
    let dir = tempfile::tempdir().unwrap();
    let ca = dir.path().join("ca");
    init_ca(&ca);
    let fixture_key = dir.path().join("fixture.key");
    fs::write(&fixture_key, RSA_KEY).unwrap();
    for (kind, id_flag, id, file, target) in [
        ("issue-broker", "--broker-id", BROKER_ID, "broker", None),
        (
            "issue-daemon",
            "--daemon-id",
            DAEMON_ID,
            "builder-a",
            Some("builder-a"),
        ),
    ] {
        let first = dir.path().join(format!("{kind}-first"));
        let mut command = issue_command(kind, &ca, &first);
        command
            .arg(id_flag)
            .arg(id)
            .arg("--key-pem")
            .arg(&fixture_key)
            .args(["--san", "dns:old.example.net"]);
        if let Some(target) = target {
            command.args(["--target", target]);
        }
        assert_success(&command.output().unwrap());
        let next = dir.path().join(format!("{kind}-next"));
        let mut command = issue_command(kind, &ca, &next);
        command
            .arg(id_flag)
            .arg(id)
            .arg("--key-pem")
            .arg(first.join(format!("{file}.key")))
            .args([
                "--san",
                "dns:new.example.net",
                "--san",
                "ip:2001:db8::9",
                "--validity-days",
                "30",
            ]);
        if let Some(target) = target {
            command.args(["--target", target]);
        }
        assert_success(&command.output().unwrap());
        let old = certificate(&first.join(format!("{file}.pem")));
        let new = certificate(&next.join(format!("{file}.pem")));
        assert_eq!(old.public_key, new.public_key);
        assert_eq!(new.key_algorithm, "rsa-2048");
        assert_eq!(old.principals, new.principals);
        let principal = if target.is_some() {
            remote_exec_pki::Principal::daemon(id)
        } else {
            remote_exec_pki::Principal::broker(id)
        };
        assert_eq!(new.principals, [principal]);
        assert_eq!(new.sans, ["dns:new.example.net", "ip:2001:db8::9"]);
        assert_validity_days(&new, 30);
        assert_ne!(
            fs::read(first.join(format!("{file}.pem"))).unwrap(),
            fs::read(next.join(format!("{file}.pem"))).unwrap()
        );
    }
}

#[test]
fn invalid_options_fail_without_creating_output_or_printing_identity() {
    let dir = tempfile::tempdir().unwrap();
    let out = dir.path().join("out");
    for command in ["init-ca", "issue-broker", "issue-daemon", "dev-init"] {
        let base = ["certs", command, "--out-dir"];
        let mut args = Vec::new();
        if command.starts_with("issue-") {
            args.extend(["--ca-cert-pem", "absent.pem", "--ca-key-pem", "absent.key"]);
        }
        if command == "issue-daemon" || command == "dev-init" {
            args.extend(["--target", "builder-a"]);
        }
        let output = admin()
            .args(base)
            .arg(&out)
            .args(&args)
            .args(["--validity-days", "0"])
            .output()
            .unwrap();
        assert_failure_contains(&output, "--validity-days");
        assert!(!out.exists());
        if command != "dev-init" {
            let output = admin()
                .args(base)
                .arg(&out)
                .args(&args)
                .args(["--key-pem", "absent.key", "--key-algorithm", "ecdsa-p256"])
                .output()
                .unwrap();
            assert_failure_contains(&output, "cannot be used with");
            assert!(!out.exists());
        }
        if command.starts_with("issue-") {
            let output = admin()
                .args(base)
                .arg(&out)
                .args(&args)
                .args(["--key-pem", "absent.key"])
                .output()
                .unwrap();
            let flag = if command == "issue-broker" {
                "--broker-id"
            } else {
                "--daemon-id"
            };
            assert_failure_contains(&output, flag);
            assert!(output.stdout.is_empty());
            assert!(!out.exists());
        }
    }
    let output = admin()
        .args(["certs", "dev-init", "--out-dir"])
        .arg(&out)
        .args(["--target", "builder-a", "--ca-validity-days", "0"])
        .output()
        .unwrap();
    assert_failure_contains(&output, "--ca-validity-days");
    assert!(!out.exists());
}

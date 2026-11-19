use std::fs;

mod support;
use support::*;

#[test]
fn inspect_reports_metadata_as_text_or_json_without_changing_files() {
    let dir = tempfile::tempdir().unwrap();
    let ca = dir.path().join("ca");
    let broker = dir.path().join("broker");
    init_ca(&ca);
    let output = issue_command("issue-broker", &ca, &broker)
        .args([
            "--broker-id",
            BROKER_ID,
            "--broker-common-name",
            "inspected-broker",
            "--san",
            "dns:broker.example.net",
            "--san",
            "ip:192.0.2.9",
        ])
        .output()
        .unwrap();
    assert_success(&output);
    let cert_path = broker.join("broker.pem");
    let key_path = broker.join("broker.key");
    let cert_before = fs::read(&cert_path).unwrap();
    let key_before = fs::read(&key_path).unwrap();
    let output = admin()
        .args(["certs", "inspect", "--cert-pem"])
        .arg(&cert_path)
        .arg("--key-pem")
        .arg(&key_path)
        .output()
        .unwrap();
    assert_success(&output);
    let text = String::from_utf8(output.stdout).unwrap();
    for field in [
        "Subject: ",
        "inspected-broker",
        "Issuer: ",
        "Serial number: ",
        "Not before: ",
        "Not after: ",
        "Currently valid: true",
        "CA: false",
        "Public key: ",
        "Certificate signature algorithm: ",
        "broker.example.net",
        "192.0.2.9",
        "SHA-256 fingerprint: ",
        "Private key matches: true",
    ] {
        assert!(text.contains(field), "missing {field:?}: {text}");
    }
    assert!(!text.contains("PRIVATE KEY"));
    let json = admin()
        .args(["certs", "inspect", "--cert-pem"])
        .arg(&cert_path)
        .arg("--json")
        .output()
        .unwrap();
    assert_success(&json);
    let metadata: serde_json::Value = serde_json::from_slice(&json.stdout).unwrap();
    assert!(
        metadata["subject"]
            .as_str()
            .unwrap()
            .contains("inspected-broker")
    );
    assert!(
        metadata["issuer"]
            .as_str()
            .unwrap()
            .contains("remote-exec-ca")
    );
    assert!(!metadata["serial_number"].as_str().unwrap().is_empty());
    assert!(metadata["not_before"].as_str().unwrap().contains('T'));
    assert!(metadata["not_after"].as_str().unwrap().contains('T'));
    assert_eq!(metadata["currently_valid"], true);
    assert_eq!(metadata["is_ca"], false);
    assert!(!metadata["signature_algorithm"].as_str().unwrap().is_empty());
    assert!(metadata["private_key_matches"].is_null());
    assert!(
        metadata["subject_alt_names"]
            .as_array()
            .unwrap()
            .iter()
            .any(|value| value.as_str().unwrap().contains("broker.example.net"))
    );
    let expected =
        remote_exec_pki::inspect_certificate(std::str::from_utf8(&cert_before).unwrap(), None)
            .unwrap();
    assert_eq!(metadata["sha256_fingerprint"], expected.sha256_fingerprint);

    let matching = admin()
        .args(["certs", "inspect", "--cert-pem"])
        .arg(&cert_path)
        .arg("--key-pem")
        .arg(&key_path)
        .arg("--json")
        .output()
        .unwrap();
    assert_success(&matching);
    let matching: serde_json::Value = serde_json::from_slice(&matching.stdout).unwrap();
    assert_eq!(matching["private_key_matches"], true);
    assert_eq!(fs::read(&cert_path).unwrap(), cert_before);
    assert_eq!(fs::read(&key_path).unwrap(), key_before);
}

#[test]
fn inspect_rejects_mismatched_keys_and_bad_input_without_emitting_metadata() {
    let dir = tempfile::tempdir().unwrap();
    let ca = dir.path().join("ca");
    init_ca(&ca);
    let cert_path = ca.join("ca.pem");
    let cert_before = fs::read(&cert_path).unwrap();
    let wrong_key = dir.path().join("wrong.key");
    fs::write(&wrong_key, RSA_KEY).unwrap();
    for json in [false, true] {
        let mut command = admin();
        command
            .args(["certs", "inspect", "--cert-pem"])
            .arg(&cert_path)
            .arg("--key-pem")
            .arg(&wrong_key);
        if json {
            command.arg("--json");
        }
        let output = command.output().unwrap();
        assert!(!output.status.success());
        assert!(output.stdout.is_empty());
        assert!(!String::from_utf8_lossy(&output.stderr).contains("PRIVATE KEY"));
    }
    let bad_cert = dir.path().join("bad.pem");
    fs::write(&bad_cert, "not a certificate").unwrap();
    let output = admin()
        .args(["certs", "inspect", "--cert-pem"])
        .arg(&bad_cert)
        .arg("--json")
        .output()
        .unwrap();
    assert!(!output.status.success());
    assert!(output.stdout.is_empty());
    assert_eq!(fs::read(&cert_path).unwrap(), cert_before);
    assert_eq!(fs::read_to_string(wrong_key).unwrap(), RSA_KEY);
    assert_eq!(fs::read_to_string(bad_cert).unwrap(), "not a certificate");
}

use std::net::{IpAddr, Ipv4Addr};

use remote_exec_pki::{
    CA_CERT_FILENAME, CA_KEY_FILENAME, DaemonCertSpec, DevInitSpec, SubjectAltName,
    build_dev_init_bundle, write_dev_init_bundle,
};

#[cfg(target_os = "linux")]
#[path = "support/inotify.rs"]
mod linux_inotify;

#[cfg(target_os = "linux")]
use remote_exec_pki::write_ca_pair;

fn assert_pem_pair(cert_pem: &str, key_pem: &str) {
    assert!(cert_pem.contains("BEGIN CERTIFICATE"));
    assert!(key_pem.contains("BEGIN PRIVATE KEY"));
}

#[test]
fn rejects_duplicate_targets() {
    let spec = DevInitSpec {
        broker_id: None,
        ca_common_name: "remote-exec-ca".to_string(),
        broker_common_name: "remote-exec-broker".to_string(),
        daemon_specs: vec![
            DaemonCertSpec::localhost("builder-a", "00000000-0000-4000-8000-0000000000b1"),
            DaemonCertSpec::localhost("builder-a", "00000000-0000-4000-8000-0000000000b1"),
        ],
    };

    let error = build_dev_init_bundle(&spec).expect_err("duplicate target must fail");
    assert!(error.to_string().contains("duplicate target `builder-a`"));
}

#[test]
fn rejects_empty_common_names() {
    let spec = DevInitSpec {
        broker_id: None,
        ca_common_name: " ".to_string(),
        broker_common_name: "remote-exec-broker".to_string(),
        daemon_specs: vec![DaemonCertSpec::localhost(
            "builder-a",
            "00000000-0000-4000-8000-0000000000b1",
        )],
    };
    let error = build_dev_init_bundle(&spec).expect_err("empty CA common name must fail");
    assert!(error.to_string().contains("CA common name cannot be empty"));

    let spec = DevInitSpec {
        broker_id: None,
        ca_common_name: "remote-exec-ca".to_string(),
        broker_common_name: "\t".to_string(),
        daemon_specs: vec![DaemonCertSpec::localhost(
            "builder-a",
            "00000000-0000-4000-8000-0000000000b1",
        )],
    };
    let error = build_dev_init_bundle(&spec).expect_err("empty broker common name must fail");
    assert!(
        error
            .to_string()
            .contains("broker common name cannot be empty")
    );
}

#[test]
fn daemon_cert_spec_validates_without_dev_init_wrapper() {
    let daemon = DaemonCertSpec {
        daemon_id: "00000000-0000-4000-8000-0000000000b1".into(),
        target: "bad target".to_string(),
        sans: vec![SubjectAltName::Dns("builder-a.example.com".to_string())],
    };
    let error = daemon
        .validate()
        .expect_err("unsafe target names must fail");
    assert!(
        error
            .to_string()
            .contains("must be filename-safe and TOML-safe")
    );

    let daemon = DaemonCertSpec {
        daemon_id: "00000000-0000-4000-8000-0000000000b1".into(),
        target: "builder-a".to_string(),
        sans: vec![SubjectAltName::Dns(" ".to_string())],
    };
    let error = daemon.validate().expect_err("empty DNS SAN must fail");
    assert!(error.to_string().contains("contains an empty DNS SAN"));
}

#[test]
fn daemon_cert_spec_requires_an_explicit_identity() {
    let spec = serde_json::json!({
        "target": "builder-a",
        "sans": [{"Dns": "localhost"}],
    });
    assert!(serde_json::from_value::<DaemonCertSpec>(spec.clone()).is_err());
    let mut null_id = spec;
    null_id["daemon_id"] = serde_json::Value::Null;
    assert!(serde_json::from_value::<DaemonCertSpec>(null_id).is_err());
    let empty_id = DaemonCertSpec::localhost("builder-a", "");
    let ca = remote_exec_pki::generate_ca("test-ca").unwrap();
    assert!(ca.issue_daemon_cert(&empty_id).is_err());
}

#[test]
fn generates_bundle_for_requested_targets() {
    let spec = DevInitSpec {
        broker_id: None,
        ca_common_name: "remote-exec-ca".to_string(),
        broker_common_name: "remote-exec-broker".to_string(),
        daemon_specs: vec![DaemonCertSpec {
            daemon_id: "00000000-0000-4000-8000-0000000000b1".into(),
            target: "builder-a".to_string(),
            sans: vec![
                SubjectAltName::Dns("builder-a.example.com".to_string()),
                SubjectAltName::Ip(IpAddr::V4(Ipv4Addr::new(10, 0, 0, 12))),
            ],
        }],
    };

    let bundle = build_dev_init_bundle(&spec).expect("bundle should generate");
    assert_pem_pair(&bundle.ca.cert_pem, bundle.ca.key_pem.as_str());
    assert_pem_pair(&bundle.broker.cert_pem, bundle.broker.key_pem.as_str());
    assert!(bundle.daemons.contains_key("builder-a"));
    assert_pem_pair(
        &bundle.daemons["builder-a"].cert_pem,
        bundle.daemons["builder-a"].key_pem.as_str(),
    );
}

#[test]
fn writes_dev_init_bundle_with_expected_paths() {
    let spec = DevInitSpec {
        broker_id: None,
        ca_common_name: "remote-exec-ca".to_string(),
        broker_common_name: "remote-exec-broker".to_string(),
        daemon_specs: vec![DaemonCertSpec::localhost(
            "builder-a",
            "00000000-0000-4000-8000-0000000000b1",
        )],
    };
    let bundle = build_dev_init_bundle(&spec).expect("bundle should generate");
    let tempdir = tempfile::tempdir().expect("tempdir");
    let out_dir = tempdir.path().join("certs");

    let manifest =
        write_dev_init_bundle(&spec, &bundle, &out_dir, true).expect("bundle should write");

    assert_eq!(manifest.ca.cert_pem, out_dir.join(CA_CERT_FILENAME));
    assert_eq!(manifest.ca.key_pem, out_dir.join(CA_KEY_FILENAME));
    let daemon_id = &spec.daemon_specs[0].daemon_id;
    assert_eq!(&manifest.daemons["builder-a"].daemon_id, daemon_id);
    let mut reader = std::io::Cursor::new(bundle.daemons["builder-a"].cert_pem.as_bytes());
    let der = rustls_pemfile::certs(&mut reader).next().unwrap().unwrap();
    assert_eq!(
        remote_exec_pki::required_principal_id(
            der.as_ref(),
            remote_exec_pki::Principal::daemon(""),
            "daemon",
        )
        .unwrap(),
        *daemon_id,
    );
    assert_eq!(manifest.broker.cert_pem, out_dir.join("broker.pem"));
    assert_eq!(manifest.broker.key_pem, out_dir.join("broker.key"));
    assert_eq!(
        manifest.daemons["builder-a"].cert_pem(),
        out_dir.join("daemons").join("builder-a.pem").as_path()
    );
    assert_eq!(
        manifest.daemons["builder-a"].key_pem(),
        out_dir.join("daemons").join("builder-a.key").as_path()
    );
    let manifest_json: serde_json::Value = serde_json::from_slice(
        &std::fs::read(out_dir.join("certs-manifest.json")).expect("manifest file"),
    )
    .expect("manifest JSON");
    assert!(manifest_json.get("reverse_broker").is_none());
    assert!(manifest_json.get("reverse_daemons").is_none());
    assert!(!out_dir.join("reverse").exists());
    assert!(out_dir.join("certs-manifest.json").exists());
}

#[test]
fn partial_bundle_rewrite_reports_written_paths_and_preserves_unwritten_material() {
    let spec = DevInitSpec {
        broker_id: None,
        ca_common_name: "remote-exec-ca".to_string(),
        broker_common_name: "remote-exec-broker".to_string(),
        daemon_specs: vec![DaemonCertSpec::localhost(
            "builder-a",
            "00000000-0000-4000-8000-0000000000b1",
        )],
    };
    let initial = build_dev_init_bundle(&spec).expect("initial bundle");
    let replacement = build_dev_init_bundle(&spec).expect("replacement bundle");
    let tempdir = tempfile::tempdir().expect("tempdir");
    let out_dir = tempdir.path();
    let manifest = write_dev_init_bundle(&spec, &initial, out_dir, false).expect("initial write");
    let manifest_path = out_dir.join("certs-manifest.json");
    let original_manifest = std::fs::read(&manifest_path).expect("original manifest");

    // A real temp-path conflict fails after three successful replacements. It
    // must leave the old key available and stop before later bundle members.
    let conflict = out_dir.join("broker.key.tmp");
    std::fs::create_dir(&conflict).expect("block replacement key write");
    let error = write_dev_init_bundle(&spec, &replacement, out_dir, true)
        .expect_err("a key temp-path conflict must fail the bundle");
    assert_eq!(
        error.to_string(),
        format!(
            "previously written paths: {}, {}, {}",
            manifest.ca.cert_pem.display(),
            manifest.ca.key_pem.display(),
            manifest.broker.cert_pem.display()
        )
    );
    assert!(format!("{error:#}").contains(&conflict.display().to_string()));
    assert_eq!(
        std::fs::read_to_string(&manifest.ca.cert_pem).expect("replaced CA certificate"),
        replacement.ca.cert_pem
    );
    assert_eq!(
        std::fs::read_to_string(&manifest.ca.key_pem).expect("replaced CA key"),
        replacement.ca.key_pem.as_str()
    );
    assert_eq!(
        std::fs::read_to_string(&manifest.broker.cert_pem).expect("replaced broker certificate"),
        replacement.broker.cert_pem
    );
    assert_eq!(
        std::fs::read_to_string(&manifest.broker.key_pem).expect("preserved broker key"),
        initial.broker.key_pem.as_str()
    );
    let daemon = &manifest.daemons["builder-a"];
    assert_eq!(
        std::fs::read_to_string(daemon.cert_pem()).expect("preserved daemon certificate"),
        initial.daemons["builder-a"].cert_pem
    );
    assert_eq!(
        std::fs::read_to_string(daemon.key_pem()).expect("preserved daemon key"),
        initial.daemons["builder-a"].key_pem.as_str()
    );
    assert_eq!(
        std::fs::read(&manifest_path).expect("preserved manifest"),
        original_manifest
    );
    #[cfg(unix)]
    {
        use std::os::unix::fs::PermissionsExt;

        for key in [&manifest.ca.key_pem, &manifest.broker.key_pem] {
            assert_eq!(
                std::fs::metadata(key)
                    .expect("private key metadata")
                    .permissions()
                    .mode()
                    & 0o777,
                0o600
            );
        }
    }

    std::fs::remove_dir(conflict).expect("remove injected conflict");
    write_dev_init_bundle(&spec, &replacement, out_dir, true).expect("retry complete bundle");
    assert_eq!(
        std::fs::read_to_string(&manifest.broker.key_pem).expect("retried broker key"),
        replacement.broker.key_pem.as_str()
    );
    assert_eq!(
        std::fs::read_to_string(daemon.key_pem()).expect("retried daemon key"),
        replacement.daemons["builder-a"].key_pem.as_str()
    );
}

#[cfg(target_os = "linux")]
#[test]
fn force_rewrite_of_ca_pair_does_not_delete_destination_before_replace() {
    let spec = DevInitSpec {
        broker_id: None,
        ca_common_name: "remote-exec-ca".to_string(),
        broker_common_name: "remote-exec-broker".to_string(),
        daemon_specs: vec![DaemonCertSpec::localhost(
            "builder-a",
            "00000000-0000-4000-8000-0000000000b1",
        )],
    };
    let initial = build_dev_init_bundle(&spec).expect("initial bundle").ca;
    let replacement = build_dev_init_bundle(&spec).expect("replacement bundle").ca;
    let tempdir = tempfile::tempdir().expect("tempdir");

    write_ca_pair(&initial, tempdir.path(), false).expect("initial write");

    let watch = linux_inotify::DirectoryWatch::new(tempdir.path());
    write_ca_pair(&replacement, tempdir.path(), true).expect("replacement write");

    assert_eq!(
        std::fs::read_to_string(tempdir.path().join(CA_KEY_FILENAME)).expect("read key"),
        replacement.key_pem.as_str()
    );
    assert!(
        !watch.saw_delete_for(CA_KEY_FILENAME),
        "destination was deleted before replacement"
    );
}

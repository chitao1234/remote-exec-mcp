use std::path::{Path, PathBuf};

pub const TEST_BROKER_ID: &str = "00000000-0000-4000-8000-0000000000a1";

#[derive(Clone)]
pub struct TestCerts {
    pub ca_cert: PathBuf,
    pub client_cert: PathBuf,
    pub client_key: PathBuf,
    pub daemon_cert: PathBuf,
    pub daemon_key: PathBuf,
}

pub fn write_test_certs(dir: &Path) -> TestCerts {
    write_test_certs_for_daemon_spec(
        dir,
        remote_exec_pki::DaemonCertSpec::localhost(
            "builder-a",
            "00000000-0000-4000-8000-0000000000b1",
        ),
    )
}

pub fn write_test_certs_for_daemon_spec(
    dir: &Path,
    daemon_spec: remote_exec_pki::DaemonCertSpec,
) -> TestCerts {
    write_test_certs_for_spec(
        dir,
        &remote_exec_pki::DevInitSpec {
            broker_id: Some(TEST_BROKER_ID.to_string()),
            ca_common_name: "remote-exec-ca".to_string(),
            broker_common_name: "remote-exec-broker".to_string(),
            daemon_specs: vec![daemon_spec],
        },
    )
}

pub fn write_test_certs_for_spec(dir: &Path, spec: &remote_exec_pki::DevInitSpec) -> TestCerts {
    let bundle = remote_exec_pki::build_dev_init_bundle(spec).unwrap();
    write_bundle(dir, spec, &bundle)
}

/// Re-sign a localhost broker leaf with arbitrary URI SANs under the same CA.
/// This bypasses the production issuer's principal validation for rejection tests.
pub fn replace_broker_uri_sans(certs: &TestCerts, uris: &[&str]) {
    use rcgen::{CertificateParams, DnType, ExtendedKeyUsagePurpose, Issuer, KeyPair, SanType};

    let ca_key = KeyPair::from_pem(
        &std::fs::read_to_string(
            certs
                .ca_cert
                .with_file_name(remote_exec_pki::CA_KEY_FILENAME),
        )
        .unwrap(),
    )
    .unwrap();
    let issuer =
        Issuer::from_ca_cert_pem(&std::fs::read_to_string(&certs.ca_cert).unwrap(), ca_key)
            .unwrap();
    let key = KeyPair::from_pem(&std::fs::read_to_string(&certs.client_key).unwrap()).unwrap();
    let mut params = CertificateParams::new(vec!["localhost".to_string()]).unwrap();
    params
        .distinguished_name
        .push(DnType::CommonName, "localhost");
    params.extended_key_usages = vec![
        ExtendedKeyUsagePurpose::ClientAuth,
        ExtendedKeyUsagePurpose::ServerAuth,
    ];
    params.subject_alt_names.extend(
        uris.iter()
            .map(|uri| SanType::URI((*uri).try_into().unwrap())),
    );
    std::fs::write(
        &certs.client_cert,
        params.signed_by(&key, &issuer).unwrap().pem(),
    )
    .unwrap();
}

/// Sign fresh test certificates with supplied RSA keys, without requiring an
/// OpenSSL executable or changing the production PKI's default key algorithm.
pub fn write_rsa_test_certs_for_spec(
    dir: &Path,
    spec: &remote_exec_pki::DevInitSpec,
    ca_key_pem: &str,
    broker_key_pem: &str,
    daemon_key_pem: &str,
) -> TestCerts {
    use remote_exec_pki::{
        CertificateOptions, DEFAULT_CA_VALIDITY_DAYS, GeneratedDevInitBundle, KeyAlgorithm,
        SubjectAltName, generate_ca_with_options,
    };

    spec.validate().unwrap();
    assert_eq!(spec.daemon_specs.len(), 1, "RSA fixture has one daemon key");
    let ca = generate_ca_with_options(
        &spec.ca_common_name,
        &CertificateOptions {
            algorithm: KeyAlgorithm::Rsa2048,
            validity_days: DEFAULT_CA_VALIDITY_DAYS,
            key_pem: Some(ca_key_pem),
        },
    )
    .unwrap();
    let broker = ca
        .issue_broker_cert_with_options(
            &spec.broker_common_name,
            spec.broker_id.as_deref(),
            &[],
            &CertificateOptions {
                key_pem: Some(broker_key_pem),
                ..Default::default()
            },
        )
        .unwrap();
    let daemon_spec = &spec.daemon_specs[0];
    let daemon = ca
        .issue_daemon_cert_with_options(
            daemon_spec,
            &CertificateOptions {
                key_pem: Some(daemon_key_pem),
                ..Default::default()
            },
        )
        .unwrap();
    let daemons: std::collections::BTreeMap<_, _> =
        [(daemon_spec.target.clone(), daemon)].into_iter().collect();
    let bundle = GeneratedDevInitBundle {
        ca: ca.pem_pair().clone(),
        broker,
        daemons,
        broker_sans: vec![SubjectAltName::Dns(spec.broker_common_name.clone())],
    };
    write_bundle(dir, spec, &bundle)
}

fn write_bundle(
    dir: &Path,
    spec: &remote_exec_pki::DevInitSpec,
    bundle: &remote_exec_pki::GeneratedDevInitBundle,
) -> TestCerts {
    let out_dir = dir.join("certs");
    let manifest = remote_exec_pki::write_dev_init_bundle(spec, bundle, &out_dir, true).unwrap();
    let daemon = manifest.daemons.get(&spec.daemon_specs[0].target).unwrap();

    TestCerts {
        ca_cert: manifest.ca.cert_pem.clone(),
        client_cert: manifest.broker.cert_pem.clone(),
        client_key: manifest.broker.key_pem.clone(),
        daemon_cert: daemon.cert_pem().to_path_buf(),
        daemon_key: daemon.key_pem().to_path_buf(),
    }
}

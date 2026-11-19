use std::path::{Path, PathBuf};

#[derive(Clone)]
pub struct TestCerts {
    pub ca_cert: PathBuf,
    pub client_cert: PathBuf,
    pub client_key: PathBuf,
    pub daemon_cert: PathBuf,
    pub daemon_key: PathBuf,
}

pub fn write_test_certs(dir: &Path) -> TestCerts {
    write_test_certs_for_daemon_spec(dir, remote_exec_pki::DaemonCertSpec::localhost("builder-a"))
}

pub fn write_test_certs_for_daemon_spec(
    dir: &Path,
    daemon_spec: remote_exec_pki::DaemonCertSpec,
) -> TestCerts {
    write_test_certs_for_spec(
        dir,
        &remote_exec_pki::DevInitSpec {
            broker_id: None,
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
    use rcgen::{
        BasicConstraints, CertificateParams, DnType, ExtendedKeyUsagePurpose, IsCa, Issuer,
        KeyPair, SanType,
    };
    use remote_exec_pki::{GeneratedDevInitBundle, GeneratedPemPair, Principal, PrivateKeyPem};

    spec.validate().unwrap();
    assert_eq!(spec.daemon_specs.len(), 1, "RSA fixture has one daemon key");
    let rsa_key = |pem| {
        let key = KeyPair::from_pem_and_sign_algo(pem, &rcgen::PKCS_RSA_SHA256).unwrap();
        assert_eq!(key.algorithm(), &rcgen::PKCS_RSA_SHA256);
        key
    };
    let ca_key = rsa_key(ca_key_pem);
    let broker_key = rsa_key(broker_key_pem);
    let daemon_key = rsa_key(daemon_key_pem);
    let pair = |certificate: rcgen::Certificate, key: &KeyPair| GeneratedPemPair {
        cert_pem: certificate.pem(),
        key_pem: PrivateKeyPem::new(key.serialize_pem()),
    };

    let mut ca_params = CertificateParams::default();
    ca_params
        .distinguished_name
        .push(DnType::CommonName, &spec.ca_common_name);
    ca_params.is_ca = IsCa::Ca(BasicConstraints::Constrained(0));
    let ca = pair(ca_params.self_signed(&ca_key).unwrap(), &ca_key);
    let issuer = Issuer::new(ca_params, ca_key);

    let mut broker_params = CertificateParams::new(vec![spec.broker_common_name.clone()]).unwrap();
    broker_params
        .distinguished_name
        .push(DnType::CommonName, &spec.broker_common_name);
    broker_params.extended_key_usages = vec![
        ExtendedKeyUsagePurpose::ClientAuth,
        ExtendedKeyUsagePurpose::ServerAuth,
    ];
    if let Some(id) = spec.broker_id.as_deref() {
        broker_params.subject_alt_names.push(SanType::URI(
            Principal::broker(id).uri().unwrap().try_into().unwrap(),
        ));
    }
    let broker = pair(
        broker_params.signed_by(&broker_key, &issuer).unwrap(),
        &broker_key,
    );

    let daemon_spec = &spec.daemon_specs[0];
    let mut daemon_params = CertificateParams::default();
    daemon_params
        .distinguished_name
        .push(DnType::CommonName, &daemon_spec.target);
    daemon_params.extended_key_usages = vec![
        ExtendedKeyUsagePurpose::ServerAuth,
        ExtendedKeyUsagePurpose::ClientAuth,
    ];
    for san in &daemon_spec.sans {
        daemon_params.subject_alt_names.push(match san {
            remote_exec_pki::SubjectAltName::Dns(name) => {
                SanType::DnsName(name.clone().try_into().unwrap())
            }
            remote_exec_pki::SubjectAltName::Ip(address) => SanType::IpAddress(*address),
        });
    }
    daemon_params.subject_alt_names.push(SanType::URI(
        Principal::daemon(
            daemon_spec
                .daemon_id
                .as_deref()
                .unwrap_or(&daemon_spec.target),
        )
        .uri()
        .unwrap()
        .try_into()
        .unwrap(),
    ));
    let daemon = pair(
        daemon_params.signed_by(&daemon_key, &issuer).unwrap(),
        &daemon_key,
    );
    let daemons: std::collections::BTreeMap<_, _> =
        [(daemon_spec.target.clone(), daemon)].into_iter().collect();
    let bundle = GeneratedDevInitBundle {
        ca,
        broker: broker.clone(),
        reverse_broker: broker,
        reverse_daemons: daemons.clone(),
        daemons,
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

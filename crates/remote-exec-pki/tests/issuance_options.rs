use rcgen::{BasicConstraints, CertificateParams, IsCa, KeyPair, KeyUsagePurpose};
use remote_exec_pki::{
    CertificateOptions, DaemonCertSpec, KeyAlgorithm, Principal, SubjectAltName, generate_ca,
    generate_ca_with_options, inspect_certificate, load_ca_from_pem, required_principal_id,
};
use time::{Duration, OffsetDateTime};

fn der(pem: &str) -> Vec<u8> {
    rustls_pemfile::certs(&mut pem.as_bytes())
        .next()
        .unwrap()
        .unwrap()
        .to_vec()
}

#[test]
fn all_key_algorithms_generate_matching_keys_and_sign_leaf_certificates() {
    for (algorithm, description) in [
        (KeyAlgorithm::EcdsaP256, "EC (256 bits)"),
        (KeyAlgorithm::EcdsaP384, "EC (384 bits)"),
        (KeyAlgorithm::Rsa2048, "RSA (2048 bits)"),
        (KeyAlgorithm::Rsa3072, "RSA (3072 bits)"),
        (KeyAlgorithm::Rsa4096, "RSA (4096 bits)"),
    ] {
        let ca = generate_ca_with_options(
            "algorithm-ca",
            &CertificateOptions {
                algorithm,
                validity_days: 30,
                key_pem: None,
            },
        )
        .unwrap();
        let info = inspect_certificate(ca.cert_pem(), Some(ca.key_pem().as_str())).unwrap();
        assert_eq!(info.public_key, description);
        assert!(info.is_ca && info.currently_valid);
        assert_eq!(info.private_key_matches, Some(true));
        // Loading verifies the SPKI and preserves this algorithm for signing.
        let ca = load_ca_from_pem(ca.cert_pem(), ca.key_pem().as_str()).unwrap();
        let leaf = ca
            .issue_daemon_cert(&DaemonCertSpec::localhost(
                "builder-a",
                "00000000-0000-4000-8000-0000000000b1",
            ))
            .unwrap();
        let info = inspect_certificate(&leaf.cert_pem, Some(leaf.key_pem.as_str())).unwrap();
        assert!(!info.is_ca && info.currently_valid);
        assert!(info.issuer.contains("algorithm-ca"));
    }
}

#[test]
fn reissuing_with_the_same_key_keeps_identity_and_changes_serial_and_sans() {
    let ca = generate_ca("reissue-ca").unwrap();
    let id = "00000000-0000-4000-8000-0000000000a1";
    let original = ca
        .issue_broker_cert_with_principal("broker", Some(id))
        .unwrap();
    let replacement = ca
        .issue_broker_cert_with_options(
            "broker",
            Some(id),
            &[
                SubjectAltName::Dns("broker.example.com".into()),
                SubjectAltName::Ip("::1".parse().unwrap()),
            ],
            &CertificateOptions {
                key_pem: Some(original.key_pem.as_str()),
                ..Default::default()
            },
        )
        .unwrap();
    let old = inspect_certificate(&original.cert_pem, Some(original.key_pem.as_str())).unwrap();
    let new = inspect_certificate(&replacement.cert_pem, Some(original.key_pem.as_str())).unwrap();
    assert_ne!(old.serial_number, new.serial_number);
    assert_ne!(old.sha256_fingerprint, new.sha256_fingerprint);
    assert_eq!(new.private_key_matches, Some(true));
    assert_eq!(replacement.key_pem.as_str(), original.key_pem.as_str());
    assert_eq!(
        new.subject_alt_names,
        vec![
            "uri:remote-exec://remote-exec.invalid/broker/00000000-0000-4000-8000-0000000000a1",
            "dns:broker.example.com",
            "ip:::1",
        ]
    );
    assert_eq!(
        required_principal_id(&der(&replacement.cert_pem), Principal::broker(""), "broker")
            .unwrap(),
        id
    );
    let other = KeyPair::generate().unwrap();
    assert!(inspect_certificate(&replacement.cert_pem, Some(&other.serialize_pem())).is_err());
}

#[test]
fn identity_only_leaves_keep_a_single_principal_and_both_tls_usages() {
    let ca = generate_ca("identity-ca").unwrap();
    let broker_id = "00000000-0000-4000-8000-0000000000a1";
    let daemon_id = "00000000-0000-4000-8000-0000000000b1";
    let broker = ca
        .issue_broker_identity_cert_with_options("broker-label", broker_id, &Default::default())
        .unwrap();
    let daemon = ca
        .issue_daemon_cert(&DaemonCertSpec {
            target: "daemon-label".into(),
            daemon_id: daemon_id.into(),
            sans: Vec::new(),
        })
        .unwrap();
    for (pair, role, id) in [
        (broker, Principal::broker(""), broker_id),
        (daemon, Principal::daemon(""), daemon_id),
    ] {
        let leaf = der(&pair.cert_pem);
        assert_eq!(required_principal_id(&leaf, role, "leaf").unwrap(), id);
        let (_, certificate) = x509_parser::parse_x509_certificate(&leaf).unwrap();
        let sans = certificate.subject_alternative_name().unwrap().unwrap();
        assert_eq!(sans.value.general_names.len(), 1);
        let usage = certificate.extended_key_usage().unwrap().unwrap();
        assert!(usage.value.client_auth && usage.value.server_auth);
    }
}

#[test]
fn leaf_validity_is_backdated_and_bounded_by_both_ends_of_the_ca_window() {
    let ca = generate_ca_with_options(
        "short-ca",
        &CertificateOptions {
            validity_days: 1,
            ..Default::default()
        },
    )
    .unwrap();
    let ca_der = der(ca.cert_pem());
    let (_, cert) = x509_parser::parse_x509_certificate(&ca_der).unwrap();
    let leaf = ca
        .issue_daemon_cert_with_options(
            &DaemonCertSpec::localhost("builder-a", "00000000-0000-4000-8000-0000000000b1"),
            &CertificateOptions {
                validity_days: 100,
                ..Default::default()
            },
        )
        .unwrap();
    let leaf_der = der(&leaf.cert_pem);
    let (_, leaf) = x509_parser::parse_x509_certificate(&leaf_der).unwrap();
    assert!(leaf.validity().not_before >= cert.validity().not_before);
    assert_eq!(leaf.validity().not_after, cert.validity().not_after);
    let now = OffsetDateTime::now_utc();
    assert!(leaf.validity().not_before.to_datetime() >= now - Duration::minutes(6));
    assert!(leaf.validity().not_after.to_datetime() <= now + Duration::days(1));
}

#[test]
fn invalid_validity_and_invalid_issuers_fail_before_issuing() {
    for days in [0, u32::MAX] {
        assert!(
            generate_ca_with_options(
                "ca",
                &CertificateOptions {
                    validity_days: days,
                    ..Default::default()
                }
            )
            .is_err()
        );
    }
    let key = KeyPair::generate().unwrap();
    let mut params = CertificateParams::new(Vec::new()).unwrap();
    let leaf = params.self_signed(&key).unwrap();
    assert!(load_ca_from_pem(&leaf.pem(), &key.serialize_pem()).is_err());
    params.is_ca = IsCa::Ca(BasicConstraints::Constrained(0));
    params.key_usages = vec![KeyUsagePurpose::DigitalSignature];
    let ca = params.self_signed(&key).unwrap();
    assert!(load_ca_from_pem(&ca.pem(), &key.serialize_pem()).is_err());
    params.key_usages = vec![KeyUsagePurpose::KeyCertSign];
    let now = OffsetDateTime::now_utc();
    for (start, end) in [
        (now - Duration::days(2), now - Duration::days(1)),
        (now + Duration::days(1), now + Duration::days(2)),
    ] {
        params.not_before = start;
        params.not_after = end;
        let ca = params.self_signed(&key).unwrap();
        let ca = load_ca_from_pem(&ca.pem(), &key.serialize_pem()).unwrap();
        assert!(
            ca.issue_daemon_cert(&DaemonCertSpec::localhost(
                "builder-a",
                "00000000-0000-4000-8000-0000000000b1"
            ))
            .is_err()
        );
    }
}

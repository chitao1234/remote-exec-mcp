#![allow(dead_code)]

use std::net::{IpAddr, Ipv4Addr, Ipv6Addr};
use std::path::Path;
use std::process::{Command, Output};

use x509_parser::extensions::GeneralName;
use x509_parser::public_key::PublicKey;

pub const BROKER_ID: &str = "00000000-0000-4000-8000-0000000000a1";
pub const DAEMON_ID: &str = "00000000-0000-4000-8000-0000000000b1";
// Existing, checked-in, public test material; key-reuse coverage does not need
// to generate another RSA key or copy fixture secrets into a new test home.
pub const RSA_KEY: &str =
    include_str!("../../../remote-exec-daemon-cpp/tests/fixtures/tls/server.key");

pub fn admin() -> Command {
    Command::new(env!("CARGO_BIN_EXE_remote-exec-admin"))
}

pub fn assert_success(output: &Output) {
    assert!(
        output.status.success(),
        "stdout:\n{}\nstderr:\n{}",
        String::from_utf8_lossy(&output.stdout),
        String::from_utf8_lossy(&output.stderr)
    );
}

pub fn assert_failure_contains(output: &Output, expected: &str) {
    assert!(!output.status.success(), "command unexpectedly succeeded");
    let stderr = String::from_utf8_lossy(&output.stderr);
    assert!(
        stderr.contains(expected),
        "expected {expected:?}:\n{stderr}"
    );
}

pub fn init_ca(out_dir: &Path) {
    let output = admin()
        .args(["certs", "init-ca", "--out-dir"])
        .arg(out_dir)
        .output()
        .expect("init-ca runs");
    assert_success(&output);
}

pub fn issue_command(command: &str, ca_dir: &Path, out_dir: &Path) -> Command {
    let mut cli = admin();
    cli.args(["certs", command, "--ca-cert-pem"])
        .arg(ca_dir.join("ca.pem"))
        .arg("--ca-key-pem")
        .arg(ca_dir.join("ca.key"))
        .arg("--out-dir")
        .arg(out_dir);
    cli
}

pub fn cert_der(path: &Path) -> Vec<u8> {
    let pem = std::fs::read(path).unwrap();
    rustls_pemfile::certs(&mut pem.as_slice())
        .next()
        .expect("one certificate")
        .unwrap()
        .as_ref()
        .to_vec()
}

#[derive(Debug)]
pub struct CertificateFacts {
    pub key_algorithm: String,
    pub signature_algorithm: String,
    pub public_key: Vec<u8>,
    pub sans: Vec<String>,
    pub principals: Vec<remote_exec_pki::Principal>,
    pub not_before: i64,
    pub not_after: i64,
}

pub fn certificate(path: &Path) -> CertificateFacts {
    let der = cert_der(path);
    let (_, cert) = x509_parser::parse_x509_certificate(&der).unwrap();
    let key_algorithm = match cert.public_key().parsed().unwrap() {
        PublicKey::RSA(key) => format!("rsa-{}", key.key_size()),
        PublicKey::EC(_) => match cert
            .public_key()
            .algorithm
            .parameters
            .as_ref()
            .unwrap()
            .as_oid()
            .unwrap()
            .to_id_string()
            .as_str()
        {
            "1.2.840.10045.3.1.7" => "ecdsa-p256".to_string(),
            "1.3.132.0.34" => "ecdsa-p384".to_string(),
            unknown => panic!("unexpected EC curve {unknown}"),
        },
        key => panic!("unexpected test certificate public key {key:?}"),
    };
    let sans = cert
        .subject_alternative_name()
        .unwrap()
        .map(|extension| {
            extension
                .value
                .general_names
                .iter()
                .filter_map(|name| match name {
                    GeneralName::DNSName(name) => Some(format!("dns:{name}")),
                    GeneralName::IPAddress(bytes) => {
                        let ip = match bytes.len() {
                            4 => IpAddr::V4(Ipv4Addr::from(<[u8; 4]>::try_from(*bytes).unwrap())),
                            16 => IpAddr::V6(Ipv6Addr::from(<[u8; 16]>::try_from(*bytes).unwrap())),
                            len => panic!("invalid IP SAN length {len}"),
                        };
                        Some(format!("ip:{ip}"))
                    }
                    _ => None,
                })
                .collect()
        })
        .unwrap_or_default();
    CertificateFacts {
        key_algorithm,
        signature_algorithm: cert.signature_algorithm.algorithm.to_id_string(),
        public_key: cert.public_key().raw.to_vec(),
        sans,
        principals: remote_exec_pki::certificate_principals(&der).unwrap(),
        not_before: cert.validity().not_before.timestamp(),
        not_after: cert.validity().not_after.timestamp(),
    }
}

pub fn assert_validity_days(cert: &CertificateFacts, days: u32) {
    // Issuance may backdate not_before to tolerate ordinary clock skew. The
    // requested duration controls expiration rather than the backdating margin.
    let lifetime = cert.not_after - cert.not_before;
    let requested = i64::from(days) * 86400;
    assert!(
        (requested..=requested + 15 * 60).contains(&lifetime),
        "expected {days} days with a modest clock-skew margin, got {lifetime} seconds"
    );
}

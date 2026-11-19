use anyhow::{Context, ensure};
use rcgen::{KeyPair, PublicKeyData};
use serde::Serialize;
use sha2::{Digest, Sha256};
use time::format_description::well_known::Rfc3339;
use x509_parser::{extensions::GeneralName, public_key::PublicKey};

#[derive(Debug, Serialize)]
pub struct CertificateInfo {
    pub subject: String,
    pub issuer: String,
    pub serial_number: String,
    pub not_before: String,
    pub not_after: String,
    pub currently_valid: bool,
    pub is_ca: bool,
    pub public_key: String,
    pub signature_algorithm: String,
    pub subject_alt_names: Vec<String>,
    pub sha256_fingerprint: String,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub private_key_matches: Option<bool>,
}

/// Inspect the first certificate in a PEM file, optionally verifying that the
/// supplied unencrypted PKCS#8 private key belongs to it. No trust is implied.
pub fn inspect_certificate(
    cert_pem: &str,
    key_pem: Option<&str>,
) -> anyhow::Result<CertificateInfo> {
    let der = certificate_der(cert_pem)?;
    let (_, cert) = x509_parser::parse_x509_certificate(&der)
        .map_err(|error| anyhow::anyhow!("parsing certificate DER: {error}"))?;
    let private_key_matches = if let Some(pem) = key_pem {
        let key = KeyPair::from_pem(pem).context("parsing private key (expected PKCS#8 PEM)")?;
        ensure!(
            cert.public_key().raw == key.subject_public_key_info(),
            "certificate and private key do not match"
        );
        Some(true)
    } else {
        None
    };
    let public_key = match cert.public_key().parsed()? {
        PublicKey::RSA(key) => format!("RSA ({} bits)", key.key_size()),
        PublicKey::EC(key) => format!("EC ({} bits)", key.key_size()),
        _ => cert.public_key().algorithm.algorithm.to_id_string(),
    };
    let signature_oid = cert.signature_algorithm.algorithm.to_id_string();
    let signature_algorithm = match signature_oid.as_str() {
        "1.2.840.113549.1.1.11" => "RSA/SHA-256",
        "1.2.840.113549.1.1.12" => "RSA/SHA-384",
        "1.2.840.113549.1.1.13" => "RSA/SHA-512",
        "1.2.840.10045.4.3.2" => "ECDSA/SHA-256",
        "1.2.840.10045.4.3.3" => "ECDSA/SHA-384",
        "1.2.840.10045.4.3.4" => "ECDSA/SHA-512",
        _ => &signature_oid,
    }
    .to_string();
    let mut subject_alt_names = Vec::new();
    if let Some(extension) = cert.subject_alternative_name()? {
        for name in &extension.value.general_names {
            subject_alt_names.push(match name {
                GeneralName::DNSName(name) => format!("dns:{name}"),
                GeneralName::URI(uri) => format!("uri:{uri}"),
                GeneralName::IPAddress(bytes) if bytes.len() == 4 => {
                    format!(
                        "ip:{}",
                        std::net::Ipv4Addr::from(<[u8; 4]>::try_from(*bytes)?)
                    )
                }
                GeneralName::IPAddress(bytes) if bytes.len() == 16 => {
                    format!(
                        "ip:{}",
                        std::net::Ipv6Addr::from(<[u8; 16]>::try_from(*bytes)?)
                    )
                }
                other => other.to_string(),
            });
        }
    }
    let sha256_fingerprint = Sha256::digest(&der)
        .iter()
        .map(|byte| format!("{byte:02x}"))
        .collect::<Vec<_>>()
        .join(":");
    Ok(CertificateInfo {
        subject: cert.subject().to_string(),
        issuer: cert.issuer().to_string(),
        serial_number: cert.raw_serial_as_string(),
        not_before: cert.validity().not_before.to_datetime().format(&Rfc3339)?,
        not_after: cert.validity().not_after.to_datetime().format(&Rfc3339)?,
        currently_valid: cert.validity().is_valid(),
        is_ca: cert.is_ca(),
        public_key,
        signature_algorithm,
        subject_alt_names,
        sha256_fingerprint,
        private_key_matches,
    })
}

pub(crate) fn certificate_der(cert_pem: &str) -> anyhow::Result<Vec<u8>> {
    rustls_pemfile::certs(&mut cert_pem.as_bytes())
        .next()
        .transpose()
        .context("reading certificate PEM")?
        .context("missing certificate PEM block")
        .map(|der| der.to_vec())
}

use anyhow::{Context, ensure};
use rcgen::{CertificateParams, KeyPair, SerialNumber};
use rsa::{
    RsaPrivateKey,
    pkcs8::EncodePrivateKey,
    rand_core::{OsRng, RngCore},
};
use rustls_pki_types::PrivatePkcs8KeyDer;
use time::{Duration, OffsetDateTime};

pub const DEFAULT_CA_VALIDITY_DAYS: u32 = 3650;
pub const DEFAULT_LEAF_VALIDITY_DAYS: u32 = 365;

#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub enum KeyAlgorithm {
    #[default]
    EcdsaP256,
    EcdsaP384,
    Rsa2048,
    Rsa3072,
    Rsa4096,
}

impl KeyAlgorithm {
    fn generate(self) -> anyhow::Result<KeyPair> {
        let bits = match self {
            Self::EcdsaP256 => return Ok(KeyPair::generate_for(&rcgen::PKCS_ECDSA_P256_SHA256)?),
            Self::EcdsaP384 => return Ok(KeyPair::generate_for(&rcgen::PKCS_ECDSA_P384_SHA384)?),
            Self::Rsa2048 => 2048,
            Self::Rsa3072 => 3072,
            Self::Rsa4096 => 4096,
        };
        // ring signs RSA certificates but cannot generate their keys. Keep its
        // existing signing backend and generate only the private key in Rust.
        let key = RsaPrivateKey::new(&mut OsRng, bits).context("generating RSA private key")?;
        let der = key.to_pkcs8_der().context("encoding RSA private key")?;
        Ok(KeyPair::from_pkcs8_der_and_sign_algo(
            &PrivatePkcs8KeyDer::from(der.as_bytes()),
            &rcgen::PKCS_RSA_SHA256,
        )?)
    }
}

/// Generation settings shared by CA and leaf issuance. `algorithm` selects a
/// newly generated key; `key_pem`, when provided, supplies an existing PKCS#8 key.
/// Leaf validity is capped by the issuer's validity interval.
pub struct CertificateOptions<'a> {
    pub algorithm: KeyAlgorithm,
    pub validity_days: u32,
    pub key_pem: Option<&'a str>,
}

impl Default for CertificateOptions<'_> {
    fn default() -> Self {
        Self {
            algorithm: KeyAlgorithm::default(),
            validity_days: DEFAULT_LEAF_VALIDITY_DAYS,
            key_pem: None,
        }
    }
}

impl CertificateOptions<'_> {
    pub(crate) fn key_pair(&self) -> anyhow::Result<KeyPair> {
        match self.key_pem {
            Some(pem) => KeyPair::from_pem(pem)
                .context("reading existing private key (expected unencrypted PKCS#8 PEM)"),
            None => self.algorithm.generate(),
        }
    }

    pub(crate) fn prepare(
        &self,
        params: &mut CertificateParams,
        issuer_validity: Option<(OffsetDateTime, OffsetDateTime)>,
    ) -> anyhow::Result<()> {
        ensure!(
            self.validity_days > 0,
            "validity days must be greater than zero"
        );
        let now = OffsetDateTime::now_utc();
        params.not_before = now - Duration::minutes(5);
        params.not_after = now
            .checked_add(Duration::days(i64::from(self.validity_days)))
            .context("requested certificate validity is out of range")?;
        if let Some((not_before, not_after)) = issuer_validity {
            ensure!(now >= not_before, "CA certificate is not valid yet");
            ensure!(now < not_after, "CA certificate has expired");
            params.not_before = params.not_before.max(not_before);
            params.not_after = params.not_after.min(not_after);
        }
        // Reissuing with the same key still creates a new certificate serial.
        let mut serial = [0u8; 20];
        OsRng.fill_bytes(&mut serial);
        serial[0] = (serial[0] & 0x7f) | 1;
        params.serial_number = Some(SerialNumber::from_slice(&serial));
        Ok(())
    }
}

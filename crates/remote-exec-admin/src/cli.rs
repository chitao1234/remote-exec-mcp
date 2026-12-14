use std::path::PathBuf;

use clap::{Args, Parser, Subcommand, ValueEnum};

#[derive(Parser, Debug)]
#[command(name = "remote-exec-admin", version = env!("REMOTE_EXEC_BUILD_VERSION"))]
#[command(about = "Administrative tooling for remote-exec-mcp")]
pub struct Cli {
    #[command(subcommand)]
    pub command: Commands,
}

#[derive(Subcommand, Debug)]
pub enum Commands {
    Certs(CertsArgs),
}

#[derive(Args, Debug)]
pub struct CertsArgs {
    #[command(subcommand)]
    pub command: CertsCommand,
}

#[derive(Subcommand, Debug)]
pub enum CertsCommand {
    DevInit(DevInitArgs),
    InitCa(InitCaArgs),
    IssueBroker(IssueBrokerArgs),
    IssueDaemon(IssueDaemonArgs),
    /// Display certificate metadata and optionally verify its private key.
    Inspect(InspectArgs),
}

#[derive(Debug, Clone, Copy, ValueEnum)]
pub enum KeyAlgorithm {
    #[value(name = "ecdsa-p256")]
    EcdsaP256,
    #[value(name = "ecdsa-p384")]
    EcdsaP384,
    #[value(name = "rsa-2048")]
    Rsa2048,
    #[value(name = "rsa-3072")]
    Rsa3072,
    #[value(name = "rsa-4096")]
    Rsa4096,
}

impl From<KeyAlgorithm> for remote_exec_pki::KeyAlgorithm {
    fn from(value: KeyAlgorithm) -> Self {
        match value {
            KeyAlgorithm::EcdsaP256 => Self::EcdsaP256,
            KeyAlgorithm::EcdsaP384 => Self::EcdsaP384,
            KeyAlgorithm::Rsa2048 => Self::Rsa2048,
            KeyAlgorithm::Rsa3072 => Self::Rsa3072,
            KeyAlgorithm::Rsa4096 => Self::Rsa4096,
        }
    }
}

#[derive(Args, Debug, Clone)]
pub struct KeyArgs {
    /// Algorithm for a new private key [default: ecdsa-p256].
    #[arg(long, value_enum, conflicts_with = "key_pem")]
    pub key_algorithm: Option<KeyAlgorithm>,

    /// Reuse an unencrypted PEM private key instead of generating a new key.
    #[arg(long)]
    pub key_pem: Option<PathBuf>,
}

#[derive(Args, Debug, Clone)]
pub struct DevInitArgs {
    #[arg(long)]
    pub out_dir: PathBuf,

    #[arg(long = "target", required = true)]
    pub targets: Vec<String>,

    #[arg(long = "san", visible_alias = "daemon-san")]
    pub daemon_sans: Vec<String>,

    #[arg(long, default_value = "remote-exec-broker")]
    pub broker_common_name: String,

    /// Broker DNS or IP SAN; repeat for multiple names. Defaults to broker CN (DNS/IP).
    #[arg(long = "broker-san")]
    pub broker_sans: Vec<String>,

    /// Algorithm for all leaf keys and a newly generated CA [default: ecdsa-p256].
    #[arg(long, value_enum)]
    pub key_algorithm: Option<KeyAlgorithm>,

    /// Override the algorithm of a newly generated CA.
    #[arg(
        long,
        value_enum,
        conflicts_with_all = ["reuse_ca_from_dir", "reuse_ca_cert_pem", "reuse_ca_key_pem"]
    )]
    pub ca_key_algorithm: Option<KeyAlgorithm>,

    /// Validity of a newly generated CA in days [default: 3650].
    #[arg(
        long,
        value_parser = clap::value_parser!(u32).range(1..),
        conflicts_with_all = ["reuse_ca_from_dir", "reuse_ca_cert_pem", "reuse_ca_key_pem"]
    )]
    pub ca_validity_days: Option<u32>,

    /// Requested leaf validity, capped by the issuer's expiration.
    #[arg(long, default_value_t = remote_exec_pki::DEFAULT_LEAF_VALIDITY_DAYS, value_parser = clap::value_parser!(u32).range(1..))]
    pub validity_days: u32,

    #[arg(long)]
    pub broker_id: Option<String>,

    #[arg(long = "daemon-id")]
    pub daemon_ids: Vec<String>,

    #[arg(long, default_value_t = false)]
    pub force: bool,

    #[command(flatten)]
    pub reuse_ca: ReuseCaArgs,
}

#[derive(Args, Debug, Clone, Default)]
pub struct ReuseCaArgs {
    #[arg(
        long,
        requires = "reuse_ca_key_pem",
        conflicts_with = "reuse_ca_from_dir"
    )]
    pub reuse_ca_cert_pem: Option<PathBuf>,

    #[arg(
        long,
        requires = "reuse_ca_cert_pem",
        conflicts_with = "reuse_ca_from_dir"
    )]
    pub reuse_ca_key_pem: Option<PathBuf>,

    #[arg(
        long,
        conflicts_with_all = ["reuse_ca_cert_pem", "reuse_ca_key_pem"]
    )]
    pub reuse_ca_from_dir: Option<PathBuf>,
}

#[derive(Args, Debug, Clone)]
pub struct InitCaArgs {
    #[arg(long)]
    pub out_dir: PathBuf,

    #[arg(long, default_value = "remote-exec-ca")]
    pub ca_common_name: String,

    #[command(flatten)]
    pub key: KeyArgs,

    #[arg(long, default_value_t = remote_exec_pki::DEFAULT_CA_VALIDITY_DAYS, value_parser = clap::value_parser!(u32).range(1..))]
    pub validity_days: u32,

    #[arg(long, default_value_t = false)]
    pub force: bool,
}

#[derive(Args, Debug, Clone)]
pub struct IssueBrokerArgs {
    #[arg(long)]
    pub out_dir: PathBuf,

    #[arg(long)]
    pub ca_cert_pem: PathBuf,

    #[arg(long)]
    pub ca_key_pem: PathBuf,

    #[arg(long, default_value = "remote-exec-broker")]
    pub broker_common_name: String,

    #[arg(long)]
    pub broker_id: Option<String>,

    /// DNS or IP SAN; repeat for multiple names. Defaults to broker CN (DNS/IP).
    #[arg(long = "san")]
    pub sans: Vec<String>,

    /// Omit DNS/IP endpoint SANs; retain the broker UUID identity.
    #[arg(long, conflicts_with = "sans")]
    pub identity_only: bool,

    #[command(flatten)]
    pub key: KeyArgs,

    /// Requested validity, capped by the issuer's expiration.
    #[arg(long, default_value_t = remote_exec_pki::DEFAULT_LEAF_VALIDITY_DAYS, value_parser = clap::value_parser!(u32).range(1..))]
    pub validity_days: u32,

    #[arg(long, default_value_t = false)]
    pub force: bool,
}

#[derive(Args, Debug, Clone)]
pub struct IssueDaemonArgs {
    #[arg(long)]
    pub out_dir: PathBuf,

    #[arg(long)]
    pub ca_cert_pem: PathBuf,

    #[arg(long)]
    pub ca_key_pem: PathBuf,

    #[arg(long)]
    pub target: String,

    #[arg(long = "san")]
    pub sans: Vec<String>,

    /// Omit DNS/IP endpoint SANs; retain the daemon UUID identity.
    #[arg(long, conflicts_with = "sans")]
    pub identity_only: bool,

    #[arg(long)]
    pub daemon_id: Option<String>,

    #[command(flatten)]
    pub key: KeyArgs,

    /// Requested validity, capped by the issuer's expiration.
    #[arg(long, default_value_t = remote_exec_pki::DEFAULT_LEAF_VALIDITY_DAYS, value_parser = clap::value_parser!(u32).range(1..))]
    pub validity_days: u32,

    #[arg(long, default_value_t = false)]
    pub force: bool,
}

#[derive(Args, Debug)]
pub struct InspectArgs {
    #[arg(long)]
    pub cert_pem: PathBuf,

    /// Check that this unencrypted PEM private key matches the certificate.
    #[arg(long)]
    pub key_pem: Option<PathBuf>,

    #[arg(long)]
    pub json: bool,
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn algorithm_names_map_to_every_supported_pki_choice() {
        for name in [
            "ecdsa-p256",
            "ecdsa-p384",
            "rsa-2048",
            "rsa-3072",
            "rsa-4096",
        ] {
            let cli = Cli::try_parse_from([
                "remote-exec-admin",
                "certs",
                "init-ca",
                "--out-dir",
                "out",
                "--key-algorithm",
                name,
            ])
            .unwrap();
            let Commands::Certs(CertsArgs {
                command: CertsCommand::InitCa(args),
            }) = cli.command
            else {
                panic!("expected init-ca");
            };
            let algorithm: remote_exec_pki::KeyAlgorithm = args.key.key_algorithm.unwrap().into();
            assert!(matches!(
                (name, algorithm),
                ("ecdsa-p256", remote_exec_pki::KeyAlgorithm::EcdsaP256)
                    | ("ecdsa-p384", remote_exec_pki::KeyAlgorithm::EcdsaP384)
                    | ("rsa-2048", remote_exec_pki::KeyAlgorithm::Rsa2048)
                    | ("rsa-3072", remote_exec_pki::KeyAlgorithm::Rsa3072)
                    | ("rsa-4096", remote_exec_pki::KeyAlgorithm::Rsa4096)
            ));
        }
    }

    #[test]
    fn defaults_and_explicit_ca_options_remain_distinguishable() {
        let cli = Cli::try_parse_from([
            "remote-exec-admin",
            "certs",
            "dev-init",
            "--out-dir",
            "out",
            "--target",
            "a",
        ])
        .unwrap();
        let Commands::Certs(CertsArgs {
            command: CertsCommand::DevInit(args),
        }) = cli.command
        else {
            panic!("expected dev-init");
        };
        assert!(args.key_algorithm.is_none());
        assert!(args.ca_key_algorithm.is_none());
        assert!(args.ca_validity_days.is_none());
        assert_eq!(
            args.validity_days,
            remote_exec_pki::DEFAULT_LEAF_VALIDITY_DAYS
        );
    }
}

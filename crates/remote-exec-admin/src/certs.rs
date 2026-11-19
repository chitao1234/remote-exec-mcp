use std::{collections::BTreeMap, fs, net::IpAddr, path::Path};

use anyhow::{Context, ensure};
use remote_exec_pki::{CertificateOptions, KeyAlgorithm, PrivateKeyPem};

use crate::cli::{
    CertsArgs, CertsCommand, DevInitArgs, InitCaArgs, InspectArgs, IssueBrokerArgs,
    IssueDaemonArgs, KeyArgs,
};

pub fn run(args: CertsArgs) -> anyhow::Result<()> {
    match args.command {
        CertsCommand::DevInit(args) => run_dev_init(args),
        CertsCommand::InitCa(args) => run_init_ca(args),
        CertsCommand::IssueBroker(args) => run_issue_broker(args),
        CertsCommand::IssueDaemon(args) => run_issue_daemon(args),
        CertsCommand::Inspect(args) => run_inspect(args),
    }
}

fn run_dev_init(args: DevInitArgs) -> anyhow::Result<()> {
    let daemon_specs = build_daemon_specs(&args)?;
    let broker_sans = parse_sans(&args.broker_sans)?;
    let broker_id = principal_id(args.broker_id.as_deref(), "broker_id")?;
    let ca = resolve_dev_init_ca(&args)?;
    let options = CertificateOptions {
        algorithm: args
            .key_algorithm
            .map(Into::into)
            .unwrap_or(KeyAlgorithm::EcdsaP256),
        validity_days: args.validity_days,
        key_pem: None,
    };
    let spec = remote_exec_pki::DevInitSpec {
        broker_id: Some(broker_id),
        ca_common_name: "remote-exec-ca".to_string(),
        broker_common_name: args.broker_common_name,
        daemon_specs,
    };

    let bundle = remote_exec_pki::build_dev_init_bundle_from_ca_with_options(
        &spec,
        &ca,
        &broker_sans,
        &options,
    )?;
    let manifest =
        remote_exec_pki::write_dev_init_bundle(&spec, &bundle, &args.out_dir, args.force)?;

    println!("{}", crate::bootstrap::render_dev_init_output(&manifest));
    Ok(())
}

fn run_init_ca(args: InitCaArgs) -> anyhow::Result<()> {
    let key = read_private_key(args.key.key_pem.as_deref())?;
    let options = certificate_options(&args.key, args.validity_days, key.as_ref());
    let ca = remote_exec_pki::generate_ca_with_options(&args.ca_common_name, &options)?;
    let paths = remote_exec_pki::write_ca_pair(ca.pem_pair(), &args.out_dir, args.force)?;

    println!("Wrote CA cert: {}", paths.cert_pem.display());
    println!("Wrote CA key: {}", paths.key_pem.display());
    Ok(())
}

fn run_issue_broker(args: IssueBrokerArgs) -> anyhow::Result<()> {
    ensure!(
        args.key.key_pem.is_none() || args.broker_id.is_some(),
        "--key-pem requires an explicit --broker-id when issuing a broker certificate"
    );
    let broker_id = principal_id(args.broker_id.as_deref(), "broker_id")?;
    let sans = parse_sans(&args.sans)?;
    let key = read_private_key(args.key.key_pem.as_deref())?;
    let options = certificate_options(&args.key, args.validity_days, key.as_ref());
    let ca = load_ca_from_files(&args.ca_cert_pem, &args.ca_key_pem)?;
    let broker = ca.issue_broker_cert_with_options(
        &args.broker_common_name,
        Some(&broker_id),
        &sans,
        &options,
    )?;
    let paths = remote_exec_pki::write_broker_pair(&broker, &args.out_dir, args.force)?;

    println!("Wrote broker cert: {}", paths.cert_pem.display());
    println!("Wrote broker key: {}", paths.key_pem.display());
    println!("Broker id: {broker_id}");
    Ok(())
}

fn run_issue_daemon(args: IssueDaemonArgs) -> anyhow::Result<()> {
    ensure!(
        args.key.key_pem.is_none() || args.daemon_id.is_some(),
        "--key-pem requires an explicit --daemon-id when issuing a daemon certificate"
    );
    let daemon = build_single_daemon_spec(&args)?;
    let key = read_private_key(args.key.key_pem.as_deref())?;
    let options = certificate_options(&args.key, args.validity_days, key.as_ref());
    let ca = load_ca_from_files(&args.ca_cert_pem, &args.ca_key_pem)?;
    let pair = ca.issue_daemon_cert_with_options(&daemon, &options)?;
    let paths = remote_exec_pki::write_daemon_pair(&args.target, &pair, &args.out_dir, args.force)?;

    println!("Wrote daemon cert: {}", paths.cert_pem.display());
    println!("Wrote daemon key: {}", paths.key_pem.display());
    println!("Daemon id: {}", daemon.daemon_id.as_deref().unwrap_or("-"));
    Ok(())
}

fn certificate_options<'a>(
    key_args: &KeyArgs,
    validity_days: u32,
    key: Option<&'a PrivateKeyPem>,
) -> CertificateOptions<'a> {
    CertificateOptions {
        algorithm: key_args
            .key_algorithm
            .map(Into::into)
            .unwrap_or(KeyAlgorithm::EcdsaP256),
        validity_days,
        key_pem: key.map(PrivateKeyPem::as_str),
    }
}

fn read_private_key(path: Option<&Path>) -> anyhow::Result<Option<PrivateKeyPem>> {
    path.map(|path| {
        fs::read_to_string(path)
            .map(PrivateKeyPem::new)
            .with_context(|| format!("reading private key {}", path.display()))
    })
    .transpose()
}

fn run_inspect(args: InspectArgs) -> anyhow::Result<()> {
    let cert = fs::read_to_string(&args.cert_pem)
        .with_context(|| format!("reading {}", args.cert_pem.display()))?;
    let key = read_private_key(args.key_pem.as_deref())?;
    let info =
        remote_exec_pki::inspect_certificate(&cert, key.as_ref().map(PrivateKeyPem::as_str))?;
    if args.json {
        println!("{}", serde_json::to_string_pretty(&info)?);
    } else {
        println!("Subject: {}", info.subject);
        println!("Issuer: {}", info.issuer);
        println!("Serial number: {}", info.serial_number);
        println!("Not before: {}", info.not_before);
        println!("Not after: {}", info.not_after);
        println!("Currently valid: {}", info.currently_valid);
        println!("CA: {}", info.is_ca);
        println!("Public key: {}", info.public_key);
        println!(
            "Certificate signature algorithm: {}",
            info.signature_algorithm
        );
        println!(
            "Subject alternative names: {}",
            info.subject_alt_names.join(", ")
        );
        println!("SHA-256 fingerprint: {}", info.sha256_fingerprint);
        if let Some(matches) = info.private_key_matches {
            println!("Private key matches: {matches}");
        }
    }
    Ok(())
}

fn parse_sans(values: &[String]) -> anyhow::Result<Vec<remote_exec_pki::SubjectAltName>> {
    values
        .iter()
        .map(|san| parse_subject_alt_name(san))
        .collect()
}

fn build_daemon_specs(args: &DevInitArgs) -> anyhow::Result<Vec<remote_exec_pki::DaemonCertSpec>> {
    let mut sans_by_target = BTreeMap::<String, Vec<remote_exec_pki::SubjectAltName>>::new();
    let mut ids_by_target = BTreeMap::<String, String>::new();

    for entry in &args.daemon_ids {
        let (target, value) = entry
            .split_once('=')
            .with_context(|| format!("invalid --daemon-id `{entry}`; expected target=<uuid>"))?;
        ensure!(
            args.targets.iter().any(|known| known == target),
            "unknown target `{target}` in --daemon-id"
        );
        ensure!(
            ids_by_target
                .insert(target.to_string(), value.to_string())
                .is_none(),
            "duplicate --daemon-id for target `{target}`"
        );
    }

    for entry in &args.daemon_sans {
        let (target, value) = entry.split_once('=').with_context(|| {
            format!("invalid --san `{entry}`; expected target=dns:... or target=ip:...")
        })?;
        ensure!(
            args.targets.iter().any(|known| known == target),
            "unknown target `{target}` in --san"
        );
        sans_by_target
            .entry(target.to_string())
            .or_default()
            .push(parse_subject_alt_name(value)?);
    }

    let mut daemon_specs = Vec::new();
    for target in &args.targets {
        let sans = sans_by_target.remove(target).unwrap_or_default();
        let daemon_id = principal_id(ids_by_target.remove(target).as_deref(), "daemon_id")?;
        let mut spec = if sans.is_empty() {
            remote_exec_pki::DaemonCertSpec::localhost(target)
        } else {
            remote_exec_pki::DaemonCertSpec {
                daemon_id: None,
                target: target.clone(),
                sans,
            }
        };
        spec.daemon_id = Some(daemon_id);
        daemon_specs.push(spec);
    }

    Ok(daemon_specs)
}

fn principal_id(value: Option<&str>, field: &str) -> anyhow::Result<String> {
    match value {
        Some(value) => {
            uuid::Uuid::parse_str(value).map_err(|_| anyhow::anyhow!("{field} must be a UUID"))?;
            remote_exec_pki::validate_principal_id(value)
                .with_context(|| format!("invalid {field}"))?;
            Ok(value.to_string())
        }
        None => Ok(uuid::Uuid::new_v4().to_string()),
    }
}

fn parse_subject_alt_name(value: &str) -> anyhow::Result<remote_exec_pki::SubjectAltName> {
    if let Some(host) = value.strip_prefix("dns:") {
        ensure!(!host.trim().is_empty(), "DNS SAN values cannot be empty");
        return Ok(remote_exec_pki::SubjectAltName::Dns(host.to_string()));
    }

    if let Some(ip) = value.strip_prefix("ip:") {
        let ip: IpAddr = ip
            .parse()
            .with_context(|| format!("invalid IP SAN `{ip}`"))?;
        return Ok(remote_exec_pki::SubjectAltName::Ip(ip));
    }

    anyhow::bail!("unsupported SAN `{value}`; expected dns:<hostname> or ip:<address>")
}

fn load_ca_from_files(
    cert_path: &Path,
    key_path: &Path,
) -> anyhow::Result<remote_exec_pki::CertificateAuthority> {
    let cert_pem = fs::read_to_string(cert_path)
        .with_context(|| format!("reading {}", cert_path.display()))?;
    let key_pem = read_private_key(Some(key_path))?.context("CA private key is required")?;
    remote_exec_pki::load_ca_from_pem(&cert_pem, key_pem.as_str()).with_context(|| {
        format!(
            "loading CA from {} and {}",
            cert_path.display(),
            key_path.display()
        )
    })
}

fn build_single_daemon_spec(
    args: &IssueDaemonArgs,
) -> anyhow::Result<remote_exec_pki::DaemonCertSpec> {
    let sans = if args.sans.is_empty() {
        remote_exec_pki::DaemonCertSpec::localhost(&args.target).sans
    } else {
        args.sans
            .iter()
            .map(|san| parse_subject_alt_name(san))
            .collect::<anyhow::Result<Vec<_>>>()?
    };

    let daemon = remote_exec_pki::DaemonCertSpec {
        daemon_id: Some(principal_id(args.daemon_id.as_deref(), "daemon_id")?),
        target: args.target.clone(),
        sans,
    };
    daemon.validate()?;
    Ok(daemon)
}

fn resolve_dev_init_ca(
    args: &DevInitArgs,
) -> anyhow::Result<remote_exec_pki::CertificateAuthority> {
    let reusing = args.reuse_ca.reuse_ca_from_dir.is_some()
        || args.reuse_ca.reuse_ca_cert_pem.is_some()
        || args.reuse_ca.reuse_ca_key_pem.is_some();
    ensure!(
        !reusing || (args.ca_key_algorithm.is_none() && args.ca_validity_days.is_none()),
        "--ca-key-algorithm and --ca-validity-days cannot be used when reusing an existing CA"
    );
    if args.reuse_ca.reuse_ca_from_dir.is_some()
        && (args.reuse_ca.reuse_ca_cert_pem.is_some() || args.reuse_ca.reuse_ca_key_pem.is_some())
    {
        anyhow::bail!(
            "cannot combine --reuse-ca-from-dir with --reuse-ca-cert-pem/--reuse-ca-key-pem"
        );
    }

    if let Some(dir) = args.reuse_ca.reuse_ca_from_dir.as_ref() {
        return load_ca_from_files(
            &dir.join(remote_exec_pki::CA_CERT_FILENAME),
            &dir.join(remote_exec_pki::CA_KEY_FILENAME),
        );
    }

    match (
        args.reuse_ca.reuse_ca_cert_pem.as_ref(),
        args.reuse_ca.reuse_ca_key_pem.as_ref(),
    ) {
        (None, None) => remote_exec_pki::generate_ca_with_options(
            "remote-exec-ca",
            &CertificateOptions {
                algorithm: args
                    .ca_key_algorithm
                    .or(args.key_algorithm)
                    .map(Into::into)
                    .unwrap_or(KeyAlgorithm::EcdsaP256),
                validity_days: args
                    .ca_validity_days
                    .unwrap_or(remote_exec_pki::DEFAULT_CA_VALIDITY_DAYS),
                key_pem: None,
            },
        ),
        (Some(cert), Some(key)) => load_ca_from_files(cert, key),
        (Some(_), None) => anyhow::bail!("--reuse-ca-cert-pem requires --reuse-ca-key-pem"),
        (None, Some(_)) => anyhow::bail!("--reuse-ca-key-pem requires --reuse-ca-cert-pem"),
    }
}

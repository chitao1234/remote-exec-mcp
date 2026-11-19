use std::fmt::{self, Write};

use remote_exec_pki::{DevInitManifest, SubjectAltName};

fn toml_string(value: impl fmt::Display) -> String {
    toml::Value::String(value.to_string()).to_string()
}

pub(crate) fn render_dev_init_output(manifest: &DevInitManifest) -> String {
    let mut output = String::new();
    let broker_server_name = manifest
        .broker_sans
        .iter()
        .find_map(|san| match san {
            SubjectAltName::Dns(name) if !name.contains('*') => Some(name.clone()),
            _ => None,
        })
        .or_else(|| {
            manifest.broker_sans.iter().find_map(|san| match san {
                SubjectAltName::Ip(ip) => Some(ip.to_string()),
                SubjectAltName::Dns(_) => None,
            })
        })
        .or_else(|| {
            manifest
                .broker_sans
                .is_empty()
                .then(|| manifest.broker_common_name.clone())
        });
    let broker_server_name_comment = if broker_server_name.is_none() {
        "# Replace this placeholder with a concrete broker hostname matching its wildcard SAN.\n"
    } else {
        ""
    };
    let broker_server_name =
        broker_server_name.unwrap_or_else(|| "<broker-hostname-matching-SAN>".to_string());

    writeln!(output, "Generated files:").unwrap();
    writeln!(output, "- CA cert: {}", manifest.ca.cert_pem.display()).unwrap();
    writeln!(output, "- CA key: {}", manifest.ca.key_pem.display()).unwrap();
    writeln!(
        output,
        "- Broker cert: {} (direct client and reverse listener)",
        manifest.broker.cert_pem.display()
    )
    .unwrap();

    writeln!(
        output,
        "- Broker SANs: {}",
        format_sans(&manifest.broker_sans)
    )
    .unwrap();
    writeln!(
        output,
        "- Broker key: {} (direct client and reverse listener)",
        manifest.broker.key_pem.display()
    )
    .unwrap();

    for (target, daemon) in &manifest.daemons {
        writeln!(
            output,
            "- Daemon `{target}` cert: {} (direct listener and reverse client)",
            daemon.cert_pem().display()
        )
        .unwrap();
        writeln!(
            output,
            "- Daemon `{target}` key: {} (direct listener and reverse client)",
            daemon.key_pem().display()
        )
        .unwrap();
        writeln!(
            output,
            "- Daemon `{target}` SANs: {}",
            format_sans(&daemon.sans)
        )
        .unwrap();
    }

    writeln!(output, "\nBroker config snippets:").unwrap();
    writeln!(output, "broker_id = {}", toml_string(&manifest.broker_id)).unwrap();
    for target in manifest.daemons.keys() {
        write!(
            output,
            r#"[targets.{target}]
# Set this to the daemon HTTPS endpoint.
# base_url = {base_url}
ca_pem = {ca_pem}
client_cert_pem = {broker_cert}
client_key_pem = {broker_key}
expected_daemon_id = {expected_daemon_id}

# Reverse target replacement:
#   base_url = "reverse://"

"#,
            target = target,
            base_url = toml_string(format_args!("https://{target}.example.com:9443")),
            ca_pem = toml_string(manifest.ca.cert_pem.display()),
            broker_cert = toml_string(manifest.broker.cert_pem.display()),
            broker_key = toml_string(manifest.broker.key_pem.display()),
            expected_daemon_id = toml_string(
                manifest
                    .daemons
                    .get(target)
                    .map(|daemon| daemon.daemon_id.as_str())
                    .unwrap_or(target),
            ),
        )
        .unwrap();
    }

    writeln!(output, "# Reverse broker config snippet:").unwrap();
    write!(
        output,
        r#"[reverse]
listen = "0.0.0.0:9555"
transport = "tls"

[reverse.tls]
cert_pem = {broker_cert}
key_pem = {broker_key}
ca_pem = {ca_pem}

"#,
        broker_cert = toml_string(manifest.broker.cert_pem.display()),
        broker_key = toml_string(manifest.broker.key_pem.display()),
        ca_pem = toml_string(manifest.ca.cert_pem.display()),
    )
    .unwrap();

    writeln!(output, "Daemon config snippets:").unwrap();
    for (target, daemon) in &manifest.daemons {
        write!(
            output,
            r#"target = {target}
daemon_id = {daemon_id}
allowed_brokers = [{broker_id}]
# Set this to the daemon bind address.
# listen = {listen}
default_workdir = {default_workdir}

[tls]
cert_pem = {daemon_cert}
key_pem = {daemon_key}
ca_pem = {ca_pem}
# Optional exact broker leaf certificate pin.
# pinned_client_cert_pem = {broker_cert}

# Reverse daemon config snippet for `{target}` using the same daemon cert/key:
# connection_mode = "reverse"
# expected_broker_id = {broker_id}
# [reverse]
# broker_addr = "broker.example.com:9555"
# transport = "tls"
# reconnect_min_ms = 250
# reconnect_max_ms = 10000
# registration_timeout_ms = 5000
#
# [reverse.tls]
# cert_pem = {daemon_cert}
# key_pem = {daemon_key}
# ca_pem = {ca_pem}
{broker_server_name_comment}# server_name = {broker_server_name}

"#,
            target = toml_string(target),
            daemon_id = toml_string(&daemon.daemon_id),
            broker_id = toml_string(&manifest.broker_id),
            listen = toml_string("0.0.0.0:9443"),
            default_workdir = toml_string("/srv/work"),
            daemon_cert = toml_string(daemon.cert_pem().display()),
            daemon_key = toml_string(daemon.key_pem().display()),
            ca_pem = toml_string(manifest.ca.cert_pem.display()),
            broker_cert = toml_string(manifest.broker.cert_pem.display()),
            broker_server_name = toml_string(&broker_server_name),
        )
        .unwrap();
    }

    output
}

fn format_sans(sans: &[SubjectAltName]) -> String {
    sans.iter()
        .map(|san| match san {
            SubjectAltName::Dns(name) => format!("dns:{name}"),
            SubjectAltName::Ip(ip) => format!("ip:{ip}"),
        })
        .collect::<Vec<_>>()
        .join(", ")
}

#[cfg(test)]
mod tests {
    use std::collections::BTreeMap;
    use std::path::PathBuf;

    use remote_exec_pki::{DaemonManifestEntry, DevInitManifest, KeyPairPaths, SubjectAltName};

    use super::render_dev_init_output;

    fn sample_manifest() -> DevInitManifest {
        let mut daemons = BTreeMap::new();
        daemons.insert(
            "builder-a".to_string(),
            DaemonManifestEntry {
                paths: KeyPairPaths {
                    cert_pem: PathBuf::from(r"C:\remote-exec\fixtures\builder-a.pem"),
                    key_pem: PathBuf::from(r"C:\remote-exec\fixtures\builder-a-key.pem"),
                },
                daemon_id: "daemon-a".to_string(),
                sans: vec![SubjectAltName::Dns("builder-a".to_string())],
            },
        );

        let reverse_daemons = daemons
            .iter()
            .map(|(target, daemon)| (target.clone(), daemon.paths.clone()))
            .collect();

        DevInitManifest {
            created_unix_seconds: 0,
            out_dir: PathBuf::from(r"C:\remote-exec\fixtures"),
            ca: KeyPairPaths {
                cert_pem: PathBuf::from(r"C:\remote-exec\fixtures\ca.pem"),
                key_pem: PathBuf::from(r"C:\remote-exec\fixtures\ca-key.pem"),
            },
            broker: KeyPairPaths {
                cert_pem: PathBuf::from(r"C:\remote-exec\fixtures\broker.pem"),
                key_pem: PathBuf::from(r"C:\remote-exec\fixtures\broker-key.pem"),
            },
            broker_common_name: "remote-exec-broker".to_string(),
            broker_sans: vec![SubjectAltName::Dns("remote-exec-broker".to_string())],
            broker_id: "broker-a".to_string(),
            daemons,
            reverse_broker: KeyPairPaths {
                cert_pem: PathBuf::from(r"C:\remote-exec\fixtures\broker.pem"),
                key_pem: PathBuf::from(r"C:\remote-exec\fixtures\broker-key.pem"),
            },
            reverse_daemons,
        }
    }

    #[test]
    fn broker_snippet_escapes_windows_paths_for_toml() {
        let snippets = render_dev_init_output(&sample_manifest());
        let broker_section = snippets
            .split("Broker config snippets:\n")
            .nth(1)
            .and_then(|rest| rest.split("Daemon config snippets:\n").next())
            .expect("broker snippet section");

        let uncommented = uncomment_placeholder_lines(broker_section);
        let parsed = uncommented
            .parse::<toml::Table>()
            .expect("broker snippet should parse as TOML");

        assert_eq!(
            parsed["targets"]["builder-a"]["base_url"].as_str(),
            Some("https://builder-a.example.com:9443")
        );
        assert_eq!(
            parsed["targets"]["builder-a"]["ca_pem"].as_str(),
            Some(r"C:\remote-exec\fixtures\ca.pem")
        );
        assert_eq!(
            parsed["targets"]["builder-a"]["client_cert_pem"].as_str(),
            Some(r"C:\remote-exec\fixtures\broker.pem")
        );
        assert_eq!(
            parsed["targets"]["builder-a"]["client_key_pem"].as_str(),
            Some(r"C:\remote-exec\fixtures\broker-key.pem")
        );
    }

    #[test]
    fn daemon_snippet_escapes_windows_paths_for_toml() {
        let snippets = render_dev_init_output(&sample_manifest());
        let daemon_section = snippets
            .split("Daemon config snippets:\n")
            .nth(1)
            .expect("daemon snippet section");

        let uncommented = uncomment_placeholder_lines(daemon_section);
        let parsed = uncommented
            .parse::<toml::Table>()
            .expect("daemon snippet should parse as TOML");

        assert_eq!(parsed["listen"].as_str(), Some("0.0.0.0:9443"));
        assert_eq!(
            parsed["tls"]["cert_pem"].as_str(),
            Some(r"C:\remote-exec\fixtures\builder-a.pem")
        );
        assert_eq!(
            parsed["tls"]["key_pem"].as_str(),
            Some(r"C:\remote-exec\fixtures\builder-a-key.pem")
        );
        assert_eq!(
            parsed["tls"]["ca_pem"].as_str(),
            Some(r"C:\remote-exec\fixtures\ca.pem")
        );
    }

    #[test]
    fn endpoint_and_bind_placeholders_are_commented() {
        let snippets = render_dev_init_output(&sample_manifest());
        assert!(snippets.contains("# base_url = \"https://builder-a.example.com:9443\""));
        assert!(snippets.contains("# listen = \"0.0.0.0:9443\""));
        assert!(!snippets.contains("\nbase_url = \"https://builder-a.example.com:9443\""));
        assert!(!snippets.contains("\nlisten = \"0.0.0.0:9443\""));
        assert!(!snippets.contains("min_idle_connections"));
        assert!(!snippets.contains("max_connections"));
        let reverse = snippets
            .split("# connection_mode = \"reverse\"")
            .nth(1)
            .unwrap();
        let (root_options, _) = reverse.split_once("# [reverse]").unwrap();
        assert!(root_options.contains("# expected_broker_id = \"broker-a\""));
    }

    #[test]
    fn reverse_server_name_uses_certificate_sans_and_old_manifest_fallback() {
        let mut manifest = sample_manifest();
        manifest.broker_sans = vec![
            SubjectAltName::Ip("192.0.2.7".parse().unwrap()),
            SubjectAltName::Dns("*.example.net".to_string()),
            SubjectAltName::Dns("broker.example.net".to_string()),
        ];
        let output = render_dev_init_output(&manifest);
        assert!(output.contains("# server_name = \"broker.example.net\""));
        manifest.broker_sans.truncate(2);
        let output = render_dev_init_output(&manifest);
        assert!(output.contains("# server_name = \"192.0.2.7\""));
        manifest.broker_sans.remove(0);
        let output = render_dev_init_output(&manifest);
        assert!(output.contains("# server_name = \"<broker-hostname-matching-SAN>\""));
        assert!(output.contains("concrete broker hostname matching its wildcard SAN"));
        assert!(!output.contains("# server_name = \"*.example.net\""));
        assert!(!output.contains("# server_name = \"remote-exec-broker\""));
        manifest.broker_sans.clear();
        let output = render_dev_init_output(&manifest);
        assert!(output.contains("# server_name = \"remote-exec-broker\""));
    }

    fn uncomment_placeholder_lines(input: &str) -> String {
        input
            .lines()
            .map(|line| {
                if let Some(rest) = line.strip_prefix("# base_url = ") {
                    format!("base_url = {rest}")
                } else if let Some(rest) = line.strip_prefix("# listen = ") {
                    format!("listen = {rest}")
                } else {
                    line.to_string()
                }
            })
            .collect::<Vec<_>>()
            .join("\n")
    }
}

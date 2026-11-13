use std::{
    collections::BTreeMap,
    path::{Path, PathBuf},
    time::UNIX_EPOCH,
};

use anyhow::Context;
use serde::{Deserialize, Serialize};

use crate::spec::{DevInitSpec, SubjectAltName};

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct KeyPairPaths {
    pub cert_pem: PathBuf,
    pub key_pem: PathBuf,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct DaemonManifestEntry {
    #[serde(flatten)]
    pub paths: KeyPairPaths,
    pub daemon_id: String,
    pub sans: Vec<SubjectAltName>,
}

impl DaemonManifestEntry {
    pub fn cert_pem(&self) -> &Path {
        self.paths.cert_pem.as_path()
    }

    pub fn key_pem(&self) -> &Path {
        self.paths.key_pem.as_path()
    }
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct DevInitManifest {
    pub created_unix_seconds: u64,
    pub out_dir: PathBuf,
    pub ca: KeyPairPaths,
    pub broker: KeyPairPaths,
    pub broker_common_name: String,
    pub broker_id: String,
    pub daemons: BTreeMap<String, DaemonManifestEntry>,
    pub reverse_broker: KeyPairPaths,
    pub reverse_daemons: BTreeMap<String, KeyPairPaths>,
}

pub fn build_manifest(
    spec: &DevInitSpec,
    out_dir: PathBuf,
    ca: KeyPairPaths,
    broker: KeyPairPaths,
    daemons: BTreeMap<String, KeyPairPaths>,
    reverse_broker: KeyPairPaths,
    reverse_daemons: BTreeMap<String, KeyPairPaths>,
) -> anyhow::Result<DevInitManifest> {
    let daemon_entries = spec
        .daemon_specs
        .iter()
        .map(|daemon| {
            let paths = daemons
                .get(&daemon.target)
                .with_context(|| format!("missing daemon artifacts for `{}`", daemon.target))?;
            Ok((
                daemon.target.clone(),
                DaemonManifestEntry {
                    paths: paths.clone(),
                    daemon_id: daemon
                        .daemon_id
                        .clone()
                        .unwrap_or_else(|| daemon.target.clone()),
                    sans: daemon.sans.clone(),
                },
            ))
        })
        .collect::<anyhow::Result<BTreeMap<_, _>>>()?;

    let created_unix_seconds = std::time::SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .context("system clock is before the Unix epoch")?
        .as_secs();

    Ok(DevInitManifest {
        created_unix_seconds,
        out_dir,
        ca,
        broker,
        broker_common_name: spec.broker_common_name.clone(),
        broker_id: spec
            .broker_id
            .clone()
            .unwrap_or_else(|| spec.broker_common_name.clone()),
        daemons: daemon_entries,
        reverse_broker,
        reverse_daemons,
    })
}

#[cfg(test)]
mod tests {
    use super::{DaemonManifestEntry, KeyPairPaths};
    use crate::spec::SubjectAltName;
    use std::path::PathBuf;

    #[test]
    fn daemon_manifest_entry_serializes_flat_cert_and_key_fields() {
        let entry = DaemonManifestEntry {
            paths: KeyPairPaths {
                cert_pem: PathBuf::from(r"C:\remote-exec\fixtures\builder-a.pem"),
                key_pem: PathBuf::from(r"C:\remote-exec\fixtures\builder-a-key.pem"),
            },
            daemon_id: "daemon-a".to_string(),
            sans: vec![SubjectAltName::Dns("builder-a".to_string())],
        };
        let value = serde_json::to_value(entry).expect("daemon manifest entry should serialize");

        assert_eq!(
            value.get("cert_pem").and_then(|field| field.as_str()),
            Some(r"C:\remote-exec\fixtures\builder-a.pem")
        );
        assert_eq!(
            value.get("key_pem").and_then(|field| field.as_str()),
            Some(r"C:\remote-exec\fixtures\builder-a-key.pem")
        );
        assert!(value.get("paths").is_none());
    }
}

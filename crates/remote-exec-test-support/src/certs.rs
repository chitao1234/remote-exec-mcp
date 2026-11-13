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
    let out_dir = dir.join("certs");
    let bundle = remote_exec_pki::build_dev_init_bundle(spec).unwrap();
    let manifest = remote_exec_pki::write_dev_init_bundle(spec, &bundle, &out_dir, true).unwrap();
    let daemon = manifest.daemons.get(&spec.daemon_specs[0].target).unwrap();

    TestCerts {
        ca_cert: manifest.ca.cert_pem.clone(),
        client_cert: manifest.broker.cert_pem.clone(),
        client_key: manifest.broker.key_pem.clone(),
        daemon_cert: daemon.cert_pem().to_path_buf(),
        daemon_key: daemon.key_pem().to_path_buf(),
    }
}

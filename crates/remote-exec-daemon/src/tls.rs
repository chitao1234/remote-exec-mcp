use crate::config::{DaemonConfig, DaemonTransport};

#[allow(
    dead_code,
    reason = "Referenced when TLS feature-gated paths reject configuration"
)]
pub(crate) const FEATURE_REQUIRED_MESSAGE: &str =
    "transport = \"tls\" requires the remote-exec-daemon `tls` Cargo feature";

#[cfg(feature = "tls")]
#[path = "tls_enabled.rs"]
mod tls_impl;

#[cfg(not(feature = "tls"))]
#[path = "tls_disabled.rs"]
mod tls_impl;

pub(crate) use tls_impl::{install_crypto_provider, serve_tls_with_shutdown_on_listener};
#[cfg(feature = "tls")]
pub(crate) use tls_impl::{load_certs, load_key, load_roots, verify_local_daemon_identity};

/// A fresh TLS node can adopt its provisioned certificate's stable identity.
/// A missing file leaves UUID generation available for later provisioning.
pub(crate) fn initial_daemon_id(config: &DaemonConfig) -> anyhow::Result<Option<String>> {
    #[cfg(feature = "tls")]
    {
        use crate::config::DaemonConnectionMode;
        use anyhow::Context;
        let certificate = match config.connection_mode {
            DaemonConnectionMode::Listen if config.transport == DaemonTransport::Tls => {
                config.tls.as_ref().map(|tls| &tls.cert_pem)
            }
            DaemonConnectionMode::Reverse => config
                .reverse
                .as_ref()
                .filter(|reverse| reverse.transport == DaemonTransport::Tls)
                .and_then(|reverse| reverse.tls.as_ref().map(|tls| &tls.cert_pem)),
            _ => None,
        };
        let Some(certificate) = certificate else {
            return Ok(None);
        };
        let pem = match std::fs::read(certificate) {
            Ok(pem) => pem,
            Err(error) if error.kind() == std::io::ErrorKind::NotFound => return Ok(None),
            Err(error) => {
                return Err(error).with_context(|| {
                    format!("reading local daemon certificate {}", certificate.display())
                });
            }
        };
        let certificates = load_certs(&pem)?;
        let certificate = certificates
            .first()
            .context("daemon certificate chain is empty")?;
        remote_exec_pki::required_principal_id(
            certificate.as_ref(),
            remote_exec_pki::Principal::Daemon(String::new()),
            "local daemon",
        )
        .map(Some)
    }
    #[cfg(not(feature = "tls"))]
    {
        let _ = config;
        Ok(None)
    }
}

pub(crate) fn validate_config(config: &DaemonConfig) -> anyhow::Result<()> {
    if matches!(config.transport, DaemonTransport::Http)
        && config
            .tls
            .as_ref()
            .is_some_and(|tls| tls.pinned_client_cert_pem.is_some())
    {
        anyhow::bail!("pinned_client_cert_pem requires transport = \"tls\"");
    }

    if config.connection_mode == crate::config::DaemonConnectionMode::Listen
        && config.transport == DaemonTransport::Http
        && config.tls.is_some()
    {
        anyhow::bail!("tls config requires transport = \"tls\" for a listening daemon");
    }

    tls_impl::validate_config(config)
}

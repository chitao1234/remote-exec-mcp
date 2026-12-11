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
pub(crate) use tls_impl::{load_certs, load_key, load_roots};

pub(crate) fn validate_config(config: &DaemonConfig) -> anyhow::Result<()> {
    if matches!(config.transport, DaemonTransport::Http)
        && config
            .tls
            .as_ref()
            .is_some_and(|tls| tls.pinned_client_cert_pem.is_some())
    {
        anyhow::bail!("pinned_client_cert_pem requires transport = \"tls\"");
    }

    tls_impl::validate_config(config)
}

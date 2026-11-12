use std::future::Future;
use std::sync::Arc;

use crate::config::{DaemonConfig, DaemonConnectionMode, DaemonTransport};

pub(crate) fn install_crypto_provider() -> anyhow::Result<()> {
    Ok(())
}

pub(crate) fn validate_config(config: &DaemonConfig) -> anyhow::Result<()> {
    if (matches!(config.connection_mode, DaemonConnectionMode::Listen)
        && matches!(config.transport, DaemonTransport::Tls))
        || config
            .reverse
            .as_ref()
            .is_some_and(|reverse| matches!(reverse.transport, DaemonTransport::Tls))
    {
        anyhow::bail!(super::FEATURE_REQUIRED_MESSAGE);
    }

    Ok(())
}

pub(crate) async fn serve_tls_with_shutdown_on_listener<F>(
    _: Arc<DaemonConfig>,
    _: tokio::net::TcpListener,
    _: F,
    _: crate::mux_serve::MuxAcceptHandler,
) -> anyhow::Result<()>
where
    F: Future<Output = ()> + Send,
{
    anyhow::bail!(super::FEATURE_REQUIRED_MESSAGE);
}

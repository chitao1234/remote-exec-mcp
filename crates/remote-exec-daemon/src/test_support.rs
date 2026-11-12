use std::future::Future;

use tokio::net::TcpListener;

use crate::config::{DaemonConfig, ValidatedDaemonConfig};

pub async fn run_until_on_listener<F>(
    config: DaemonConfig,
    listener: TcpListener,
    shutdown: F,
) -> anyhow::Result<()>
where
    F: Future<Output = ()> + Send,
{
    crate::run_until_on_listener(config.into_validated()?, listener, shutdown).await
}

pub fn validated_config(config: DaemonConfig) -> anyhow::Result<ValidatedDaemonConfig> {
    config.into_validated()
}

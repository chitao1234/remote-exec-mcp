use std::future::Future;

use tokio::net::TcpListener;

use crate::config::DaemonConfig;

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

use std::future::Future;
use std::sync::Arc;

use anyhow::Result;
use tokio_util::sync::CancellationToken;

use crate::config::DaemonConfig;

pub(crate) async fn serve_with_shutdown_on_listener<F>(
    state: crate::AppState,
    daemon_config: Arc<DaemonConfig>,
    listener: tokio::net::TcpListener,
    shutdown: F,
) -> Result<()>
where
    F: Future<Output = ()> + Send,
{
    let state = Arc::new(state);
    let mux_registry = Arc::new(
        crate::mux::MuxRegistry::new(
            daemon_config.ownership_limits(),
            daemon_config.allowed_brokers.clone(),
            None,
        )
        .with_connection_policy(
            daemon_config.liveness,
            std::time::Duration::from_secs(daemon_config.broker_disconnect_ttl_seconds),
        ),
    );
    let mux_shutdown = CancellationToken::new();
    let mux_handler = crate::mux::accept_handler(
        state.clone(),
        mux_registry,
        mux_shutdown.clone(),
        daemon_config.daemon_id.clone(),
        daemon_config.request_timeout(),
    );
    let shutdown = {
        let mux_shutdown = mux_shutdown.clone();
        async move {
            shutdown.await;
            mux_shutdown.cancel();
        }
    };
    let result = crate::server_transport::serve_with_shutdown_on_listener(
        daemon_config,
        listener,
        shutdown,
        mux_handler,
    )
    .await;
    state.cancel_shutdown();
    state.join_background_tasks().await;
    result
}

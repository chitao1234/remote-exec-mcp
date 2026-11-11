use std::future::Future;
use std::sync::Arc;

use anyhow::Result;
use axum::Json;
use axum::extract::State;
use remote_exec_proto::rpc::{HealthCheckResponse, HealthStatus, TargetInfoResponse};
use tokio_util::sync::CancellationToken;

use crate::AppState;
use crate::config::DaemonConfig;

pub(crate) async fn serve_with_shutdown_on_listener<F>(
    state: AppState,
    daemon_config: Arc<DaemonConfig>,
    listener: tokio::net::TcpListener,
    shutdown: F,
) -> Result<()>
where
    F: Future<Output = ()> + Send,
{
    let state = Arc::new(state);
    let app = crate::http::routes::router(state.clone(), daemon_config.clone());
    let mux_registry = Arc::new(crate::mux::MuxRegistry::default());
    let mux_shutdown = CancellationToken::new();
    let mux_handler = Some(crate::mux::accept_handler(
        state.clone(),
        mux_registry,
        mux_shutdown.clone(),
        daemon_config.daemon_id.clone(),
    ));
    let shutdown = {
        let mux_shutdown = mux_shutdown.clone();
        async move {
            shutdown.await;
            mux_shutdown.cancel();
        }
    };
    let result = crate::server_transport::serve_with_shutdown_on_listener(
        app,
        daemon_config,
        listener,
        shutdown,
        mux_handler,
    )
    .await;
    state.join_background_tasks().await;
    result
}

pub(crate) async fn health(State(state): State<Arc<AppState>>) -> Json<HealthCheckResponse> {
    Json(HealthCheckResponse {
        status: HealthStatus::Ok,
        daemon_version: env!("REMOTE_EXEC_BUILD_VERSION").to_string(),
        daemon_instance_id: state.daemon_instance_id().to_string(),
    })
}

pub(crate) async fn target_info(State(state): State<Arc<AppState>>) -> Json<TargetInfoResponse> {
    Json(crate::target_info_response(&state))
}

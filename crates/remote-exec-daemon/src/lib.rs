pub mod config;
pub mod exec;
mod identity;
pub mod logging;
pub(crate) mod mux;
pub(crate) mod mux_serve;
mod ownership;
mod reverse;
pub mod server;
pub(crate) mod server_transport;
#[cfg(feature = "test-support")]
pub mod test_support;
pub mod tls;

use std::future::Future;
use std::future::pending;
use std::sync::Arc;

use anyhow::Result;
use config::{DaemonConfig, DaemonConnectionMode, ValidatedDaemonConfig};
use remote_exec_proto::rpc::TargetInfoResponse;

pub type AppState = remote_exec_host::HostRuntimeState;

pub async fn run(config: ValidatedDaemonConfig) -> Result<()> {
    run_until(config, pending::<()>()).await
}

fn with_persisted_identity(mut config: DaemonConfig) -> Result<DaemonConfig> {
    let state_dir = config.state_dir();
    let daemon_id = identity::load_or_initialize(config.daemon_id.as_deref(), &state_dir)?;
    config.daemon_id = Some(daemon_id);
    Ok(config)
}

pub fn install_crypto_provider() -> Result<()> {
    tls::install_crypto_provider()
}

pub fn build_app_state(config: ValidatedDaemonConfig) -> Result<AppState> {
    let daemon_config = config.into_inner();
    let state = remote_exec_host::build_runtime_state((&daemon_config).into())?;
    state.set_transcript_config(daemon_config.exec_output.clone());
    Ok(state)
}

/// Serve one in-process mux connection. Used by the broker's embedded local
/// endpoint so local and remote endpoints share the same forwarding model.
pub async fn serve_mux_connection(
    io: remote_exec_mux::BoxedIo,
    state: AppState,
    daemon_id: Option<String>,
    cancel: tokio_util::sync::CancellationToken,
    request_timeout: std::time::Duration,
) {
    let registry = std::sync::Arc::new(mux::MuxRegistry::default());
    mux::serve_stream(
        io,
        std::sync::Arc::new(state),
        registry,
        cancel,
        daemon_id,
        request_timeout,
    )
    .await;
}

pub fn target_info_response(state: &AppState) -> TargetInfoResponse {
    remote_exec_host::target_info_response(state, env!("REMOTE_EXEC_BUILD_VERSION"))
}

pub async fn run_until<F>(config: ValidatedDaemonConfig, shutdown: F) -> Result<()>
where
    F: Future<Output = ()> + Send,
{
    let daemon_config = Arc::new(with_persisted_identity(config.into_inner())?);
    match daemon_config.connection_mode {
        DaemonConnectionMode::Listen => {
            let listener = server_transport::bind_listener(daemon_config.listen)?;
            run_until_on_bound_listener(daemon_config, listener, shutdown).await
        }
        DaemonConnectionMode::Reverse => run_reverse_until(daemon_config, shutdown).await,
    }
}

async fn run_reverse_until<F>(daemon_config: Arc<DaemonConfig>, shutdown: F) -> Result<()>
where
    F: Future<Output = ()> + Send,
{
    tls::install_crypto_provider()?;
    let state = remote_exec_host::build_runtime_state(daemon_config.as_ref().into())?;
    state.set_transcript_config(daemon_config.exec_output.clone());
    tracing::info!(
        target = %daemon_config.target,
        transport = ?daemon_config.reverse.as_ref().map(|reverse| reverse.transport),
        daemon_instance_id = %state.daemon_instance_id(),
        "starting daemon in reverse connection mode"
    );
    let shutdown_state = state.clone();
    let shutdown = async move {
        shutdown.await;
        shutdown_state.cancel_shutdown();
    };
    reverse::serve(state, daemon_config, shutdown).await
}

pub async fn run_until_on_listener<F>(
    config: ValidatedDaemonConfig,
    listener: tokio::net::TcpListener,
    shutdown: F,
) -> Result<()>
where
    F: Future<Output = ()> + Send,
{
    run_until_on_bound_listener(
        Arc::new(with_persisted_identity(config.into_inner())?),
        listener,
        shutdown,
    )
    .await
}

pub(crate) async fn run_until_on_bound_listener<F>(
    daemon_config: Arc<DaemonConfig>,
    listener: tokio::net::TcpListener,
    shutdown: F,
) -> Result<()>
where
    F: Future<Output = ()> + Send,
{
    tls::install_crypto_provider()?;
    let state = remote_exec_host::build_runtime_state(daemon_config.as_ref().into())?;
    state.set_transcript_config(daemon_config.exec_output.clone());
    let listen = listener.local_addr().unwrap_or(daemon_config.listen);
    tracing::info!(
        target = %daemon_config.target,
        listen = %listen,
        transport = ?daemon_config.transport,
        default_workdir = %daemon_config.default_workdir.display(),
        default_shell = %state.default_shell(),
        supports_pty = state.supports_pty(),
        supports_transfer_compression = state.supports_transfer_compression(),
        pty_mode = ?daemon_config.pty,
        daemon_instance_id = %state.daemon_instance_id(),
        "starting daemon"
    );
    let shutdown_state = state.clone();
    let shutdown = async move {
        shutdown.await;
        shutdown_state.cancel_shutdown();
    };
    server::serve_with_shutdown_on_listener(state, daemon_config, listener, shutdown).await
}

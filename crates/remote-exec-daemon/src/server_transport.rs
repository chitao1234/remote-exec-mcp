use std::future::Future;
use std::sync::Arc;

use tokio::net::{TcpListener, TcpSocket};

use crate::config::{DaemonConfig, DaemonTransport};
use crate::mux_serve::{
    AcceptStream, AcceptedConnection, AcceptedStream, MuxAcceptHandler, serve_mux_connections,
};

pub(crate) fn bind_listener(addr: std::net::SocketAddr) -> std::io::Result<TcpListener> {
    let socket = if addr.is_ipv4() {
        TcpSocket::new_v4()?
    } else {
        TcpSocket::new_v6()?
    };

    // Windows rebinding is stricter than Unix and the integration restart path
    // needs an explicit reuse policy to reacquire the configured port promptly.
    socket.set_reuseaddr(true)?;
    socket.bind(addr)?;
    socket.listen(1024)
}

pub(crate) async fn serve_with_shutdown_on_listener<F>(
    daemon_config: Arc<DaemonConfig>,
    listener: TcpListener,
    shutdown: F,
    mux_handler: MuxAcceptHandler,
) -> anyhow::Result<()>
where
    F: Future<Output = ()> + Send,
{
    match daemon_config.transport {
        DaemonTransport::Tls => {
            crate::tls::serve_tls_with_shutdown_on_listener(
                daemon_config,
                listener,
                shutdown,
                mux_handler,
            )
            .await
        }
        DaemonTransport::Http => {
            serve_plain_with_shutdown_on_listener(daemon_config, listener, shutdown, mux_handler)
                .await
        }
    }
}

pub(crate) async fn serve_plain_with_shutdown_on_listener<F>(
    daemon_config: Arc<DaemonConfig>,
    listener: TcpListener,
    shutdown: F,
    mux_handler: MuxAcceptHandler,
) -> anyhow::Result<()>
where
    F: Future<Output = ()> + Send,
{
    let local_addr = listener.local_addr()?;
    tracing::info!(listen = %local_addr, "daemon plain listener bound");
    let accept_stream: AcceptStream = Arc::new(|stream| {
        Box::pin(async move {
            Ok(Some(AcceptedConnection {
                stream: Box::new(stream) as AcceptedStream,
                authentication: remote_exec_proto::identity::PeerAuthentication::Plaintext,
                shutdown: tokio_util::sync::CancellationToken::new(),
                handshake_deadline: tokio::time::Instant::now(),
            }))
        })
    });
    serve_mux_connections(
        listener,
        shutdown,
        accept_stream,
        "plain",
        mux_handler,
        daemon_config.max_connections,
    )
    .await
}

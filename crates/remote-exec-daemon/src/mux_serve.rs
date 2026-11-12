use std::future::Future;
use std::sync::Arc;

use futures_util::future::BoxFuture;
use tokio::net::{TcpListener, TcpStream};
use tokio::sync::watch;
use tokio::task::JoinSet;

pub trait AcceptedStreamIo: tokio::io::AsyncRead + tokio::io::AsyncWrite + Unpin + Send {}

impl<T> AcceptedStreamIo for T where T: tokio::io::AsyncRead + tokio::io::AsyncWrite + Unpin + Send {}

pub type AcceptedStream = Box<dyn AcceptedStreamIo>;
pub type AcceptStream = Arc<
    dyn Fn(TcpStream) -> BoxFuture<'static, anyhow::Result<Option<AcceptedStream>>> + Send + Sync,
>;
pub type MuxAcceptHandler = Arc<dyn Fn(AcceptedStream) -> BoxFuture<'static, ()> + Send + Sync>;

/// Accept yamux connections until shutdown.
pub async fn serve_mux_connections<F>(
    listener: TcpListener,
    shutdown: F,
    accept_stream: AcceptStream,
    log_label: &'static str,
    mux_handler: MuxAcceptHandler,
) -> anyhow::Result<()>
where
    F: Future<Output = ()> + Send,
{
    let mut connections = JoinSet::new();
    let (connection_shutdown_tx, _) = watch::channel(());
    tokio::pin!(shutdown);

    loop {
        while let Some(result) = connections.try_join_next() {
            if let Err(err) = result {
                tracing::warn!(?err, "connection task failed");
            }
        }

        tokio::select! {
            _ = &mut shutdown => {
                break;
            }
            accepted = listener.accept() => {
                let (stream, peer_addr) = accepted?;
                tracing::debug!(
                    peer = %peer_addr,
                    transport = log_label,
                    "accepted tcp connection"
                );
                let accept_stream = accept_stream.clone();
                let mux_handler = mux_handler.clone();
                connections.spawn(async move {
                    let stream = match accept_stream(stream).await {
                        Ok(Some(stream)) => stream,
                        Ok(None) => return,
                        Err(err) => {
                            tracing::warn!(
                                peer = %peer_addr,
                                ?err,
                                transport = log_label,
                                "connection accept failed"
                            );
                            return;
                        }
                    };
                    mux_handler(stream).await;
                });
            }
        }
    }

    drop(listener);
    let _ = connection_shutdown_tx.send(());

    while let Some(result) = connections.join_next().await {
        if let Err(err) = result {
            tracing::warn!(?err, "connection task failed during shutdown");
        }
    }

    tracing::info!(transport = log_label, "daemon listener stopped");
    Ok(())
}

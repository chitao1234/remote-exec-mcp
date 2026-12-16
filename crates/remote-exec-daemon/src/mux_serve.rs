use std::future::Future;
use std::pin::Pin;
use std::sync::Arc;
use std::task::{Context, Poll};
use std::time::Duration;

use futures_util::future::BoxFuture;
use tokio::io::{AsyncRead, AsyncWrite, ReadBuf};
use tokio::net::{TcpListener, TcpStream};
use tokio::sync::{OwnedSemaphorePermit, Semaphore};
use tokio::task::JoinSet;
use tokio_util::sync::CancellationToken;

pub trait AcceptedStreamIo: AsyncRead + AsyncWrite + Unpin + Send {}
impl<T: AsyncRead + AsyncWrite + Unpin + Send> AcceptedStreamIo for T {}
pub type AcceptedStream = Box<dyn AcceptedStreamIo>;

pub struct AcceptedConnection {
    pub stream: AcceptedStream,
    pub authentication: remote_exec_proto::identity::PeerAuthentication,
    pub shutdown: CancellationToken,
    pub handshake_deadline: tokio::time::Instant,
}

// The permit follows the socket through TLS and yamux, not the registration
// task or a slot snapshot. Driver completion is what drops this resource.
struct AdmittedIo {
    io: AcceptedStream,
    _permit: OwnedSemaphorePermit,
}
impl AsyncRead for AdmittedIo {
    fn poll_read(
        self: Pin<&mut Self>,
        cx: &mut Context<'_>,
        buf: &mut ReadBuf<'_>,
    ) -> Poll<std::io::Result<()>> {
        Pin::new(&mut self.get_mut().io).poll_read(cx, buf)
    }
}
impl AsyncWrite for AdmittedIo {
    fn poll_write(
        self: Pin<&mut Self>,
        cx: &mut Context<'_>,
        bytes: &[u8],
    ) -> Poll<std::io::Result<usize>> {
        Pin::new(&mut self.get_mut().io).poll_write(cx, bytes)
    }
    fn poll_flush(self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<std::io::Result<()>> {
        Pin::new(&mut self.get_mut().io).poll_flush(cx)
    }
    fn poll_shutdown(self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<std::io::Result<()>> {
        Pin::new(&mut self.get_mut().io).poll_shutdown(cx)
    }
}

pub type AcceptStream = Arc<
    dyn Fn(TcpStream) -> BoxFuture<'static, anyhow::Result<Option<AcceptedConnection>>>
        + Send
        + Sync,
>;
pub type MuxAcceptHandler = Arc<dyn Fn(AcceptedConnection) -> BoxFuture<'static, ()> + Send + Sync>;

pub async fn serve_mux_connections<F>(
    listener: TcpListener,
    shutdown: F,
    accept_stream: AcceptStream,
    log_label: &'static str,
    mux_handler: MuxAcceptHandler,
    max_connections: usize,
) -> anyhow::Result<()>
where
    F: Future<Output = ()> + Send,
{
    let mut connections = JoinSet::new();
    let stop = CancellationToken::new();
    let limit = Arc::new(Semaphore::new(max_connections));
    tokio::pin!(shutdown);
    let result = loop {
        tokio::select! {
            _ = &mut shutdown => break Ok(()),
            completed = connections.join_next(), if !connections.is_empty() => {
                if let Some(Err(error)) = completed { tracing::warn!(%error, "connection task failed"); }
            }
            accepted = listener.accept() => {
                let (stream, peer_addr) = match accepted {
                    Ok(accepted) => accepted,
                    Err(error) => break Err(error.into()),
                };
                if let Err(error) = remote_exec_util::prevent_socket_inheritance(&stream) {
                    tracing::warn!(%peer_addr, %error, "accepted connection socket is inheritable; rejecting transport");
                    continue;
                }
                let Ok(permit) = limit.clone().try_acquire_owned() else {
                    tracing::warn!(%peer_addr, "connection limit reached; rejecting transport");
                    continue;
                };
                let accept_stream = accept_stream.clone();
                let mux_handler = mux_handler.clone();
                let cancel = stop.child_token();
                let deadline = tokio::time::Instant::now() + Duration::from_secs(10);
                connections.spawn(async move {
                    let accepted = tokio::select! {
                        _ = cancel.cancelled() => return,
                        result = tokio::time::timeout_at(deadline, accept_stream(stream)) => result,
                    };
                    let mut connection = match accepted {
                        Ok(Ok(Some(connection))) => connection,
                        Ok(Ok(None)) => return,
                        Ok(Err(error)) => { tracing::warn!(%peer_addr, %error, transport = log_label, "connection accept failed"); return; },
                        Err(_) => { tracing::warn!(%peer_addr, "connection TLS handshake timed out"); return; },
                    };
                    connection.stream = Box::new(AdmittedIo { io: connection.stream, _permit: permit });
                    connection.shutdown = cancel;
                    connection.handshake_deadline = deadline;
                    mux_handler(connection).await;
                });
            }
        }
    };
    drop(listener);
    stop.cancel();
    while let Some(result) = connections.join_next().await {
        if let Err(error) = result {
            tracing::warn!(%error, "connection task failed during shutdown");
        }
    }
    tracing::info!(transport = log_label, "daemon listener stopped");
    result
}

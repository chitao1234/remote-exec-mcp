//! A small command-driven wrapper around `yamux::Connection`.

use std::pin::Pin;
use std::sync::Arc;
use std::sync::atomic::{AtomicU64, Ordering};
use std::task::{Context, Poll};
use std::time::Duration;

use futures_util::FutureExt;
use tokio::io::{AsyncRead, AsyncWrite, ReadBuf};
use tokio::sync::{mpsc, oneshot, watch};
use tokio_util::compat::{Compat, FuturesAsyncReadCompatExt, TokioAsyncReadCompatExt};
use yamux::{Config, Connection, Mode};

use crate::error::MuxError;

/// A transport stream after TLS or plain TCP setup.
pub trait BoxedIoStream: AsyncRead + AsyncWrite + Unpin + Send {}
impl<T> BoxedIoStream for T where T: AsyncRead + AsyncWrite + Unpin + Send {}

pub type BoxedIo = Box<dyn BoxedIoStream>;
/// A yamux stream exposed with Tokio I/O traits.
pub type MuxStream = crate::frame::Framed<Compat<yamux::Stream>>;

/// Connection lifecycle as observed by the wrapper.
#[derive(Debug, Clone, PartialEq, Eq)]
pub enum MuxState {
    /// The connection is exchanging streams.
    Open,
    /// The connection ended, optionally with a reason.
    Closed(Option<String>),
}

/// Client-side or server-side handle to a running yamux connection.
#[derive(Clone)]
pub struct MuxHandle {
    command_tx: mpsc::Sender<Command>,
    probe_tx: mpsc::Sender<Probe>,
    state: watch::Receiver<MuxState>,
    read_bytes: Arc<AtomicU64>,
    close: tokio_util::sync::CancellationToken,
}

impl MuxHandle {
    /// Open one outbound stream.
    pub async fn open_stream(&self) -> Result<MuxStream, MuxError> {
        if self.is_closed() {
            return Err(MuxError::Closed);
        }
        let (reply, response) = oneshot::channel();
        self.command_tx
            .send(Command::Open { reply })
            .await
            .map_err(|_| MuxError::Closed)?;
        response.await.map_err(|_| MuxError::Closed)?
    }

    /// Probe the native yamux connection without opening a business stream.
    /// The deadline includes admission, sending, and the matching Pong.
    pub async fn ping(&self, timeout: Duration) -> Result<(), MuxError> {
        if self.is_closed() {
            return Err(MuxError::Closed);
        }
        let deadline = tokio::time::Instant::now() + timeout;
        let (reply, response) = oneshot::channel();
        tokio::time::timeout_at(deadline, async {
            self.probe_tx
                .send(Probe { deadline, reply })
                .await
                .map_err(|_| MuxError::Closed)?;
            response.await.map_err(|_| MuxError::Closed)?
        })
        .await
        .unwrap_or_else(|_| Err(probe_timeout()))
    }

    /// Subscribe to connection state changes.
    pub fn state(&self) -> watch::Receiver<MuxState> {
        self.state.clone()
    }

    /// Whether the connection is closing or has already closed.
    pub fn is_closed(&self) -> bool {
        self.close.is_cancelled() || matches!(&*self.state.borrow(), MuxState::Closed(_))
    }

    /// Request local transport shutdown; observe `state` for completed closure.
    pub fn close(&self) {
        self.close.cancel();
    }

    /// Total bytes read from the transport socket.
    pub fn read_bytes(&self) -> u64 {
        self.read_bytes.load(Ordering::Relaxed)
    }
}

enum Command {
    Open {
        reply: oneshot::Sender<Result<MuxStream, MuxError>>,
    },
}

struct Probe {
    deadline: tokio::time::Instant,
    reply: oneshot::Sender<Result<(), MuxError>>,
}

struct PendingProbe {
    id: u32,
    probe: Probe,
}

fn probe_timeout() -> MuxError {
    std::io::Error::new(std::io::ErrorKind::TimedOut, "native yamux ping timed out").into()
}

/// Start a yamux client over `socket`.
pub fn start_client(
    socket: BoxedIo,
    config: Config,
) -> (
    MuxHandle,
    mpsc::Receiver<MuxStream>,
    watch::Receiver<MuxState>,
) {
    start(socket, config, Mode::Client)
}

/// Start a yamux server over `socket`.
pub fn start_server(
    socket: BoxedIo,
    config: Config,
) -> (
    MuxHandle,
    mpsc::Receiver<MuxStream>,
    watch::Receiver<MuxState>,
) {
    start(socket, config, Mode::Server)
}

fn start(
    socket: BoxedIo,
    config: Config,
    mode: Mode,
) -> (
    MuxHandle,
    mpsc::Receiver<MuxStream>,
    watch::Receiver<MuxState>,
) {
    let (command_tx, command_rx) = mpsc::channel(32);
    let (probe_tx, probe_rx) = mpsc::channel(1);
    let (inbound_tx, inbound_rx) = mpsc::channel(64);
    let (state_tx, state_rx) = watch::channel(MuxState::Open);
    let read_bytes = Arc::new(AtomicU64::new(0));
    let close = tokio_util::sync::CancellationToken::new();
    tokio::spawn(run_connection(
        ActivityIo {
            inner: socket,
            read_bytes: read_bytes.clone(),
        },
        config,
        mode,
        command_rx,
        probe_rx,
        inbound_tx,
        state_tx,
        close.clone(),
    ));
    (
        MuxHandle {
            command_tx,
            probe_tx,
            state: state_rx.clone(),
            read_bytes,
            close,
        },
        inbound_rx,
        state_rx,
    )
}

struct ActivityIo {
    inner: BoxedIo,
    read_bytes: Arc<AtomicU64>,
}

impl AsyncRead for ActivityIo {
    fn poll_read(
        self: Pin<&mut Self>,
        cx: &mut Context<'_>,
        buf: &mut ReadBuf<'_>,
    ) -> Poll<std::io::Result<()>> {
        let this = self.get_mut();
        let before = buf.filled().len();
        let poll = Pin::new(&mut this.inner).poll_read(cx, buf);
        if let Poll::Ready(Ok(())) = &poll {
            let read = buf.filled().len().saturating_sub(before);
            if read > 0 {
                this.read_bytes.fetch_add(read as u64, Ordering::Relaxed);
            }
        }
        poll
    }
}

impl AsyncWrite for ActivityIo {
    fn poll_write(
        self: Pin<&mut Self>,
        cx: &mut Context<'_>,
        buf: &[u8],
    ) -> Poll<std::io::Result<usize>> {
        Pin::new(&mut self.get_mut().inner).poll_write(cx, buf)
    }

    fn poll_flush(self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<std::io::Result<()>> {
        Pin::new(&mut self.get_mut().inner).poll_flush(cx)
    }

    fn poll_shutdown(self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<std::io::Result<()>> {
        Pin::new(&mut self.get_mut().inner).poll_shutdown(cx)
    }
}

#[allow(
    clippy::too_many_arguments,
    reason = "driver owns separate stream-open and native-probe admission channels"
)]
async fn run_connection(
    socket: ActivityIo,
    config: Config,
    mode: Mode,
    mut command_rx: mpsc::Receiver<Command>,
    mut probe_rx: mpsc::Receiver<Probe>,
    inbound_tx: mpsc::Sender<MuxStream>,
    state_tx: watch::Sender<MuxState>,
    close: tokio_util::sync::CancellationToken,
) {
    let mut connection = Connection::new(socket.compat(), config, mode);
    let mut pending_open: Option<oneshot::Sender<Result<MuxStream, MuxError>>> = None;
    let mut pending_probe: Option<PendingProbe> = None;
    let reason = loop {
        if let Some(reply) = pending_open.take() {
            if reply.is_closed() {
                continue;
            }
            match futures_util::future::poll_fn(|cx| connection.poll_new_outbound(cx))
                .now_or_never()
            {
                Some(Ok(stream)) => {
                    let _ = reply.send(Ok(MuxStream::new(stream.compat())));
                }
                Some(Err(error @ yamux::ConnectionError::TooManyStreams)) => {
                    let _ = reply.send(Err(error.into()));
                }
                Some(Err(error)) => {
                    let reason = error.to_string();
                    let _ = reply.send(Err(error.into()));
                    break Some(reason);
                }
                None => pending_open = Some(reply),
            }
        }

        let probe_deadline = pending_probe.as_ref().map(|pending| pending.probe.deadline);
        let can_accept_probe = pending_probe.is_none();
        tokio::select! {
            _ = close.cancelled() => break Some("mux connection closed locally".to_string()),
            _ = async {
                match pending_probe.as_mut() {
                    Some(pending) => pending.probe.reply.closed().await,
                    None => std::future::pending().await,
                }
            } => {
                pending_probe = None;
            }
            _ = async {
                match probe_deadline {
                    Some(deadline) => tokio::time::sleep_until(deadline).await,
                    None => std::future::pending().await,
                }
            } => {
                if let Some(pending) = pending_probe.take() {
                    let _ = pending.probe.reply.send(Err(probe_timeout()));
                }
            }
            probe = probe_rx.recv(), if can_accept_probe => {
                let Some(probe) = probe else {
                    break Some("mux handle dropped".to_string());
                };
                if probe.reply.is_closed() {
                    continue;
                }
                if probe.deadline <= tokio::time::Instant::now() {
                    let _ = probe.reply.send(Err(probe_timeout()));
                    continue;
                }
                match connection.request_ping() {
                    Ok(id) => pending_probe = Some(PendingProbe { id, probe }),
                    Err(error) => {
                        let reason = error.to_string();
                        let _ = probe.reply.send(Err(error.into()));
                        break Some(reason);
                    }
                }
            }
            command = command_rx.recv(), if pending_open.is_none() => {
                match command {
                    Some(Command::Open { reply }) => pending_open = Some(reply),
                    None => break Some("mux handle dropped".to_string()),
                }
            }
            event = futures_util::future::poll_fn(|cx| {
                let inbound = connection.poll_next_inbound(cx);
                // A Pong can be processed without producing a new stream.
                let pong = connection.take_ping_ack();
                if inbound.is_ready() || pong.is_some() {
                    Poll::Ready((inbound, pong))
                } else {
                    Poll::Pending
                }
            }) => {
                let (inbound, pong) = event;
                if let Some((id, _)) = pong {
                    if pending_probe.as_ref().is_some_and(|pending| pending.id == id) {
                        let pending = pending_probe.take().expect("matching probe exists");
                        let result = if pending.probe.deadline <= tokio::time::Instant::now() {
                            Err(probe_timeout())
                        } else {
                            Ok(())
                        };
                        let _ = pending.probe.reply.send(result);
                    }
                }
                match inbound {
                    Poll::Ready(Some(Ok(stream))) => {
                        // The socket driver must keep polling every stream and
                        // local shutdown even when an application stops accepting.
                        // Dropping only this stream makes yamux reset it.
                        match inbound_tx.try_send(MuxStream::new(stream.compat())) {
                            Ok(()) => {}
                            Err(mpsc::error::TrySendError::Full(stream)) => {
                                drop(stream);
                                tracing::debug!("rejecting inbound mux stream: dispatch queue full");
                            }
                            Err(mpsc::error::TrySendError::Closed(_)) => {
                                break Some("inbound stream receiver dropped".to_string());
                            }
                        }
                    }
                    Poll::Ready(Some(Err(error))) => break Some(error.to_string()),
                    Poll::Ready(None) => break Some("peer closed mux connection".to_string()),
                    Poll::Pending => {}
                }
            }
        }
    };

    if let Some(reply) = pending_open {
        let _ = reply.send(Err(MuxError::Closed));
    }
    if let Some(pending) = pending_probe {
        let _ = pending.probe.reply.send(Err(MuxError::Closed));
    }
    let _ = state_tx.send(MuxState::Closed(reason));
}

#[cfg(test)]
mod tests {
    use super::ActivityIo;
    use crate::mux::BoxedIo;
    use std::sync::Arc;
    use std::sync::atomic::{AtomicU64, Ordering};
    use tokio::io::{AsyncReadExt, AsyncWriteExt};

    #[tokio::test]
    async fn activity_io_counts_transport_reads_only() {
        let (client, mut peer) = tokio::io::duplex(64);
        let read_bytes = Arc::new(AtomicU64::new(0));
        let mut io = ActivityIo {
            inner: Box::new(client) as BoxedIo,
            read_bytes: read_bytes.clone(),
        };

        io.write_all(b"outbound").await.unwrap();
        assert_eq!(read_bytes.load(Ordering::Relaxed), 0);

        peer.write_all(b"inbound").await.unwrap();
        let mut buffer = [0u8; 7];
        io.read_exact(&mut buffer).await.unwrap();
        assert_eq!(&buffer, b"inbound");
        assert_eq!(read_bytes.load(Ordering::Relaxed), 7);
    }
}

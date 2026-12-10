//! A small command-driven wrapper around `yamux::Connection`.

use std::pin::Pin;
use std::sync::Arc;
use std::sync::atomic::{AtomicU64, Ordering};
use std::task::{Context, Poll};
use std::time::Duration;

use tokio::io::{AsyncRead, AsyncWrite, ReadBuf};
use tokio::sync::{mpsc, oneshot, watch};
use yamux::{Config, Connection, Mode};

use crate::error::MuxError;
use crate::frame::ProtocolMinor;

/// A transport stream after TLS or plain TCP setup.
pub trait BoxedIoStream: AsyncRead + AsyncWrite + Unpin + Send {}
impl<T> BoxedIoStream for T where T: AsyncRead + AsyncWrite + Unpin + Send {}

pub type BoxedIo = Box<dyn BoxedIoStream>;
/// A yamux stream exposed with Tokio I/O traits.
pub type MuxStream = crate::frame::Framed<YamuxIo>;

/// Tokio I/O for one owned yamux stream. Reads preserve ReadBuf's initialized
/// range instead of round-tripping through a borrowed futures read buffer.
pub struct YamuxIo(yamux::Stream);

impl YamuxIo {
    pub fn get_ref(&self) -> &yamux::Stream {
        &self.0
    }

    pub fn get_mut(&mut self) -> &mut yamux::Stream {
        &mut self.0
    }
}

impl AsyncRead for YamuxIo {
    fn poll_read(
        mut self: Pin<&mut Self>,
        cx: &mut Context<'_>,
        buf: &mut ReadBuf<'_>,
    ) -> Poll<std::io::Result<()>> {
        Pin::new(&mut self.0).poll_read(cx, buf)
    }
}

impl AsyncWrite for YamuxIo {
    fn poll_write(
        mut self: Pin<&mut Self>,
        cx: &mut Context<'_>,
        buf: &[u8],
    ) -> Poll<std::io::Result<usize>> {
        futures_util::io::AsyncWrite::poll_write(Pin::new(&mut self.0), cx, buf)
    }

    fn poll_flush(mut self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<std::io::Result<()>> {
        futures_util::io::AsyncWrite::poll_flush(Pin::new(&mut self.0), cx)
    }

    fn poll_shutdown(mut self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<std::io::Result<()>> {
        futures_util::io::AsyncWrite::poll_close(Pin::new(&mut self.0), cx)
    }
}

/// An explicit whole-stream cancellation, independent of its write-side FIN.
#[derive(Clone)]
pub struct StreamAbortHandle(yamux::AbortHandle);

impl StreamAbortHandle {
    pub fn abort(&self) {
        self.0.abort();
    }

    /// Wait for reset/full closure independently of stream reads.
    pub async fn closed(&self) {
        std::future::poll_fn(|cx| self.0.poll_closed(cx)).await
    }

    /// Wait for a reset or connection loss while normal FINs can still drain.
    pub async fn aborted(&self) {
        std::future::poll_fn(|cx| self.0.poll_aborted(cx)).await
    }
}

/// Aborts on cancellation/error; successful business completion consumes it.
pub struct StreamAbortGuard(Option<StreamAbortHandle>);

impl StreamAbortGuard {
    pub fn disarm(mut self) {
        self.0.take();
    }

    /// Complete the normal write direction before relinquishing cancellation.
    pub async fn finish<W: tokio::io::AsyncWrite + Unpin>(
        self,
        writer: &mut W,
    ) -> std::io::Result<()> {
        let mut guard = self;
        guard.finish_ref(writer).await
    }

    pub async fn finish_ref<W: tokio::io::AsyncWrite + Unpin>(
        &mut self,
        writer: &mut W,
    ) -> std::io::Result<()> {
        tokio::io::AsyncWriteExt::shutdown(writer).await?;
        self.0.take();
        Ok(())
    }

    /// Release a stream after its authoritative result has been received or
    /// sent. FIN is still driven to completion, but its failure or cancellation
    /// cannot turn that committed result into an abort intent.
    pub async fn finish_terminal_ref<W: tokio::io::AsyncWrite + Unpin>(
        &mut self,
        writer: &mut W,
    ) -> std::io::Result<()> {
        self.0.take();
        tokio::io::AsyncWriteExt::shutdown(writer).await
    }

    /// A typed error is a normal terminal reply when its frame and FIN complete.
    pub async fn reject<W: crate::FrameWrite + tokio::io::AsyncWrite + Unpin>(
        self,
        writer: &mut W,
        error: &remote_exec_proto::error::Error,
    ) -> Result<(), MuxError> {
        let mut guard = self;
        guard.reject_ref(writer, error).await
    }

    pub async fn reject_ref<W: crate::FrameWrite + tokio::io::AsyncWrite + Unpin>(
        &mut self,
        writer: &mut W,
        error: &remote_exec_proto::error::Error,
    ) -> Result<(), MuxError> {
        crate::write_error(writer, error).await?;
        self.finish_terminal_ref(writer).await?;
        Ok(())
    }
}

impl Drop for StreamAbortGuard {
    fn drop(&mut self) {
        if let Some(handle) = self.0.take() {
            handle.abort();
        }
    }
}

impl MuxStream {
    fn owned_yamux(inner: yamux::Stream, protocol_minor: ProtocolMinor) -> Self {
        crate::frame::Framed::new(YamuxIo(inner))
            .with_owned_writer(|io, cx, chunks, limit| {
                Pin::new(io.get_mut()).poll_write_chunks(cx, chunks, limit)
            })
            .with_protocol_minor_context(protocol_minor)
    }
    pub fn abort_handle(&self) -> StreamAbortHandle {
        StreamAbortHandle(self.get_ref().get_ref().abort_handle())
    }

    pub fn abort_guard(&self) -> StreamAbortGuard {
        StreamAbortGuard(Some(self.abort_handle()))
    }
}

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
    protocol_minor: ProtocolMinor,
    close: tokio_util::sync::CancellationToken,
    stopped: tokio_util::sync::CancellationToken,
}

impl MuxHandle {
    /// Read the negotiated protocol minor shared by every stream on this link.
    pub fn protocol_minor(&self) -> u16 {
        self.protocol_minor.get()
    }

    /// Bind the version selected during the link handshake.
    ///
    /// Rebinding the same value is harmless; `Err(previous)` reports an
    /// attempt to assign a different version to this link.
    pub fn bind_protocol_minor(&self, minor: u16) -> Result<(), u16> {
        self.protocol_minor.set(minor)
    }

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

    /// Wait until the driver has dropped its actual transport and stream resources.
    pub async fn wait_closed(&self) {
        self.stopped.cancelled().await;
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
    let protocol_minor = ProtocolMinor::default();
    let close = tokio_util::sync::CancellationToken::new();
    let stopped = tokio_util::sync::CancellationToken::new();
    let finished = stopped.clone().drop_guard();
    let driver = run_connection(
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
        protocol_minor.clone(),
    );
    tokio::spawn(async move {
        driver.await;
        drop(finished);
    });
    (
        MuxHandle {
            command_tx,
            probe_tx,
            state: state_rx.clone(),
            read_bytes,
            protocol_minor,
            close,
            stopped,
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
    protocol_minor: ProtocolMinor,
) {
    let mut connection = Connection::new(socket, config, mode);
    let mut pending_open: Option<oneshot::Sender<Result<MuxStream, MuxError>>> = None;
    let mut pending_probe: Option<PendingProbe> = None;
    let reason = loop {
        let probe_deadline = pending_probe.as_ref().map(|pending| pending.probe.deadline);
        let can_accept_probe = pending_probe.is_none();
        let has_pending_open = pending_open.is_some();
        tokio::select! {
            _ = close.cancelled() => break Some("mux connection closed locally".to_string()),
            _ = async {
                match pending_open.as_mut() {
                    Some(reply) => reply.closed().await,
                    None => std::future::pending().await,
                }
            } => { pending_open = None; }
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
                let opened = if has_pending_open {
                    connection.poll_new_outbound(cx)
                } else { Poll::Pending };
                // A Pong can be processed without producing a new stream.
                let pong = connection.take_ping_ack();
                if inbound.is_ready() || opened.is_ready() || pong.is_some() {
                    Poll::Ready((inbound, opened, pong))
                } else {
                    Poll::Pending
                }
            }) => {
                let (inbound, opened, pong) = event;
                if let Poll::Ready(result) = opened {
                    let reply = pending_open.take().expect("polled an open interest");
                    match result {
                        Ok(stream) => {
                            let stream = MuxStream::owned_yamux(stream, protocol_minor.clone());
                            if let Err(Ok(stream)) = reply.send(Ok(stream)) { stream.abort_handle().abort(); }
                        }
                        Err(error @ yamux::ConnectionError::TooManyStreams) => { let _ = reply.send(Err(error.into())); }
                        Err(error) => {
                            let reason = error.to_string();
                            let _ = reply.send(Err(error.into()));
                            break Some(reason);
                        }
                    }
                }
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
                        match inbound_tx.try_send(MuxStream::owned_yamux(stream, protocol_minor.clone())) {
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
    use super::{ActivityIo, start_client, start_server};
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

    #[tokio::test]
    async fn negotiated_minor_is_shared_by_every_stream_on_its_link() {
        let (client_io, server_io) = tokio::io::duplex(4096);
        let (client, _client_inbound, _) = start_client(Box::new(client_io), Default::default());
        let (server, mut server_inbound, _) = start_server(Box::new(server_io), Default::default());

        let outbound =
            tokio::time::timeout(std::time::Duration::from_secs(2), client.open_stream())
                .await
                .expect("first outbound stream must open")
                .unwrap();
        let mut outbound = outbound;
        outbound.write_all(b"first").await.unwrap();
        let inbound =
            tokio::time::timeout(std::time::Duration::from_secs(2), server_inbound.recv())
                .await
                .expect("first inbound stream must arrive")
                .unwrap();
        assert_eq!(outbound.protocol_minor(), 0);
        assert_eq!(inbound.protocol_minor(), 0);

        // The handshake updates one link-owned value. Streams already open,
        // streams accepted later, and streams opened later all see it.
        client.bind_protocol_minor(3).unwrap();
        server.bind_protocol_minor(3).unwrap();
        assert_eq!(client.bind_protocol_minor(4), Err(3));
        assert_eq!(outbound.protocol_minor(), 3);
        assert_eq!(inbound.protocol_minor(), 3);

        let mut later_outbound =
            tokio::time::timeout(std::time::Duration::from_secs(2), client.open_stream())
                .await
                .expect("later outbound stream must open")
                .unwrap();
        later_outbound.write_all(b"later").await.unwrap();
        let later_inbound =
            tokio::time::timeout(std::time::Duration::from_secs(2), server_inbound.recv())
                .await
                .expect("later inbound stream must arrive")
                .unwrap();
        assert_eq!(later_outbound.protocol_minor(), 3);
        assert_eq!(later_inbound.protocol_minor(), 3);

        client.close();
        server.close();
    }
}

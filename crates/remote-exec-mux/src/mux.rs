//! A small command-driven wrapper around `yamux::Connection`.

use futures_util::FutureExt;
use tokio::io::{AsyncRead, AsyncWrite};
use tokio::sync::{mpsc, oneshot, watch};
use tokio_util::compat::{Compat, FuturesAsyncReadCompatExt, TokioAsyncReadCompatExt};
use yamux::{Config, Connection, Mode};

use crate::error::MuxError;

/// A transport stream after TLS or plain TCP setup.
pub trait BoxedIoStream: AsyncRead + AsyncWrite + Unpin + Send {}
impl<T> BoxedIoStream for T where T: AsyncRead + AsyncWrite + Unpin + Send {}

pub type BoxedIo = Box<dyn BoxedIoStream>;
/// A yamux stream exposed with Tokio I/O traits.
pub type MuxStream = Compat<yamux::Stream>;

/// Connection lifecycle as observed by the wrapper.
#[derive(Debug, Clone, PartialEq, Eq)]
pub enum MuxState {
    /// The connection is exchanging streams.
    Open,
    /// The connection ended, optionally with a reason.
    Closed(Option<String>),
}

/// Client-side or server-side handle to a running yamux connection.
pub struct MuxHandle {
    command_tx: mpsc::Sender<Command>,
    state: watch::Receiver<MuxState>,
}

impl MuxHandle {
    /// Open one outbound stream.
    pub async fn open_stream(&self) -> Result<MuxStream, MuxError> {
        let (reply, response) = oneshot::channel();
        self.command_tx
            .send(Command::Open { reply })
            .await
            .map_err(|_| MuxError::Closed)?;
        response.await.map_err(|_| MuxError::Closed)?
    }

    /// Subscribe to connection state changes.
    pub fn state(&self) -> watch::Receiver<MuxState> {
        self.state.clone()
    }

    /// Whether the connection has already closed.
    pub fn is_closed(&self) -> bool {
        matches!(&*self.state.borrow(), MuxState::Closed(_))
    }
}

enum Command {
    Open {
        reply: oneshot::Sender<Result<MuxStream, MuxError>>,
    },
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
    let (inbound_tx, inbound_rx) = mpsc::channel(64);
    let (state_tx, state_rx) = watch::channel(MuxState::Open);
    tokio::spawn(run_connection(
        socket, config, mode, command_rx, inbound_tx, state_tx,
    ));
    (
        MuxHandle {
            command_tx,
            state: state_rx.clone(),
        },
        inbound_rx,
        state_rx,
    )
}

async fn run_connection(
    socket: BoxedIo,
    config: Config,
    mode: Mode,
    mut command_rx: mpsc::Receiver<Command>,
    inbound_tx: mpsc::Sender<MuxStream>,
    state_tx: watch::Sender<MuxState>,
) {
    let mut connection = Connection::new(socket.compat(), config, mode);
    let mut pending_open: Option<oneshot::Sender<Result<MuxStream, MuxError>>> = None;
    let reason = loop {
        if let Some(reply) = pending_open.take() {
            match futures_util::future::poll_fn(|cx| connection.poll_new_outbound(cx))
                .now_or_never()
            {
                Some(Ok(stream)) => {
                    let _ = reply.send(Ok(stream.compat()));
                }
                Some(Err(error)) => {
                    let reason = error.to_string();
                    let _ = reply.send(Err(error.into()));
                    break Some(reason);
                }
                None => pending_open = Some(reply),
            }
        }

        tokio::select! {
            command = command_rx.recv(), if pending_open.is_none() => {
                match command {
                    Some(Command::Open { reply }) => pending_open = Some(reply),
                    None => break Some("mux handle dropped".to_string()),
                }
            }
            inbound = futures_util::future::poll_fn(|cx| connection.poll_next_inbound(cx)) => {
                match inbound {
                    Some(Ok(stream)) => {
                        if inbound_tx.send(stream.compat()).await.is_err() {
                            break Some("inbound stream receiver dropped".to_string());
                        }
                    }
                    Some(Err(error)) => break Some(error.to_string()),
                    None => break Some("peer closed mux connection".to_string()),
                }
            }
        }
    };

    if let Some(reply) = pending_open {
        let _ = reply.send(Err(MuxError::Closed));
    }
    let _ = state_tx.send(MuxState::Closed(reason));
}

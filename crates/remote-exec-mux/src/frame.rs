//! Stream-owned envelope state. Waiting futures may be cancelled at any byte.

use std::pin::Pin;
use std::task::{Context, Poll, ready};

use remote_exec_proto::envelope::{EnvelopeError, decode_length, encode_frame};
use remote_exec_proto::generated::contract::MessageKind;
use tokio::io::{AsyncRead, AsyncWrite, ReadBuf};

/// A framing or stream-read failure.
#[derive(Debug, thiserror::Error)]
pub enum FrameError {
    #[error("stream closed")]
    Eof,
    #[error("truncated frame")]
    Truncated,
    #[error("frame length is out of range")]
    TooLarge,
    #[error("unknown message kind")]
    InvalidKind,
    #[error("invalid frame length prefix")]
    InvalidVarint,
    #[error("message {kind:?} is unavailable at protocol minor {minor}")]
    UnsupportedMinor { kind: MessageKind, minor: u16 },
    #[error("frame encoding failed: {0:?}")]
    Encode(EnvelopeError),
    #[error("a frame is still being sent; finish it before queuing another")]
    WritePending,
    #[error("framing state is unusable after an I/O or protocol error")]
    Unusable,
    #[error("frame I/O error: {0}")]
    Io(#[from] std::io::Error),
}

/// A stream whose partial frame receive state outlives the waiting future.
pub trait FrameRead: Unpin {
    fn protocol_minor(&self) -> u16 {
        remote_exec_proto::generated::contract::MIN_PROTOCOL_MINOR
    }
    fn poll_frame(
        self: Pin<&mut Self>,
        cx: &mut Context<'_>,
    ) -> Poll<Result<(MessageKind, Vec<u8>), FrameError>>;
}

/// A stream whose queued frame and short-write offset outlive waiting futures.
pub trait FrameWrite: Unpin {
    fn protocol_minor(&self) -> u16 {
        remote_exec_proto::generated::contract::MIN_PROTOCOL_MINOR
    }
    /// Enqueue exactly once. A cancelled flush must be resumed with `flush_frame`.
    fn enqueue_frame(&mut self, kind: MessageKind, body: &[u8]) -> Result<(), FrameError>;
    fn poll_flush_frame(self: Pin<&mut Self>, cx: &mut Context<'_>)
    -> Poll<Result<(), FrameError>>;
    fn frame_pending(&self) -> bool;
}

/// Read one complete frame. Cancellation retains all bytes in the stream.
pub async fn read_frame<R: FrameRead + ?Sized>(
    reader: &mut R,
) -> Result<(MessageKind, Vec<u8>), FrameError> {
    std::future::poll_fn(|cx| Pin::new(&mut *reader).poll_frame(cx)).await
}

/// Resume sending the queued frame, including its flush, without enqueueing it again.
pub async fn flush_frame<W: FrameWrite + ?Sized>(writer: &mut W) -> Result<(), FrameError> {
    std::future::poll_fn(|cx| Pin::new(&mut *writer).poll_flush_frame(cx)).await
}

/// Enqueue one frame and send it. After cancellation, call `flush_frame` to resume.
/// Calling this again while a frame is pending returns `WritePending`.
pub async fn write_frame<W: FrameWrite + ?Sized>(
    writer: &mut W,
    kind: MessageKind,
    body: &[u8],
) -> Result<(), FrameError> {
    writer.enqueue_frame(kind, body)?;
    flush_frame(writer).await
}

/// Write a typed message using this stream's negotiated protocol minor.
pub async fn write_message<W: FrameWrite + ?Sized, T: remote_exec_proto::id_tlv::value::Value>(
    writer: &mut W,
    kind: MessageKind,
    value: &T,
) -> Result<(), FrameError> {
    write_tlv(writer, kind, value, writer.protocol_minor()).await
}

pub async fn write_tlv<W: FrameWrite + ?Sized, T: remote_exec_proto::id_tlv::value::Value>(
    writer: &mut W,
    kind: MessageKind,
    value: &T,
    minor: u16,
) -> Result<(), FrameError> {
    let body = remote_exec_proto::id_tlv::value::encode(value, minor).map_err(|error| {
        FrameError::Io(std::io::Error::new(std::io::ErrorKind::InvalidData, error))
    })?;
    write_frame(writer, kind, &body).await
}

#[derive(Default)]
struct ReceiveState {
    prefix: [u8; 10],
    prefix_len: usize,
    body: Vec<u8>,
    received: usize,
    failed: bool,
}

impl ReceiveState {
    fn pending(&self) -> bool {
        self.prefix_len != 0
    }

    fn poll<R: AsyncRead + Unpin>(
        &mut self,
        io: &mut R,
        cx: &mut Context<'_>,
    ) -> Poll<Result<(MessageKind, Vec<u8>), FrameError>> {
        if self.failed {
            return Poll::Ready(Err(FrameError::Unusable));
        }
        let result = self.poll_inner(io, cx);
        if matches!(result, Poll::Ready(Err(_))) {
            self.failed = true;
        }
        result
    }

    fn poll_inner<R: AsyncRead + Unpin>(
        &mut self,
        io: &mut R,
        cx: &mut Context<'_>,
    ) -> Poll<Result<(MessageKind, Vec<u8>), FrameError>> {
        let mut budget = 64;
        let mut bytes_budget = 256 * 1024;
        while self.body.is_empty() {
            if budget == 0 {
                cx.waker().wake_by_ref();
                return Poll::Pending;
            }
            budget -= 1;
            let mut byte = [0u8; 1];
            let mut buffer = ReadBuf::new(&mut byte);
            ready!(Pin::new(&mut *io).poll_read(cx, &mut buffer))?;
            if buffer.filled().is_empty() {
                return Poll::Ready(Err(if self.prefix_len == 0 {
                    FrameError::Eof
                } else {
                    FrameError::Truncated
                }));
            }
            self.prefix[self.prefix_len] = byte[0];
            self.prefix_len += 1;
            match decode_length(&self.prefix[..self.prefix_len]) {
                Ok((length, _)) => self.body.resize(length, 0),
                Err(EnvelopeError::Truncated) => continue,
                Err(error) => {
                    return Poll::Ready(Err(match error {
                        EnvelopeError::TooLarge => FrameError::TooLarge,
                        EnvelopeError::InvalidVarint => FrameError::InvalidVarint,
                        EnvelopeError::InvalidKind => FrameError::InvalidKind,
                        EnvelopeError::Truncated => unreachable!(),
                    }));
                }
            }
        }
        while self.received < self.body.len() {
            if budget == 0 || bytes_budget == 0 {
                cx.waker().wake_by_ref();
                return Poll::Pending;
            }
            budget -= 1;
            let end = self.body.len().min(self.received + bytes_budget);
            let mut buffer = ReadBuf::new(&mut self.body[self.received..end]);
            ready!(Pin::new(&mut *io).poll_read(cx, &mut buffer))?;
            if buffer.filled().is_empty() {
                return Poll::Ready(Err(FrameError::Truncated));
            }
            self.received += buffer.filled().len();
            bytes_budget -= buffer.filled().len();
        }
        let Some(kind) = MessageKind::from_id(self.body[0]) else {
            return Poll::Ready(Err(FrameError::InvalidKind));
        };
        let mut body = std::mem::take(&mut self.body);
        body.remove(0);
        self.prefix_len = 0;
        self.received = 0;
        Poll::Ready(Ok((kind, body)))
    }
}

#[derive(Default)]
struct SendState {
    frame: Option<Vec<u8>>,
    sent: usize,
    failed: bool,
}

impl SendState {
    fn enqueue(&mut self, kind: MessageKind, body: &[u8]) -> Result<(), FrameError> {
        if self.failed {
            return Err(FrameError::Unusable);
        }
        if self.frame.is_some() {
            return Err(FrameError::WritePending);
        }
        self.frame = Some(encode_frame(kind, body).map_err(FrameError::Encode)?);
        Ok(())
    }

    fn poll<W: AsyncWrite + Unpin>(
        &mut self,
        io: &mut W,
        cx: &mut Context<'_>,
    ) -> Poll<Result<(), FrameError>> {
        if self.failed {
            return Poll::Ready(Err(FrameError::Unusable));
        }
        let result = self.poll_inner(io, cx);
        if matches!(result, Poll::Ready(Err(_))) {
            self.failed = true;
        }
        result
    }

    fn poll_inner<W: AsyncWrite + Unpin>(
        &mut self,
        io: &mut W,
        cx: &mut Context<'_>,
    ) -> Poll<Result<(), FrameError>> {
        let Some(frame) = &self.frame else {
            return Poll::Ready(Ok(()));
        };
        let mut budget = 64;
        let mut bytes_budget = 256 * 1024;
        while self.sent < frame.len() {
            if budget == 0 || bytes_budget == 0 {
                cx.waker().wake_by_ref();
                return Poll::Pending;
            }
            budget -= 1;
            let end = frame.len().min(self.sent + bytes_budget);
            let written = ready!(Pin::new(&mut *io).poll_write(cx, &frame[self.sent..end]))?;
            if written == 0 {
                return Poll::Ready(Err(std::io::Error::new(
                    std::io::ErrorKind::WriteZero,
                    "unable to send frame",
                )
                .into()));
            }
            self.sent += written;
            bytes_budget -= written;
        }
        ready!(Pin::new(io).poll_flush(cx))?;
        self.frame = None;
        self.sent = 0;
        Poll::Ready(Ok(()))
    }
}

/// A framed stream that may switch to raw byte forwarding at frame boundaries.
pub struct Framed<S> {
    protocol_minor: u16,
    inner: S,
    receive: ReceiveState,
    send: SendState,
}
pub struct FramedRead<R> {
    protocol_minor: u16,
    inner: R,
    receive: ReceiveState,
}
pub struct FramedWrite<W> {
    protocol_minor: u16,
    inner: W,
    send: SendState,
}

impl<S> Framed<S> {
    pub fn new(inner: S) -> Self {
        Self {
            protocol_minor: remote_exec_proto::generated::contract::MIN_PROTOCOL_MINOR,
            inner,
            receive: ReceiveState::default(),
            send: SendState::default(),
        }
    }

    /// Bind the immutable connection minor while admitting a newly created stream.
    pub fn with_protocol_minor(mut self, minor: u16) -> Self {
        self.protocol_minor = minor;
        self
    }

    pub fn protocol_minor(&self) -> u16 {
        self.protocol_minor
    }

    /// Inspect transport lifecycle without consuming or replacing frame state.
    pub fn get_ref(&self) -> &S {
        &self.inner
    }
}
impl<R> FramedRead<R> {
    pub fn new(inner: R) -> Self {
        Self {
            protocol_minor: remote_exec_proto::generated::contract::MIN_PROTOCOL_MINOR,
            inner,
            receive: ReceiveState::default(),
        }
    }
}
impl<W> FramedWrite<W> {
    pub fn new(inner: W) -> Self {
        Self {
            protocol_minor: remote_exec_proto::generated::contract::MIN_PROTOCOL_MINOR,
            inner,
            send: SendState::default(),
        }
    }
}

impl<S: AsyncRead + AsyncWrite + Unpin> Framed<S> {
    pub fn into_split(
        self,
    ) -> (
        FramedRead<tokio::io::ReadHalf<S>>,
        FramedWrite<tokio::io::WriteHalf<S>>,
    ) {
        let (reader, writer) = tokio::io::split(self.inner);
        (
            FramedRead {
                protocol_minor: self.protocol_minor,
                inner: reader,
                receive: self.receive,
            },
            FramedWrite {
                protocol_minor: self.protocol_minor,
                inner: writer,
                send: self.send,
            },
        )
    }
}

macro_rules! frame_read_impl {
    ($name:ident) => {
        impl<R: AsyncRead + Unpin> FrameRead for $name<R> {
            fn protocol_minor(&self) -> u16 {
                self.protocol_minor
            }
            fn poll_frame(
                self: Pin<&mut Self>,
                cx: &mut Context<'_>,
            ) -> Poll<Result<(MessageKind, Vec<u8>), FrameError>> {
                let this = self.get_mut();
                let (kind, body) = ready!(this.receive.poll(&mut this.inner, cx))?;
                if kind.since_minor() > this.protocol_minor {
                    this.receive.failed = true;
                    return Poll::Ready(Err(FrameError::UnsupportedMinor {
                        kind,
                        minor: this.protocol_minor,
                    }));
                }
                Poll::Ready(Ok((kind, body)))
            }
        }
        impl<R: AsyncRead + Unpin> AsyncRead for $name<R> {
            fn poll_read(
                self: Pin<&mut Self>,
                cx: &mut Context<'_>,
                buffer: &mut ReadBuf<'_>,
            ) -> Poll<std::io::Result<()>> {
                let this = self.get_mut();
                if this.receive.failed || this.receive.pending() {
                    return Poll::Ready(Err(std::io::Error::new(
                        std::io::ErrorKind::InvalidData,
                        "raw read during an incomplete or failed frame",
                    )));
                }
                Pin::new(&mut this.inner).poll_read(cx, buffer)
            }
        }
    };
}
macro_rules! frame_write_impl {
    ($name:ident) => {
        impl<W: AsyncWrite + Unpin> FrameWrite for $name<W> {
            fn protocol_minor(&self) -> u16 {
                self.protocol_minor
            }
            fn enqueue_frame(&mut self, kind: MessageKind, body: &[u8]) -> Result<(), FrameError> {
                if kind.since_minor() > self.protocol_minor {
                    return Err(FrameError::UnsupportedMinor {
                        kind,
                        minor: self.protocol_minor,
                    });
                }
                self.send.enqueue(kind, body)
            }
            fn poll_flush_frame(
                self: Pin<&mut Self>,
                cx: &mut Context<'_>,
            ) -> Poll<Result<(), FrameError>> {
                let this = self.get_mut();
                this.send.poll(&mut this.inner, cx)
            }
            fn frame_pending(&self) -> bool {
                self.send.frame.is_some()
            }
        }
        impl<W: AsyncWrite + Unpin> AsyncWrite for $name<W> {
            fn poll_write(
                self: Pin<&mut Self>,
                cx: &mut Context<'_>,
                buffer: &[u8],
            ) -> Poll<std::io::Result<usize>> {
                let this = self.get_mut();
                if this.send.failed || this.send.frame.is_some() {
                    return Poll::Ready(Err(std::io::Error::new(
                        std::io::ErrorKind::InvalidData,
                        "raw write during an incomplete or failed frame",
                    )));
                }
                Pin::new(&mut this.inner).poll_write(cx, buffer)
            }
            fn poll_flush(self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<std::io::Result<()>> {
                let this = self.get_mut();
                ready!(this.send.poll(&mut this.inner, cx)).map_err(std::io::Error::other)?;
                Pin::new(&mut this.inner).poll_flush(cx)
            }
            fn poll_shutdown(
                self: Pin<&mut Self>,
                cx: &mut Context<'_>,
            ) -> Poll<std::io::Result<()>> {
                let this = self.get_mut();
                ready!(this.send.poll(&mut this.inner, cx)).map_err(std::io::Error::other)?;
                Pin::new(&mut this.inner).poll_shutdown(cx)
            }
        }
    };
}
frame_read_impl!(Framed);
frame_read_impl!(FramedRead);
frame_write_impl!(Framed);
frame_write_impl!(FramedWrite);

#[cfg(test)]
#[path = "frame_tests.rs"]
mod tests;

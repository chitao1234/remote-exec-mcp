//! Stream-owned envelope state. Waiting futures may be cancelled at any byte.

use bytes::{Buf, BufMut, Bytes};
use remote_exec_proto::message_codec::{EncodedMessage, MessageBody};
use std::collections::VecDeque;
use std::future::Future;
use std::pin::Pin;
use std::sync::{Arc, Mutex, OnceLock};
use std::task::{Context, Poll, ready};
use std::time::Duration;

use remote_exec_proto::envelope::{EnvelopeError, decode_length, encode_header};
use remote_exec_proto::generated::contract::MessageKind;
use tokio::io::{AsyncRead, AsyncWrite, ReadBuf};
use tokio::time::{Instant, Sleep};

/// A framing or stream-read failure.
#[derive(Debug, thiserror::Error)]
pub enum FrameError {
    #[error("unexpected finite input frame")]
    UnexpectedInput,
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

/// Negotiated protocol version shared by every stream on one mux link.
///
/// The version starts at the bootstrap minor and is bound once handshake
/// negotiation completes. Streams opened before and after that point all read
/// the same link-owned value.
#[derive(Clone, Default)]
pub(crate) struct ProtocolMinor(Arc<OnceLock<u16>>);

impl ProtocolMinor {
    pub(crate) fn get(&self) -> u16 {
        *self.0.get().unwrap_or(&0)
    }

    pub(crate) fn set(&self, minor: u16) -> Result<(), u16> {
        match self.0.set(minor) {
            Ok(()) => Ok(()),
            Err(attempted) => {
                let selected = self.0.get().copied().unwrap_or_default();
                if selected == attempted {
                    Ok(())
                } else {
                    Err(selected)
                }
            }
        }
    }
}

struct IdleTimeout {
    deadline: Instant,
    interval: Duration,
    timer: Pin<Box<Sleep>>,
}

impl IdleTimeout {
    fn new(deadline: Instant, interval: Duration) -> Self {
        Self {
            deadline,
            interval,
            timer: Box::pin(tokio::time::sleep_until(deadline)),
        }
    }

    fn observe<T, E: From<std::io::Error>>(
        &mut self,
        cx: &mut Context<'_>,
        progressed: bool,
        result: Poll<Result<T, E>>,
    ) -> Poll<Result<T, E>> {
        if progressed {
            self.deadline = Instant::now() + self.interval;
        }
        while result.is_pending() && self.timer.as_mut().poll(cx).is_ready() {
            if Instant::now() >= self.deadline {
                return Poll::Ready(Err(std::io::Error::new(
                    std::io::ErrorKind::TimedOut,
                    "stream stalled",
                )
                .into()));
            }
            // Re-arm only when the previous deadline fires. Small reads/writes
            // are frequent and keep the existing timer registered.
            self.timer.as_mut().reset(self.deadline);
        }
        result
    }
}

/// A bounded piece of RawData, or one complete metadata message.
pub struct FramePiece {
    pub kind: MessageKind,
    pub body_bytes: usize,
    pub body: Vec<u8>,
    pub first: bool,
    pub end: bool,
}

/// A stream whose partial frame receive state outlives the waiting future.
pub trait FrameRead: Unpin {
    /// Apply a route's known RawData length limit before reading its body.
    fn set_raw_data_limit(&mut self, max_bytes: u64);
    fn protocol_minor(&self) -> u16 {
        0
    }
    fn poll_frame(
        self: Pin<&mut Self>,
        cx: &mut Context<'_>,
    ) -> Poll<Result<(MessageKind, Vec<u8>), FrameError>>;
    fn poll_frame_piece(
        self: Pin<&mut Self>,
        cx: &mut Context<'_>,
    ) -> Poll<Result<FramePiece, FrameError>> {
        self.poll_frame(cx).map(|result| {
            result.map(|(kind, body)| FramePiece {
                kind,
                body_bytes: body.len(),
                body,
                first: true,
                end: true,
            })
        })
    }
}

/// A stream whose queued frame and short-write offset outlive waiting futures.
pub trait FrameWrite: Unpin {
    fn protocol_minor(&self) -> u16 {
        0
    }
    /// Enqueue exactly once. A cancelled flush must be resumed with `flush_frame`.
    fn enqueue_frame(&mut self, kind: MessageKind, body: &[u8]) -> Result<(), FrameError> {
        self.enqueue_owned_frame(kind, &mut MessageBody::new(Bytes::copy_from_slice(body)))
    }
    /// Admission errors leave the caller's payload untouched.
    fn enqueue_owned_frame(
        &mut self,
        kind: MessageKind,
        body: &mut MessageBody,
    ) -> Result<(), FrameError>;
    fn enqueue_encoded(&mut self, message: EncodedMessage) -> Result<(), FrameError> {
        let (kind, body) = message.into_parts();
        self.enqueue_owned_frame(kind, &mut MessageBody::new(body))
    }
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

/// Read metadata atomically and RawData in at most 64 KiB owned pieces.
/// Partial envelope/body state stays with the stream when this waiter is dropped.
pub async fn read_frame_piece<R: FrameRead + ?Sized>(
    reader: &mut R,
) -> Result<FramePiece, FrameError> {
    std::future::poll_fn(|cx| Pin::new(&mut *reader).poll_frame_piece(cx)).await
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

pub async fn write_owned_frame<W: FrameWrite + ?Sized>(
    writer: &mut W,
    kind: MessageKind,
    mut body: MessageBody,
) -> Result<(), FrameError> {
    writer.enqueue_owned_frame(kind, &mut body)?;
    flush_frame(writer).await
}

/// Write a typed message using this stream's negotiated protocol minor.
pub async fn write_message<M: remote_exec_proto::generated::messages::TlvMessage>(
    writer: &mut (impl FrameWrite + ?Sized),
    value: &M::Payload,
) -> Result<(), FrameError> {
    let message = remote_exec_proto::message_codec::encode::<M>(value, writer.protocol_minor())
        .map_err(|error| {
            FrameError::Io(std::io::Error::new(std::io::ErrorKind::InvalidData, error))
        })?;
    write_encoded(writer, message).await
}

pub async fn write_encoded(
    writer: &mut (impl FrameWrite + ?Sized),
    message: impl Into<remote_exec_proto::message_codec::OwnedMessage>,
) -> Result<(), FrameError> {
    let mut message = message.into();
    writer.enqueue_owned_frame(message.kind(), message.body_mut())?;
    flush_frame(writer).await
}

#[cfg(test)]
std::thread_local! {
    static TEST_MESSAGE_MINOR: std::cell::Cell<Option<(MessageKind, u16)>> = const { std::cell::Cell::new(None) };
}

fn check_message_minor(kind: MessageKind, minor: u16) -> Result<(), FrameError> {
    let since = kind.since_minor();
    #[cfg(test)]
    let since = TEST_MESSAGE_MINOR.with(|fixture| match fixture.get() {
        Some((fixture_kind, fixture_minor)) if fixture_kind == kind => fixture_minor,
        _ => since,
    });
    if since > minor {
        return Err(FrameError::UnsupportedMinor { kind, minor });
    }
    Ok(())
}

#[derive(Default)]
struct ReceiveState {
    prefix: [u8; 10],
    prefix_len: usize,
    body: Vec<u8>,
    received: usize,
    length: Option<usize>,
    kind: Option<MessageKind>,
    failed: bool,
    raw_data_limit: Option<u64>,
    idle: Option<IdleTimeout>,
}

impl ReceiveState {
    fn pending(&self) -> bool {
        self.prefix_len != 0
    }

    fn poll<R: AsyncRead + Unpin>(
        &mut self,
        io: &mut R,
        cx: &mut Context<'_>,
        minor: u16,
        pieces: bool,
    ) -> Poll<Result<FramePiece, FrameError>> {
        if self.failed {
            return Poll::Ready(Err(FrameError::Unusable));
        }
        // Once a RawData prefix has been delivered in pieces, a complete-frame
        // read cannot reconstruct the consumed bytes. Reject that API switch
        // instead of labelling a remaining suffix as a whole message.
        if !pieces && self.received > self.body.len() {
            self.failed = true;
            return Poll::Ready(Err(FrameError::Unusable));
        }
        let before = (self.prefix_len, self.kind, self.received);
        let mut result = self.poll_inner(io, cx, minor, pieces);
        if let Some(idle) = &mut self.idle {
            let progressed = matches!(&result, Poll::Ready(Ok(_)))
                || before != (self.prefix_len, self.kind, self.received);
            result = idle.observe(cx, progressed, result);
        }
        if matches!(result, Poll::Ready(Err(_))) {
            self.failed = true;
        }
        result
    }

    fn poll_inner<R: AsyncRead + Unpin>(
        &mut self,
        io: &mut R,
        cx: &mut Context<'_>,
        minor: u16,
        pieces: bool,
    ) -> Poll<Result<FramePiece, FrameError>> {
        let mut budget = 64;
        let mut bytes_budget = 256 * 1024;
        while self.length.is_none() {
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
                Ok((length, _)) => {
                    self.length = Some(length);
                }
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
        if self.kind.is_none() {
            let mut kind = [0u8; 1];
            let mut buffer = ReadBuf::new(&mut kind);
            ready!(Pin::new(&mut *io).poll_read(cx, &mut buffer))?;
            if buffer.filled().is_empty() {
                return Poll::Ready(Err(FrameError::Truncated));
            }
            self.kind = Some(MessageKind::from_id(kind[0]).ok_or(FrameError::InvalidKind)?);
            let kind = self.kind.unwrap();
            check_message_minor(kind, minor)?;
            let length = self.length.unwrap();
            if length as u64 > kind.max_envelope_bytes() {
                return Poll::Ready(Err(FrameError::TooLarge));
            }
        }
        let delivered = self.received - self.body.len();
        let body_bytes = self.length.unwrap() - 1;
        if self.kind == Some(MessageKind::RawData)
            && self
                .raw_data_limit
                .is_some_and(|limit| body_bytes as u64 > limit)
        {
            return Poll::Ready(Err(FrameError::TooLarge));
        }
        let remaining = self.length.unwrap() - 1 - delivered;
        let count = if pieces && self.kind == Some(MessageKind::RawData) {
            remaining.min(64 * 1024)
        } else {
            remaining
        };
        while self.body.len() < count {
            if budget == 0 || bytes_budget == 0 {
                cx.waker().wake_by_ref();
                return Poll::Pending;
            }
            budget -= 1;
            let wanted = (count - self.body.len()).min(bytes_budget).min(64 * 1024);
            if self.body.len() == self.body.capacity() {
                self.body.reserve(wanted);
            }
            let mut buffer = (&mut self.body).limit(wanted);
            let received = ready!(tokio_util::io::poll_read_buf(
                Pin::new(&mut *io),
                cx,
                &mut buffer,
            ))?;
            if received == 0 {
                return Poll::Ready(Err(FrameError::Truncated));
            }
            self.received += received;
            bytes_budget -= received;
        }
        let kind = self.kind.expect("read message kind");
        let body = std::mem::take(&mut self.body);
        let end = self.received == self.length.unwrap() - 1;
        if end {
            self.kind = None;
            self.prefix_len = 0;
            self.received = 0;
            self.length = None;
        }
        Poll::Ready(Ok(FramePiece {
            kind,
            body_bytes,
            body,
            first: delivered == 0,
            end,
        }))
    }
}

type OwnedWriter<W> =
    fn(&mut W, &mut Context<'_>, &mut VecDeque<Bytes>, usize) -> Poll<std::io::Result<usize>>;

fn write_borrowed<W: AsyncWrite + Unpin>(
    writer: &mut W,
    cx: &mut Context<'_>,
    chunks: &mut VecDeque<Bytes>,
    limit: usize,
) -> Poll<std::io::Result<usize>> {
    let chunk = chunks.front_mut().expect("nonempty frame");
    let count = ready!(Pin::new(writer).poll_write(cx, &chunk[..chunk.len().min(limit)]))?;
    chunk.advance(count);
    if chunk.is_empty() {
        chunks.pop_front();
    }
    Poll::Ready(Ok(count))
}

#[derive(Default)]
enum SendState {
    #[default]
    Idle,
    Pending {
        chunks: VecDeque<Bytes>,
        bytes: usize,
    },
    Failed,
}

impl SendState {
    fn pending(&self) -> bool {
        matches!(self, Self::Pending { .. })
    }
    fn failed(&self) -> bool {
        matches!(self, Self::Failed)
    }
    fn enqueue(&mut self, kind: MessageKind, body: &mut MessageBody) -> Result<(), FrameError> {
        match self {
            Self::Failed => return Err(FrameError::Unusable),
            Self::Pending { .. } => return Err(FrameError::WritePending),
            Self::Idle => {}
        }
        let body_bytes = body.len();
        let prefix = encode_header(kind, body_bytes).map_err(FrameError::Encode)?;
        let bytes = prefix.len() + body_bytes;
        let mut chunks = std::mem::take(body).into_chunks();
        chunks.push_front(prefix.into());
        *self = Self::Pending { chunks, bytes };
        Ok(())
    }
    fn poll<W: AsyncWrite + Unpin>(
        &mut self,
        io: &mut W,
        write_owned: OwnedWriter<W>,
        cx: &mut Context<'_>,
        idle: &mut Option<IdleTimeout>,
    ) -> Poll<Result<(), FrameError>> {
        let mut progressed = false;
        let mut result = self.poll_inner(io, write_owned, cx, &mut progressed);
        if let Some(idle) = idle {
            result = idle.observe(cx, progressed, result);
        }
        if matches!(result, Poll::Ready(Err(_))) {
            *self = Self::Failed;
        }
        result
    }
    fn poll_inner<W: AsyncWrite + Unpin>(
        &mut self,
        io: &mut W,
        write_owned: OwnedWriter<W>,
        cx: &mut Context<'_>,
        progressed: &mut bool,
    ) -> Poll<Result<(), FrameError>> {
        let (chunks, bytes) = match self {
            Self::Idle => return Poll::Ready(Ok(())),
            Self::Failed => return Poll::Ready(Err(FrameError::Unusable)),
            Self::Pending { chunks, bytes } => (chunks, bytes),
        };
        let mut budget = 64;
        let mut byte_budget = 256 * 1024;
        while !chunks.is_empty() {
            if budget == 0 || byte_budget == 0 {
                cx.waker().wake_by_ref();
                return Poll::Pending;
            }
            budget -= 1;
            let written = ready!(write_owned(io, cx, chunks, byte_budget))?;
            if written == 0 {
                return Poll::Ready(Err(
                    std::io::Error::from(std::io::ErrorKind::WriteZero).into()
                ));
            }
            *progressed = true;
            *bytes -= written;
            byte_budget -= written;
        }
        ready!(Pin::new(io).poll_flush(cx))?;
        *self = Self::Idle;
        Poll::Ready(Ok(()))
    }
}

// Like Tokio's I/O split, these halves share one short synchronous I/O lock.
// Keeping the owned-write operation with the transport avoids reverting to
// AsyncWrite's borrowed-buffer copy after a stream is split.
pub struct FrameReadHalf<S>(Arc<Mutex<S>>);
pub struct FrameWriteHalf<S> {
    inner: Arc<Mutex<S>>,
    owned_writer: OwnedWriter<S>,
}
impl<S: AsyncRead + Unpin> AsyncRead for FrameReadHalf<S> {
    fn poll_read(
        self: Pin<&mut Self>,
        cx: &mut Context<'_>,
        buf: &mut ReadBuf<'_>,
    ) -> Poll<std::io::Result<()>> {
        Pin::new(&mut *self.0.lock().unwrap_or_else(|p| p.into_inner())).poll_read(cx, buf)
    }
}
impl<S: AsyncWrite + Unpin> AsyncWrite for FrameWriteHalf<S> {
    fn poll_write(
        self: Pin<&mut Self>,
        cx: &mut Context<'_>,
        bytes: &[u8],
    ) -> Poll<std::io::Result<usize>> {
        Pin::new(&mut *self.inner.lock().unwrap_or_else(|p| p.into_inner())).poll_write(cx, bytes)
    }
    fn poll_flush(self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<std::io::Result<()>> {
        Pin::new(&mut *self.inner.lock().unwrap_or_else(|p| p.into_inner())).poll_flush(cx)
    }
    fn poll_shutdown(self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<std::io::Result<()>> {
        Pin::new(&mut *self.inner.lock().unwrap_or_else(|p| p.into_inner())).poll_shutdown(cx)
    }
}
fn write_half_owned<S: AsyncWrite + Unpin>(
    half: &mut FrameWriteHalf<S>,
    cx: &mut Context<'_>,
    chunks: &mut VecDeque<Bytes>,
    limit: usize,
) -> Poll<std::io::Result<usize>> {
    (half.owned_writer)(
        &mut *half.inner.lock().unwrap_or_else(|p| p.into_inner()),
        cx,
        chunks,
        limit,
    )
}

/// A framed stream that may switch to raw byte forwarding at frame boundaries.
pub struct Framed<S> {
    protocol_minor: ProtocolMinor,
    inner: S,
    receive: ReceiveState,
    send: SendState,
    write_idle: Option<IdleTimeout>,
    owned_writer: OwnedWriter<S>,
}
pub struct FramedRead<R> {
    protocol_minor: ProtocolMinor,
    inner: R,
    receive: ReceiveState,
}
pub struct FramedWrite<W> {
    protocol_minor: ProtocolMinor,
    inner: W,
    send: SendState,
    write_idle: Option<IdleTimeout>,
    owned_writer: OwnedWriter<W>,
}

impl<S: AsyncWrite + Unpin> Framed<S> {
    // Before Hello/Welcome completes, only baseline bootstrap messages exist.
    pub fn new(inner: S) -> Self {
        Self {
            protocol_minor: ProtocolMinor::default(),
            inner,
            receive: ReceiveState::default(),
            send: SendState::default(),
            write_idle: None,
            owned_writer: write_borrowed,
        }
    }

    pub(crate) fn with_owned_writer(mut self, writer: OwnedWriter<S>) -> Self {
        self.owned_writer = writer;
        self
    }
}
impl<S> Framed<S> {
    /// Bind the immutable connection minor while admitting a newly created stream.
    pub fn with_protocol_minor(self, minor: u16) -> Self {
        self.protocol_minor
            .set(minor)
            .expect("framed protocol minor was already bound differently");
        self
    }

    pub fn protocol_minor(&self) -> u16 {
        self.protocol_minor.get()
    }

    /// Bytes still owned by the frame writer and waiting for transport admission.
    pub fn pending_write_bytes(&self) -> usize {
        match &self.send {
            SendState::Pending { bytes, .. } => *bytes,
            _ => 0,
        }
    }

    /// Append a metadata frame and its RawData frame as one ordered unit.
    /// Callers bound the queue using `pending_write_bytes` before reading data.
    pub fn append_data_message(
        &mut self,
        message: EncodedMessage,
        data: Bytes,
    ) -> Result<(), FrameError> {
        check_message_minor(message.kind(), self.protocol_minor())?;
        check_message_minor(MessageKind::RawData, self.protocol_minor())?;
        let mut prefix = remote_exec_proto::envelope::encode_frame(message.kind(), message.body())
            .map_err(FrameError::Encode)?;
        prefix.extend(encode_header(MessageKind::RawData, data.len()).map_err(FrameError::Encode)?);
        if matches!(self.send, SendState::Idle) {
            self.send = SendState::Pending {
                chunks: VecDeque::new(),
                bytes: 0,
            };
        }
        let SendState::Pending { chunks, bytes } = &mut self.send else {
            return Err(FrameError::Unusable);
        };
        *bytes += prefix.len() + data.len();
        chunks.push_back(prefix.into());
        if !data.is_empty() {
            chunks.push_back(data);
        }
        Ok(())
    }

    pub(crate) fn with_protocol_minor_context(mut self, minor: ProtocolMinor) -> Self {
        self.protocol_minor = minor;
        self
    }

    /// Inspect transport lifecycle without consuming or replacing frame state.
    pub fn get_ref(&self) -> &S {
        &self.inner
    }
}
impl<R> FramedRead<R> {
    pub fn new(inner: R) -> Self {
        Self {
            protocol_minor: ProtocolMinor::default(),
            inner,
            receive: ReceiveState::default(),
        }
    }
}
impl<S> Framed<S> {
    /// Use a request deadline for the first response byte, then an idle timer.
    pub fn set_read_idle_timeout(&mut self, first_byte: Instant, interval: Duration) {
        self.receive.idle = Some(IdleTimeout::new(first_byte, interval));
    }

    pub fn read_deadline(&self) -> Instant {
        self.receive
            .idle
            .as_ref()
            .expect("read idle timer")
            .deadline
    }
}

macro_rules! write_idle_methods {
    ($name:ident) => {
        impl<S> $name<S> {
            pub fn set_write_idle_timeout(&mut self, interval: Duration) {
                self.write_idle = Some(IdleTimeout::new(Instant::now() + interval, interval));
            }

            pub fn write_deadline(&self) -> Instant {
                self.write_idle.as_ref().expect("write idle timer").deadline
            }
        }
    };
}
write_idle_methods!(Framed);
write_idle_methods!(FramedWrite);

impl<W: AsyncWrite + Unpin> FramedWrite<W> {
    pub fn new(inner: W) -> Self {
        Self {
            protocol_minor: ProtocolMinor::default(),
            inner,
            send: SendState::default(),
            write_idle: None,
            owned_writer: write_borrowed,
        }
    }
}

impl<S: AsyncRead + AsyncWrite + Unpin> Framed<S> {
    pub fn into_split(self) -> (FramedRead<FrameReadHalf<S>>, FramedWrite<FrameWriteHalf<S>>) {
        let inner = Arc::new(Mutex::new(self.inner));
        let reader = FrameReadHalf(inner.clone());
        let writer = FrameWriteHalf {
            inner,
            owned_writer: self.owned_writer,
        };
        (
            FramedRead {
                protocol_minor: self.protocol_minor.clone(),
                inner: reader,
                receive: self.receive,
            },
            FramedWrite {
                protocol_minor: self.protocol_minor,
                inner: writer,
                send: self.send,
                write_idle: self.write_idle,
                owned_writer: write_half_owned,
            },
        )
    }
}

macro_rules! frame_read_impl {
    ($name:ident) => {
        impl<R: AsyncRead + Unpin> FrameRead for $name<R> {
            fn set_raw_data_limit(&mut self, max_bytes: u64) {
                self.receive.raw_data_limit = Some(max_bytes);
            }
            fn protocol_minor(&self) -> u16 {
                self.protocol_minor.get()
            }
            fn poll_frame(
                self: Pin<&mut Self>,
                cx: &mut Context<'_>,
            ) -> Poll<Result<(MessageKind, Vec<u8>), FrameError>> {
                let this = self.get_mut();
                let minor = this.protocol_minor.get();
                let FramePiece {
                    kind, body, end, ..
                } = ready!(this.receive.poll(&mut this.inner, cx, minor, false))?;
                if !end {
                    return Poll::Ready(Err(FrameError::Unusable));
                }
                if let Err(error) = check_message_minor(kind, minor) {
                    this.receive.failed = true;
                    return Poll::Ready(Err(error));
                }
                Poll::Ready(Ok((kind, body)))
            }
            fn poll_frame_piece(
                self: Pin<&mut Self>,
                cx: &mut Context<'_>,
            ) -> Poll<Result<FramePiece, FrameError>> {
                let this = self.get_mut();
                let minor = this.protocol_minor.get();
                this.receive.poll(&mut this.inner, cx, minor, true)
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
                self.protocol_minor.get()
            }
            fn enqueue_owned_frame(
                &mut self,
                kind: MessageKind,
                body: &mut MessageBody,
            ) -> Result<(), FrameError> {
                check_message_minor(kind, self.protocol_minor.get())?;
                self.send.enqueue(kind, body)
            }
            fn poll_flush_frame(
                self: Pin<&mut Self>,
                cx: &mut Context<'_>,
            ) -> Poll<Result<(), FrameError>> {
                let this = self.get_mut();
                this.send
                    .poll(&mut this.inner, this.owned_writer, cx, &mut this.write_idle)
            }
            fn frame_pending(&self) -> bool {
                self.send.pending()
            }
        }
        impl<W: AsyncWrite + Unpin> AsyncWrite for $name<W> {
            fn poll_write(
                self: Pin<&mut Self>,
                cx: &mut Context<'_>,
                buffer: &[u8],
            ) -> Poll<std::io::Result<usize>> {
                let this = self.get_mut();
                if this.send.failed() || this.send.pending() {
                    return Poll::Ready(Err(std::io::Error::new(
                        std::io::ErrorKind::InvalidData,
                        "raw write during an incomplete or failed frame",
                    )));
                }
                Pin::new(&mut this.inner).poll_write(cx, buffer)
            }
            fn poll_flush(self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<std::io::Result<()>> {
                let this = self.get_mut();
                ready!(this.send.poll(
                    &mut this.inner,
                    this.owned_writer,
                    cx,
                    &mut this.write_idle
                ))
                .map_err(std::io::Error::other)?;
                Pin::new(&mut this.inner).poll_flush(cx)
            }
            fn poll_shutdown(
                self: Pin<&mut Self>,
                cx: &mut Context<'_>,
            ) -> Poll<std::io::Result<()>> {
                let this = self.get_mut();
                ready!(this.send.poll(
                    &mut this.inner,
                    this.owned_writer,
                    cx,
                    &mut this.write_idle
                ))
                .map_err(std::io::Error::other)?;
                let result = Pin::new(&mut this.inner).poll_shutdown(cx);
                match &mut this.write_idle {
                    Some(idle) => idle.observe(cx, false, result),
                    None => result,
                }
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

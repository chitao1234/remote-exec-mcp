//! Broker client for the local endpoint's transcript sink.

use remote_exec_proto::generated::messages::message as msg;
use remote_exec_proto::message_codec;
use std::collections::VecDeque;
use std::future::Future;
use std::task::Poll;
use std::time::Duration;

use remote_exec_mux::{FrameError, FrameWrite, MuxStream, read_frame, write_message};
use remote_exec_proto::generated::contract::MessageKind;
use remote_exec_proto::id_tlv::extensions::ExtensionValue;
use remote_exec_proto::rpc::RpcErrorCode;
use remote_exec_proto::wire_contract::{
    GapInfo, TranscriptAppendHeader, TranscriptOpenMode, TranscriptOpenResult, TranscriptRead,
    TranscriptReadResult, TranscriptSeal,
};
use tokio::sync::{mpsc, oneshot};

use crate::daemon_client::DaemonIdentityDirectory;

pub(crate) const SINK_QUEUE: usize = 32;

type SinkReadResult = anyhow::Result<(TranscriptReadResult, Vec<u8>)>;
type SinkReadReply = oneshot::Sender<SinkReadResult>;

fn sink_failure(code: RpcErrorCode, phase: &str, reason: &str) -> remote_exec_proto::error::Error {
    remote_exec_proto::error::Error::new(code, "")
        .with_operation("transcript_sink")
        .with_extension("side", ExtensionValue::string("local"))
        .with_extension("phase", ExtensionValue::string(phase))
        .with_extension("reason", ExtensionValue::string(reason))
}

fn sink_frame_failure(phase: &str, error: FrameError) -> anyhow::Error {
    crate::error_context::frame_failure(
        crate::error_context::TransportFailureContext {
            operation: "transcript_sink",
            side: "local",
            phase,
            frame_io_endpoint: Some("local"),
        },
        error,
    )
    .into()
}

fn sink_client_failure(
    error: crate::daemon_client::DaemonClientError,
    phase: &str,
) -> anyhow::Error {
    crate::error_context::daemon_client_failure(
        crate::error_context::TransportFailureContext {
            operation: "transcript_sink",
            side: "local",
            phase,
            frame_io_endpoint: None,
        },
        error,
    )
    .into()
}

fn sink_protocol_failure(phase: &str, reason: &str, kind: MessageKind) -> anyhow::Error {
    sink_failure(RpcErrorCode::BadRequest, phase, reason)
        .with_extension("frame", ExtensionValue::string(kind.name()))
        .into()
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub(crate) struct TranscriptLocation {
    pub path: String,
    pub received_offset: u64,
    pub total_bytes: u64,
    pub earliest_offset: u64,
    pub seal: Option<TranscriptSeal>,
    pub gaps: Option<Vec<GapInfo>>,
}

#[derive(Clone)]
pub(crate) struct RemoteTranscriptSink {
    requests: mpsc::Sender<SinkRequest>,
    request_timeout: Duration,
}

pub(crate) struct PendingTranscriptAppend {
    response: oneshot::Receiver<anyhow::Result<TranscriptLocation>>,
    deadline: tokio::time::Instant,
}

impl PendingTranscriptAppend {
    pub(crate) async fn wait(&mut self) -> anyhow::Result<TranscriptLocation> {
        tokio::time::timeout_at(self.deadline, &mut self.response)
            .await
            .map_err(|_| sink_failure(RpcErrorCode::RequestTimeout, "append_wait", "timeout"))?
            .map_err(|_| sink_failure(RpcErrorCode::Internal, "append_wait", "sink_closed"))?
    }
}

enum SinkRequest {
    Open {
        mode: TranscriptOpenMode,
        from_offset: u64,
        reply: oneshot::Sender<anyhow::Result<TranscriptLocation>>,
    },
    Append {
        from_offset: u64,
        bytes: bytes::Bytes,
        reply: oneshot::Sender<anyhow::Result<TranscriptLocation>>,
    },
    Gap {
        gap: GapInfo,
        reply: oneshot::Sender<anyhow::Result<TranscriptLocation>>,
    },
    Read {
        from_offset: u64,
        max_bytes: u64,
        reply: SinkReadReply,
    },
    Seal {
        seal: TranscriptSeal,
        reply: oneshot::Sender<anyhow::Result<TranscriptLocation>>,
    },
}

impl RemoteTranscriptSink {
    /// The exec owner runs and joins the returned manager future.
    pub(crate) fn start(
        directory: DaemonIdentityDirectory,
        daemon_id: String,
        request_timeout: Duration,
        public_session_id: String,
        gaps_from_offset: u64,
    ) -> (Self, impl Future<Output = ()> + Send + 'static) {
        let (requests, receiver) = mpsc::channel(SINK_QUEUE);
        (
            Self {
                requests,
                request_timeout,
            },
            run(
                receiver,
                directory,
                daemon_id,
                public_session_id,
                gaps_from_offset,
            ),
        )
    }

    // One deadline covers queue admission, stream setup, retries and the full
    // response. Dropping the waiter closes its reply so the manager resets any
    // partially used stream instead of reusing an ambiguous frame boundary.
    async fn request<T>(
        &self,
        make_request: impl FnOnce(oneshot::Sender<anyhow::Result<T>>) -> SinkRequest,
    ) -> anyhow::Result<T> {
        let (reply, response) = oneshot::channel();
        tokio::time::timeout(self.request_timeout, async {
            self.requests
                .send(make_request(reply))
                .await
                .map_err(|_| sink_failure(RpcErrorCode::Internal, "queue", "sink_closed"))?;
            response
                .await
                .map_err(|_| sink_failure(RpcErrorCode::Internal, "response", "sink_closed"))?
        })
        .await
        .map_err(|_| sink_failure(RpcErrorCode::RequestTimeout, "request", "timeout"))?
    }

    pub(crate) async fn open(&self) -> anyhow::Result<TranscriptLocation> {
        self.open_with_mode(false).await
    }

    pub(crate) async fn open_with_mode(
        &self,
        create_new: bool,
    ) -> anyhow::Result<TranscriptLocation> {
        self.open_at(
            if create_new {
                TranscriptOpenMode::CreateNew
            } else {
                TranscriptOpenMode::Resume
            },
            0,
        )
        .await
    }
    pub(crate) async fn continue_from(
        &self,
        from_offset: u64,
    ) -> anyhow::Result<TranscriptLocation> {
        self.open_at(TranscriptOpenMode::Continue, from_offset)
            .await
    }
    async fn open_at(
        &self,
        mode: TranscriptOpenMode,
        from_offset: u64,
    ) -> anyhow::Result<TranscriptLocation> {
        self.request(|reply| SinkRequest::Open {
            mode,
            from_offset,
            reply,
        })
        .await
    }

    pub(crate) async fn append(
        &self,
        from_offset: u64,
        bytes: &[u8],
    ) -> anyhow::Result<TranscriptLocation> {
        self.queue_append(from_offset, bytes::Bytes::copy_from_slice(bytes))
            .await?
            .wait()
            .await
    }

    pub(crate) async fn queue_append(
        &self,
        from_offset: u64,
        bytes: bytes::Bytes,
    ) -> anyhow::Result<PendingTranscriptAppend> {
        let (reply, response) = oneshot::channel();
        let deadline = tokio::time::Instant::now() + self.request_timeout;
        tokio::time::timeout_at(
            deadline,
            self.requests.send(SinkRequest::Append {
                from_offset,
                bytes,
                reply,
            }),
        )
        .await
        .map_err(|_| sink_failure(RpcErrorCode::RequestTimeout, "append_queue", "timeout"))?
        .map_err(|_| sink_failure(RpcErrorCode::Internal, "append_queue", "sink_closed"))?;
        Ok(PendingTranscriptAppend { response, deadline })
    }

    pub(crate) async fn record_gap(&self, gap: GapInfo) -> anyhow::Result<TranscriptLocation> {
        self.request(|reply| SinkRequest::Gap { gap, reply }).await
    }

    pub(crate) async fn read(&self, from_offset: u64, max_bytes: u64) -> SinkReadResult {
        self.request(|reply| SinkRequest::Read {
            from_offset,
            max_bytes,
            reply,
        })
        .await
    }

    pub(crate) async fn seal(&self, seal: TranscriptSeal) -> anyhow::Result<TranscriptLocation> {
        self.request(|reply| SinkRequest::Seal { seal, reply })
            .await
    }
}

struct Manager {
    directory: DaemonIdentityDirectory,
    daemon_id: String,
    public_session_id: String,
    abort: Option<remote_exec_mux::StreamAbortGuard>,
    stream: Option<MuxStream>,
    location: Option<TranscriptLocation>,
    gaps_from_offset: Option<u64>,
}

async fn run(
    mut requests: mpsc::Receiver<SinkRequest>,
    directory: DaemonIdentityDirectory,
    daemon_id: String,
    public_session_id: String,
    gaps_from_offset: u64,
) {
    let mut manager = Manager {
        directory,
        daemon_id,
        public_session_id,
        stream: None,
        abort: None,
        location: None,
        gaps_from_offset: Some(gaps_from_offset),
    };
    let mut deferred = None;
    while let Some(request) = match deferred.take() {
        Some(request) => Some(request),
        None => requests.recv().await,
    } {
        match request {
            SinkRequest::Open {
                mode,
                from_offset,
                mut reply,
            } => {
                let result =
                    serve_request(&mut reply, open_with_mode(&mut manager, mode, from_offset))
                        .await;
                manager.complete(reply, result);
            }
            request @ SinkRequest::Append { .. } => {
                deferred = append_pipeline(&mut manager, &mut requests, request).await;
            }
            SinkRequest::Gap { gap, mut reply } => {
                let result = serve_request(&mut reply, record_gap(&mut manager, &gap)).await;
                manager.complete(reply, result);
            }
            SinkRequest::Read {
                from_offset,
                max_bytes,
                mut reply,
            } => {
                let result =
                    serve_request(&mut reply, read(&mut manager, from_offset, max_bytes)).await;
                manager.complete(reply, result);
            }
            SinkRequest::Seal { seal, mut reply } => {
                let result = serve_request(&mut reply, seal_archive(&mut manager, seal)).await;
                manager.complete(reply, result);
            }
        }
    }
}

impl Manager {
    fn complete<T>(
        &mut self,
        reply: oneshot::Sender<anyhow::Result<T>>,
        result: Option<anyhow::Result<T>>,
    ) {
        if !matches!(result, Some(Ok(_))) {
            // A timed-out or cancelled request can leave a partial response.
            // Drop resets this business stream; the next request opens a new one.
            self.abort = None;
            self.stream = None;
            self.location = None;
        }
        if let Some(result) = result {
            let _ = reply.send(result);
        }
    }
}

async fn serve_request<T>(
    reply: &mut oneshot::Sender<anyhow::Result<T>>,
    operation: impl Future<Output = anyhow::Result<T>>,
) -> Option<anyhow::Result<T>> {
    tokio::select! {
        biased;
        _ = reply.closed() => None,
        result = operation => Some(result),
    }
}

async fn seal_archive(
    manager: &mut Manager,
    seal: TranscriptSeal,
) -> anyhow::Result<TranscriptLocation> {
    open_with_mode(manager, TranscriptOpenMode::Continue, seal.captured_through).await?;
    let stream = manager.stream.as_mut().unwrap();
    let minor = stream.protocol_minor();
    write_message::<msg::TranscriptSeal>(stream, &seal)
        .await
        .map_err(|error| sink_frame_failure("seal_write", error))?;
    let (kind, body) = read_frame(stream)
        .await
        .map_err(|error| sink_frame_failure("seal_read", error))?;
    if kind == MessageKind::Error {
        let error: remote_exec_proto::wire_contract::ErrorReply =
            message_codec::decode::<msg::Error>(&body, minor).map_err(|_| {
                sink_failure(RpcErrorCode::Internal, "seal_read", "invalid_error_frame")
            })?;
        return Err(remote_exec_mux::wire_to_domain(&error).into());
    }
    if kind != MessageKind::TranscriptSealed {
        return Err(sink_protocol_failure(
            "seal_read",
            "unexpected_response",
            kind,
        ));
    }
    let sealed = message_codec::decode::<msg::TranscriptSealed>(&body, minor)
        .map_err(|_| sink_failure(RpcErrorCode::Internal, "seal_read", "invalid_response"))?;
    let location = manager.location.as_mut().unwrap();
    location.earliest_offset = sealed.earliest_offset;
    location.seal = Some(seal);
    Ok(location.clone())
}

async fn record_gap(manager: &mut Manager, gap: &GapInfo) -> anyhow::Result<TranscriptLocation> {
    open_with_mode(manager, TranscriptOpenMode::Continue, gap.from_offset).await?;
    let stream = manager
        .stream
        .as_mut()
        .ok_or_else(|| anyhow::anyhow!("transcript sink stream is missing"))?;
    let minor = stream.protocol_minor();
    write_message::<msg::ExecGap>(stream, gap)
        .await
        .map_err(|error| sink_frame_failure("gap_write", error))?;
    let (kind, body) = read_frame(stream)
        .await
        .map_err(|error| sink_frame_failure("gap_read", error))?;
    let ack = match kind {
        MessageKind::TranscriptAck => message_codec::decode::<msg::TranscriptAck>(&body, minor)
            .map_err(|_| sink_failure(RpcErrorCode::Internal, "gap_read", "invalid_ack"))?,
        MessageKind::Error => {
            let error: remote_exec_proto::wire_contract::ErrorReply = message_codec::decode::<
                msg::Error,
            >(&body, minor)
            .map_err(|_| sink_failure(RpcErrorCode::Internal, "gap_read", "invalid_error_frame"))?;
            return Err(remote_exec_mux::wire_to_domain(&error).into());
        }
        other => {
            return Err(sink_protocol_failure(
                "gap_read",
                "unexpected_response",
                other,
            ));
        }
    };
    let through = ack.through_offset;
    if through < gap.to_offset {
        return Err(
            sink_failure(RpcErrorCode::BadRequest, "gap_read", "ack_before_gap_end").into(),
        );
    }
    let location = manager.location.as_mut().unwrap();
    location.received_offset = through;
    location.earliest_offset = location.earliest_offset.max(ack.earliest_offset);
    location.total_bytes = location.total_bytes.max(through);
    Ok(location.clone())
}

async fn read(manager: &mut Manager, from_offset: u64, max_bytes: u64) -> SinkReadResult {
    let mut last_error = anyhow::anyhow!("transcript sink request failed");
    for attempt in 0..2 {
        ensure_open(manager).await?;
        let result = read_once(manager, from_offset, max_bytes).await;
        match result {
            Ok(result) => return Ok(result),
            Err(error) => {
                last_error = error;
                manager.abort = None;
                manager.stream = None;
                manager.location = None;
                if attempt == 1 {
                    break;
                }
            }
        }
    }
    Err(last_error)
}

async fn read_once(manager: &mut Manager, from_offset: u64, max_bytes: u64) -> SinkReadResult {
    let stream = manager
        .stream
        .as_mut()
        .ok_or_else(|| anyhow::anyhow!("transcript sink stream is missing"))?;
    let minor = stream.protocol_minor();
    write_message::<msg::TranscriptRead>(
        stream,
        &TranscriptRead {
            from_offset,
            max_bytes,
        },
    )
    .await
    .map_err(|error| sink_frame_failure("read_write", error))?;
    let (kind, body) = read_frame(stream)
        .await
        .map_err(|error| sink_frame_failure("read_header", error))?;
    match kind {
        MessageKind::TranscriptReadResult => {
            let result: TranscriptReadResult =
                message_codec::decode::<msg::TranscriptReadResult>(&body, minor).map_err(|_| {
                    sink_failure(RpcErrorCode::Internal, "read_header", "invalid_response")
                })?;
            if result.length > max_bytes {
                return Err(sink_failure(
                    RpcErrorCode::BadRequest,
                    "read_header",
                    "response_over_limit",
                )
                .into());
            }
            let (kind, bytes) = read_frame(stream)
                .await
                .map_err(|error| sink_frame_failure("read_payload", error))?;
            if kind != MessageKind::RawData || bytes.len() as u64 != result.length {
                return Err(sink_protocol_failure(
                    "read_payload",
                    "invalid_payload",
                    kind,
                ));
            }
            let location = manager.location.as_mut().unwrap();
            location.earliest_offset = location.earliest_offset.max(result.earliest_offset);
            location.received_offset = result.total_bytes;
            location.total_bytes = result.total_bytes;
            Ok((result, bytes))
        }
        MessageKind::Error => {
            let error: remote_exec_proto::wire_contract::ErrorReply =
                message_codec::decode::<msg::Error>(&body, minor).map_err(|_| {
                    sink_failure(RpcErrorCode::Internal, "read_header", "invalid_error_frame")
                })?;
            Err(remote_exec_mux::wire_to_domain(&error).into())
        }
        other => Err(sink_protocol_failure(
            "read_header",
            "unexpected_response",
            other,
        )),
    }
}

async fn ensure_open(manager: &mut Manager) -> anyhow::Result<TranscriptLocation> {
    open_with_mode(manager, TranscriptOpenMode::Resume, 0).await
}

async fn open_with_mode(
    manager: &mut Manager,
    mode: TranscriptOpenMode,
    from_offset: u64,
) -> anyhow::Result<TranscriptLocation> {
    if let Some(location) = &manager.location {
        return Ok(location.clone());
    }
    let gaps_from_offset = manager.gaps_from_offset.unwrap_or_default();
    let link = manager
        .directory
        .connection(&manager.daemon_id)
        .link
        .ok_or_else(|| sink_failure(RpcErrorCode::DaemonUnavailable, "open", "unavailable"))?;
    let opened = link
        .open_transcript_sink(
            &manager.public_session_id,
            mode,
            from_offset,
            gaps_from_offset,
        )
        .await
        .map_err(|error| sink_client_failure(error, "open"))?
        .ok_or_else(|| sink_failure(RpcErrorCode::Internal, "open", "sink_unsupported"))?;
    let (stream, result) = opened;
    let location = location_from(&result);
    manager.abort = Some(stream.abort_guard());
    manager.stream = Some(stream);
    manager.location = Some(location.clone());
    manager.gaps_from_offset = None;
    Ok(location)
}

struct AppendReply {
    through: u64,
    reply: oneshot::Sender<anyhow::Result<TranscriptLocation>>,
}

fn append_failure(error: &anyhow::Error) -> anyhow::Error {
    if let Some(error) = crate::error_context::domain_error(error) {
        return error.into();
    }
    let has_native_io = error
        .chain()
        .any(|cause| cause.downcast_ref::<std::io::Error>().is_some());
    let failure = sink_failure(
        if has_native_io {
            RpcErrorCode::FileWriteFailed
        } else {
            RpcErrorCode::Internal
        },
        "append",
        if has_native_io {
            "storage_failure"
        } else {
            "broker_relay_failed"
        },
    );
    let failure = crate::error_context::attach_native_io(failure, error);
    failure.into()
}

// One stream owner polls reads and writes together. Appends already accepted by
// the relay can be sent while earlier writes await their cumulative receipt;
// no reader task, batching timer or per-append task is needed.
async fn append_pipeline(
    manager: &mut Manager,
    requests: &mut mpsc::Receiver<SinkRequest>,
    first: SinkRequest,
) -> Option<SinkRequest> {
    let mut replies = VecDeque::<AppendReply>::new();
    let mut next_request = Some(first);
    let mut barrier = None;
    let mut sending: Option<(remote_exec_proto::message_codec::MessageBody, bool)> = None;
    let result: anyhow::Result<()> = async {
        let Some(SinkRequest::Append {
            reply, from_offset, ..
        }) = next_request.as_mut()
        else {
            unreachable!()
        };
        let opened = tokio::select! {
            biased;
            _ = reply.closed() => anyhow::bail!("transcript append waiter was cancelled"),
            opened = open_with_mode(manager, TranscriptOpenMode::Continue, *from_offset) => opened?,
        };
        let minor = manager.stream.as_ref().unwrap().protocol_minor();
        let mut next = opened.received_offset;
        loop {
            if let Some(SinkRequest::Append {
                from_offset,
                bytes,
                reply,
            }) = next_request.take()
            {
                if reply.is_closed() {
                    anyhow::bail!("transcript append waiter was cancelled");
                }
                if from_offset > next {
                    return Err(sink_failure(
                        RpcErrorCode::BadRequest,
                        "append",
                        "append_starts_beyond_sent_output",
                    )
                    .into());
                }
                let skip = next.saturating_sub(from_offset).min(bytes.len() as u64) as usize;
                if skip == bytes.len() {
                    let through = from_offset + bytes.len() as u64;
                    let location = manager.location.as_ref().unwrap();
                    if through <= location.received_offset {
                        let _ = reply.send(Ok(location.clone()));
                    } else {
                        replies.push_back(AppendReply { through, reply });
                    }
                } else {
                    let bytes = if skip == 0 {
                        bytes
                    } else {
                        bytes.slice(skip..)
                    };
                    let header = message_codec::encode::<msg::TranscriptAppendHeader>(
                        &TranscriptAppendHeader {
                            from_offset: next,
                            length: bytes.len() as u64,
                        },
                        minor,
                    )
                    .map_err(|_| {
                        sink_failure(RpcErrorCode::Internal, "append_write", "header_encode")
                    })?;
                    next += bytes.len() as u64;
                    replies.push_back(AppendReply {
                        through: next,
                        reply,
                    });
                    manager
                        .stream
                        .as_mut()
                        .unwrap()
                        .enqueue_encoded(header)
                        .map_err(|error| sink_frame_failure("append_write", error))?;
                    sending = Some((
                        remote_exec_proto::message_codec::MessageBody::new(bytes),
                        false,
                    ));
                }
            }
            if sending.is_none() && replies.is_empty() {
                return Ok(());
            }
            enum Event {
                Progress(remote_exec_mux::duplex::DuplexProgress),
                Request(Option<SinkRequest>),
                Cancelled,
            }
            let event = std::future::poll_fn(|cx| {
                for pending in &mut replies {
                    if pending.reply.poll_closed(cx).is_ready() {
                        return Poll::Ready(Event::Cancelled);
                    }
                }
                let stream = manager.stream.as_mut().unwrap();
                if let Poll::Ready(progress) =
                    remote_exec_mux::duplex::poll_duplex(stream, cx, true)
                {
                    return Poll::Ready(Event::Progress(progress));
                }
                if sending.is_none() && barrier.is_none() && replies.len() < SINK_QUEUE {
                    if let Poll::Ready(request) = requests.poll_recv(cx) {
                        return Poll::Ready(Event::Request(request));
                    }
                }
                Poll::Pending
            })
            .await;
            match event {
                Event::Cancelled => anyhow::bail!("transcript append waiter was cancelled"),
                Event::Request(Some(request @ SinkRequest::Append { .. })) => {
                    next_request = Some(request)
                }
                Event::Request(Some(request)) => barrier = Some(request),
                Event::Request(None) => anyhow::bail!("transcript sink is closed"),
                Event::Progress(progress) => {
                    if let Some(result) = progress.flushed {
                        result.map_err(|error| sink_frame_failure("append_write", error))?;
                        let (mut bytes, payload) = sending.take().unwrap();
                        if !payload {
                            manager
                                .stream
                                .as_mut()
                                .unwrap()
                                .enqueue_owned_frame(MessageKind::RawData, &mut bytes)
                                .map_err(|error| sink_frame_failure("append_write", error))?;
                            sending = Some((bytes, true));
                        }
                    }
                    let Some(frame) = progress.frame else {
                        continue;
                    };
                    let (kind, body) =
                        frame.map_err(|error| sink_frame_failure("append_read", error))?;
                    if kind == MessageKind::Error {
                        let error: remote_exec_proto::wire_contract::ErrorReply =
                            message_codec::decode::<msg::Error>(&body, minor).map_err(|_| {
                                sink_failure(
                                    RpcErrorCode::Internal,
                                    "append_read",
                                    "invalid_error_frame",
                                )
                            })?;
                        return Err(remote_exec_mux::wire_to_domain(&error).into());
                    }
                    if kind != MessageKind::TranscriptAck {
                        return Err(sink_protocol_failure(
                            "append_read",
                            "unexpected_response",
                            kind,
                        ));
                    }
                    let ack = message_codec::decode::<msg::TranscriptAck>(&body, minor).map_err(
                        |_| sink_failure(RpcErrorCode::Internal, "append_read", "invalid_ack"),
                    )?;
                    let through = ack.through_offset;
                    let location = manager.location.as_mut().unwrap();
                    if through < location.received_offset || through > next {
                        return Err(sink_failure(
                            RpcErrorCode::BadRequest,
                            "append_read",
                            "ack_outside_submitted_output",
                        )
                        .into());
                    }
                    location.received_offset = through;
                    location.earliest_offset = location.earliest_offset.max(ack.earliest_offset);
                    location.total_bytes = location.total_bytes.max(through);
                    for _ in 0..replies.len() {
                        let pending = replies.pop_front().unwrap();
                        if pending.through <= through {
                            let _ = pending.reply.send(Ok(location.clone()));
                        } else {
                            replies.push_back(pending);
                        }
                    }
                }
            }
        }
    }
    .await;
    if let Err(error) = result {
        // All accepted work on this stream shares its outcome. Reopen obtains
        // the actual archive cursor before the source retries any missing tail.
        for pending in replies {
            let failure = append_failure(&error);
            let _ = pending.reply.send(Err(failure));
        }
        if let Some(SinkRequest::Append { reply, .. }) = next_request {
            let _ = reply.send(Err(error));
        }
        manager.abort = None;
        manager.stream = None;
        manager.location = None;
        manager.gaps_from_offset = Some(0);
    }
    barrier
}

fn location_from(result: &TranscriptOpenResult) -> TranscriptLocation {
    TranscriptLocation {
        path: result.path.clone(),
        received_offset: result.received_offset,
        total_bytes: result.total_bytes,
        earliest_offset: result.earliest_offset,
        seal: result.seal.clone(),
        gaps: result.gaps.clone(),
    }
}

#[cfg(test)]
pub(crate) mod tests {
    use super::*;
    use crate::target::TargetBackend;
    use remote_exec_proto::wire_contract::{TranscriptAck, TranscriptOpen};

    async fn open_test_archive(
        inbound: &mut mpsc::Receiver<MuxStream>,
        mode: TranscriptOpenMode,
        requested_offset: u64,
        durable_offset: u64,
    ) -> MuxStream {
        let mut stream = inbound.recv().await.unwrap();
        let (kind, body) = read_frame(&mut stream).await.unwrap();
        assert_eq!(kind, MessageKind::TranscriptOpen);
        let request: TranscriptOpen =
            message_codec::decode::<msg::TranscriptOpen>(&body, stream.protocol_minor()).unwrap();
        assert_eq!(request.public_session_id, "test-archive");
        assert_eq!(request.mode, mode);
        assert_eq!(request.from_offset, requested_offset);
        write_message::<msg::TranscriptOpenResult>(
            &mut stream,
            &TranscriptOpenResult {
                path: "output.log".into(),
                received_offset: durable_offset,
                total_bytes: durable_offset,
                earliest_offset: 0,
                seal: None,
                gaps: Some(Vec::new()),
            },
        )
        .await
        .unwrap();
        stream
    }

    pub(crate) async fn test_sink_for(
        session_id: &str,
    ) -> (
        RemoteTranscriptSink,
        tokio::task::JoinHandle<()>,
        TargetBackend,
        mpsc::Receiver<MuxStream>,
    ) {
        let (link, peer, inbound, _gate) = crate::daemon_link::health_tests::peer_link().await;
        let directory = DaemonIdentityDirectory::default();
        let binding = directory.target("test");
        let daemon_id = link.daemon_id().to_owned();
        binding.bind_local(link).unwrap();
        let backend = test_backend(binding, 3_000);
        let (sink, manager) = RemoteTranscriptSink::start(
            directory,
            daemon_id,
            Duration::from_secs(3),
            session_id.into(),
            0,
        );
        let manager = tokio::spawn(async move {
            manager.await;
            drop(peer);
        });
        (sink, manager, backend, inbound)
    }

    pub(crate) fn test_backend(
        binding: crate::daemon_client::TargetIdentityBinding,
        request_ms: u64,
    ) -> TargetBackend {
        let mut config: crate::config::TargetConfig =
            toml::from_str(r#"base_url = "reverse""#).unwrap();
        config.timeouts.request_ms = request_ms;
        let client = crate::daemon_client::DaemonClient::new(
            "test",
            &config,
            true,
            "broker",
            Default::default(),
            binding,
        )
        .unwrap();
        TargetBackend::remote(client)
    }

    async fn test_sink() -> (
        RemoteTranscriptSink,
        tokio::task::JoinHandle<()>,
        TargetBackend,
        mpsc::Receiver<MuxStream>,
    ) {
        test_sink_for("test-archive").await
    }

    #[tokio::test]
    async fn archive_reopen_follows_its_daemon_and_never_uses_a_replacement_principal() {
        use crate::daemon_link::health_tests::{peer_link, peer_link_as};

        let directory = DaemonIdentityDirectory::default();
        let old_target = directory.target("old");
        let new_target = directory.target("new");
        let (old, _old_peer, _old_streams, _old_gate) = peer_link().await;
        let daemon_id = old.daemon_id().to_owned();
        old_target.bind_local(old).unwrap();
        let (foreign, _foreign_peer, mut foreign_streams, _foreign_gate) =
            peer_link_as("foreign", true).await;
        old_target.bind_local(foreign).unwrap();

        let (sink, worker) = RemoteTranscriptSink::start(
            directory,
            daemon_id,
            Duration::from_secs(3),
            "test-archive".into(),
            0,
        );
        let worker = tokio::spawn(worker);
        let error = sink.open().await.unwrap_err();
        assert_eq!(
            error
                .downcast_ref::<remote_exec_proto::error::Error>()
                .unwrap()
                .wire_code(),
            "unavailable"
        );
        assert!(matches!(
            foreign_streams.try_recv(),
            Err(mpsc::error::TryRecvError::Empty)
        ));

        let (replacement, _peer, mut streams, _gate) = peer_link().await;
        new_target.bind_local(replacement).unwrap();
        let (result, _stream) = tokio::join!(
            sink.open(),
            open_test_archive(&mut streams, TranscriptOpenMode::Resume, 0, 3),
        );
        assert_eq!(result.unwrap().received_offset, 3);
        drop(sink);
        worker.await.unwrap();
    }

    #[tokio::test]
    async fn out_of_range_append_ack_fails_waiters_and_retry_sends_only_the_missing_tail() {
        tokio::time::timeout(Duration::from_secs(8), async {
            let (sink, manager, backend, mut inbound) = test_sink().await;
            for invalid_cursor in [2, 10] {
                let mut first = sink
                    .queue_append(3, bytes::Bytes::from_static(b"def"))
                    .await
                    .unwrap();
                let mut second = sink
                    .queue_append(6, bytes::Bytes::from_static(b"ghi"))
                    .await
                    .unwrap();
                let mut peer =
                    open_test_archive(&mut inbound, TranscriptOpenMode::Continue, 3, 3).await;
                for (offset, text) in [(3, b"def"), (6, b"ghi")] {
                    let (kind, body) = read_frame(&mut peer).await.unwrap();
                    assert_eq!(kind, MessageKind::TranscriptAppendHeader);
                    let header = message_codec::decode::<msg::TranscriptAppendHeader>(
                        &body,
                        peer.protocol_minor(),
                    )
                    .unwrap();
                    assert_eq!((header.from_offset, header.length), (offset, 3));
                    assert_eq!(
                        read_frame(&mut peer).await.unwrap(),
                        (MessageKind::RawData, text.to_vec())
                    );
                }
                write_message::<msg::TranscriptAck>(
                    &mut peer,
                    &TranscriptAck {
                        through_offset: invalid_cursor,
                        earliest_offset: 0,
                    },
                )
                .await
                .unwrap();
                for pending in [&mut first, &mut second] {
                    let error = pending.wait().await.unwrap_err();
                    let error = error
                        .downcast_ref::<remote_exec_proto::error::Error>()
                        .unwrap();
                    assert_eq!(error.code.as_str(), "bad_request");
                    assert_eq!(
                        error.details.get("reason").and_then(|value| value.as_str()),
                        Some("ack_outside_submitted_output")
                    );
                }
                peer.abort_handle().closed().await;
            }

            let mut retried = sink
                .queue_append(3, bytes::Bytes::from_static(b"defghi"))
                .await
                .unwrap();
            let mut peer =
                open_test_archive(&mut inbound, TranscriptOpenMode::Continue, 3, 6).await;
            let (kind, body) = read_frame(&mut peer).await.unwrap();
            assert_eq!(kind, MessageKind::TranscriptAppendHeader);
            let header =
                message_codec::decode::<msg::TranscriptAppendHeader>(&body, peer.protocol_minor())
                    .unwrap();
            assert_eq!((header.from_offset, header.length), (6, 3));
            assert_eq!(
                read_frame(&mut peer).await.unwrap(),
                (MessageKind::RawData, b"ghi".to_vec())
            );
            write_message::<msg::TranscriptAck>(
                &mut peer,
                &TranscriptAck {
                    through_offset: 9,
                    earliest_offset: 0,
                },
            )
            .await
            .unwrap();
            assert_eq!(retried.wait().await.unwrap().received_offset, 9);
            drop(sink);
            manager.await.unwrap();
            backend.shutdown().await;
        })
        .await
        .expect("the archive stream must reset after invalid acknowledgements and reopen on retry");
    }

    #[tokio::test]
    async fn invalid_read_responses_reset_the_stream_and_a_later_read_recovers() {
        tokio::time::timeout(Duration::from_secs(8), async {
            let (sink, manager, backend, mut inbound) = test_sink().await;
            let first = tokio::spawn({
                let sink = sink.clone();
                async move { sink.read(0, 3).await }
            });
            for (declared, payload) in [(4, None), (3, Some(b"ab".as_slice()))] {
                let mut peer =
                    open_test_archive(&mut inbound, TranscriptOpenMode::Resume, 0, 3).await;
                assert_eq!(
                    read_frame(&mut peer).await.unwrap().0,
                    MessageKind::TranscriptRead
                );
                write_message::<msg::TranscriptReadResult>(
                    &mut peer,
                    &TranscriptReadResult {
                        earliest_offset: 0,
                        from_offset: 0,
                        file_offset: 0,
                        length: declared,
                        total_bytes: 3,
                    },
                )
                .await
                .unwrap();
                if let Some(payload) = payload {
                    remote_exec_mux::write_frame(&mut peer, MessageKind::RawData, payload)
                        .await
                        .unwrap();
                }
                peer.abort_handle().closed().await;
            }
            let error = first.await.unwrap().unwrap_err();
            let error = error
                .downcast_ref::<remote_exec_proto::error::Error>()
                .unwrap();
            assert_eq!(error.code.as_str(), "bad_request");
            assert_eq!(
                error.details.get("reason").and_then(|value| value.as_str()),
                Some("invalid_payload")
            );

            let retry = tokio::spawn({
                let sink = sink.clone();
                async move { sink.read(0, 3).await }
            });
            let mut peer = open_test_archive(&mut inbound, TranscriptOpenMode::Resume, 0, 3).await;
            assert_eq!(
                read_frame(&mut peer).await.unwrap().0,
                MessageKind::TranscriptRead
            );
            write_message::<msg::TranscriptReadResult>(
                &mut peer,
                &TranscriptReadResult {
                    earliest_offset: 0,
                    from_offset: 0,
                    file_offset: 0,
                    length: 3,
                    total_bytes: 3,
                },
            )
            .await
            .unwrap();
            remote_exec_mux::write_frame(&mut peer, MessageKind::RawData, b"abc")
                .await
                .unwrap();
            let (result, bytes) = retry.await.unwrap().unwrap();
            assert_eq!((result.from_offset, result.total_bytes), (0, 3));
            assert_eq!(bytes, b"abc");
            drop(sink);
            manager.await.unwrap();
            backend.shutdown().await;
        })
        .await
        .expect("read attempts must close and the next request must reopen the archive");
    }

    #[tokio::test]
    async fn short_gap_ack_is_rejected_and_the_gap_can_be_retried() {
        use remote_exec_proto::wire_contract::GapReason;

        tokio::time::timeout(Duration::from_secs(8), async {
            let (sink, manager, backend, mut inbound) = test_sink().await;
            let gap = GapInfo {
                from_offset: 3,
                to_offset: 9,
                reason: GapReason::ReplayOverflow,
            };
            for cursor in [8, 9] {
                let recording = tokio::spawn({
                    let sink = sink.clone();
                    let gap = gap.clone();
                    async move { sink.record_gap(gap).await }
                });
                let mut peer =
                    open_test_archive(&mut inbound, TranscriptOpenMode::Continue, 3, 3).await;
                let (kind, body) = read_frame(&mut peer).await.unwrap();
                assert_eq!(kind, MessageKind::ExecGap);
                let received =
                    message_codec::decode::<msg::ExecGap>(&body, peer.protocol_minor()).unwrap();
                assert_eq!(received, gap);
                write_message::<msg::TranscriptAck>(
                    &mut peer,
                    &TranscriptAck {
                        through_offset: cursor,
                        earliest_offset: 0,
                    },
                )
                .await
                .unwrap();
                let result = recording.await.unwrap();
                if cursor < gap.to_offset {
                    let error = result.unwrap_err();
                    let error = error
                        .downcast_ref::<remote_exec_proto::error::Error>()
                        .unwrap();
                    assert_eq!(error.code.as_str(), "bad_request");
                    assert_eq!(
                        error.details.get("reason").and_then(|value| value.as_str()),
                        Some("ack_before_gap_end")
                    );
                    peer.abort_handle().closed().await;
                } else {
                    let location = result.unwrap();
                    assert_eq!((location.received_offset, location.total_bytes), (9, 9));
                }
            }
            drop(sink);
            manager.await.unwrap();
            backend.shutdown().await;
        })
        .await
        .expect("an invalid gap acknowledgement must reset the stream before retry");
    }

    #[test]
    fn append_failure_fanout_keeps_domain_fields_and_non_domain_causes() {
        let domain =
            remote_exec_proto::error::Error::unknown("archive_offline", "native storage failure")
                .with_extension(
                    "future_field",
                    ExtensionValue::array(&[
                        ExtensionValue::uint(1),
                        ExtensionValue::uint(2),
                        ExtensionValue::uint(3),
                    ])
                    .unwrap(),
                );
        let cause = anyhow::Error::new(domain.clone());
        for _ in 0..3 {
            assert_eq!(
                append_failure(&cause).downcast_ref::<remote_exec_proto::error::Error>(),
                Some(&domain)
            );
        }
        let cause = anyhow::Error::new(std::io::Error::from_raw_os_error(13))
            .context("writing transcript data")
            .context("archive append failed");
        for _ in 0..3 {
            let projected = append_failure(&cause);
            let domain = projected
                .downcast_ref::<remote_exec_proto::error::Error>()
                .expect("broker-local failures become structured errors");
            assert_eq!(domain.code.as_str(), "file_write_failed");
            assert_eq!(domain.operation.as_deref(), Some("transcript_sink"));
            assert_eq!(
                domain.details.get("phase").and_then(|value| value.as_str()),
                Some("append")
            );
            assert_eq!(
                domain.system.as_ref().and_then(|system| system.os_code),
                Some(13)
            );
        }
    }

    #[test]
    fn sink_failures_keep_machine_readable_phase_and_native_context() {
        let cause = anyhow::Error::new(std::io::Error::from_raw_os_error(32));
        let error = crate::error_context::attach_native_io(
            sink_failure(RpcErrorCode::DaemonUnavailable, "append_write", "transport"),
            &cause,
        );
        assert_eq!(error.message, "");
        assert_eq!(error.operation.as_deref(), Some("transcript_sink"));
        assert_eq!(
            error.details.get("phase").and_then(|value| value.as_str()),
            Some("append_write")
        );
        assert_eq!(
            error.details.get("side").and_then(|value| value.as_str()),
            Some("local")
        );
        assert_eq!(
            error.system.as_ref().and_then(|system| system.os_code),
            Some(32)
        );
    }

    #[test]
    fn append_failure_does_not_mislabel_non_io_relay_errors_as_storage_failures() {
        let failure = append_failure(&anyhow::anyhow!("transcript append waiter was cancelled"));
        let error = failure
            .downcast_ref::<remote_exec_proto::error::Error>()
            .unwrap();
        assert_eq!(error.code.as_str(), "internal_error");
        assert_eq!(error.operation.as_deref(), Some("transcript_sink"));
        assert_eq!(
            error.details.get("reason").and_then(|value| value.as_str()),
            Some("broker_relay_failed")
        );
        assert!(error.system.is_none());
    }

    #[tokio::test]
    async fn later_appends_are_sent_before_the_first_receipt_and_a_read_is_a_barrier() {
        let (left, right) = tokio::io::duplex(128);
        let (client, _client_inbound, _) =
            remote_exec_mux::start_client(Box::new(left), yamux::Config::default());
        let (server, mut inbound, _) =
            remote_exec_mux::start_server(Box::new(right), yamux::Config::default());
        let stream = client.open_stream().await.unwrap();
        let (requests, mut receiver) = mpsc::channel(SINK_QUEUE);
        let (first_reply, mut first) = oneshot::channel();
        let (second_reply, mut second) = oneshot::channel();
        let (duplicate_reply, mut duplicate) =
            oneshot::channel::<anyhow::Result<TranscriptLocation>>();
        let (read_reply, _read) = oneshot::channel();
        let (cancel_reply, cancel_waiter) = oneshot::channel();
        requests
            .send(SinkRequest::Append {
                from_offset: 3,
                bytes: bytes::Bytes::from_static(b"def"),
                reply: second_reply,
            })
            .await
            .unwrap();
        requests
            .send(SinkRequest::Append {
                from_offset: 0,
                bytes: bytes::Bytes::from_static(b"abc"),
                reply: duplicate_reply,
            })
            .await
            .unwrap();
        requests
            .send(SinkRequest::Read {
                from_offset: 0,
                max_bytes: 6,
                reply: read_reply,
            })
            .await
            .unwrap();
        let runner = tokio::spawn(async move {
            let mut manager = Manager {
                directory: DaemonIdentityDirectory::default(),
                daemon_id: "test-daemon".into(),
                public_session_id: "pipeline".into(),
                abort: Some(stream.abort_guard()),
                stream: Some(stream),
                location: Some(TranscriptLocation {
                    path: "output.log".into(),
                    received_offset: 0,
                    total_bytes: 0,
                    earliest_offset: 0,
                    seal: None,
                    gaps: Some(Vec::new()),
                }),
                gaps_from_offset: None,
            };
            let barrier = append_pipeline(
                &mut manager,
                &mut receiver,
                SinkRequest::Append {
                    from_offset: 0,
                    bytes: bytes::Bytes::from_static(b"abc"),
                    reply: first_reply,
                },
            )
            .await;
            assert!(matches!(barrier, Some(SinkRequest::Read { .. })));
            assert_eq!(manager.location.as_ref().unwrap().received_offset, 6);
            assert!(
                append_pipeline(
                    &mut manager,
                    &mut receiver,
                    SinkRequest::Append {
                        from_offset: 6,
                        bytes: bytes::Bytes::from_static(b"ghi"),
                        reply: cancel_reply,
                    }
                )
                .await
                .is_none()
            );
            assert!(
                manager.stream.is_none(),
                "cancelling an unconfirmed append resets its stream"
            );
        });
        // A small transport exercises partial writes while responses are read
        // by the same owner. The peer deliberately sends no first-block ACK.
        let mut peer = inbound.recv().await.unwrap();
        for (from, expected) in [(0, b"abc"), (3, b"def")] {
            let (kind, body) = tokio::time::timeout(Duration::from_secs(2), read_frame(&mut peer))
                .await
                .expect("append must not wait for the preceding receipt")
                .unwrap();
            assert_eq!(kind, MessageKind::TranscriptAppendHeader);
            assert_eq!(
                message_codec::decode::<msg::TranscriptAppendHeader>(&body, peer.protocol_minor())
                    .unwrap()
                    .from_offset,
                from
            );
            let (kind, bytes) = read_frame(&mut peer).await.unwrap();
            assert_eq!(kind, MessageKind::RawData);
            assert_eq!(bytes, expected);
        }
        assert!(matches!(
            first.try_recv(),
            Err(oneshot::error::TryRecvError::Empty)
        ));
        assert!(matches!(
            second.try_recv(),
            Err(oneshot::error::TryRecvError::Empty)
        ));
        tokio::time::timeout(Duration::from_secs(2), async {
            while requests.capacity() != SINK_QUEUE {
                tokio::task::yield_now().await;
            }
        })
        .await
        .unwrap();
        assert!(matches!(
            duplicate.try_recv(),
            Err(oneshot::error::TryRecvError::Empty)
        ));
        write_message::<msg::TranscriptAck>(
            &mut peer,
            &TranscriptAck {
                through_offset: 3,
                earliest_offset: 0,
            },
        )
        .await
        .unwrap();
        assert_eq!(first.await.unwrap().unwrap().received_offset, 3);
        assert_eq!(duplicate.await.unwrap().unwrap().received_offset, 3);
        assert!(matches!(
            second.try_recv(),
            Err(oneshot::error::TryRecvError::Empty)
        ));
        write_message::<msg::TranscriptAck>(
            &mut peer,
            &TranscriptAck {
                through_offset: 6,
                earliest_offset: 0,
            },
        )
        .await
        .unwrap();
        assert_eq!(second.await.unwrap().unwrap().received_offset, 6);
        assert_eq!(
            read_frame(&mut peer).await.unwrap().0,
            MessageKind::TranscriptAppendHeader
        );
        assert_eq!(read_frame(&mut peer).await.unwrap().1, b"ghi");
        drop(cancel_waiter);
        tokio::time::timeout(Duration::from_secs(2), runner)
            .await
            .unwrap()
            .unwrap();
        client.close();
        server.close();
    }
}

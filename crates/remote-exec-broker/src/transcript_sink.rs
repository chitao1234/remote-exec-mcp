//! Broker client for the local endpoint's transcript sink.

use std::future::Future;
use std::time::Duration;

use remote_exec_mux::{MuxStream, read_frame, write_frame, write_json};
use remote_exec_proto::generated::contract::MessageKind;
use remote_exec_proto::wire_contract::{
    ExecExit, GapInfo, TranscriptAck, TranscriptAppendHeader, TranscriptClose,
    TranscriptOpenResult, TranscriptRead, TranscriptReadResult,
};
use tokio::sync::{mpsc, oneshot};

use crate::target::TargetBackend;

const SINK_QUEUE: usize = 32;

type SinkReadResult = anyhow::Result<(u64, u64, Vec<u8>)>;
type SinkReadReply = oneshot::Sender<SinkReadResult>;

#[derive(Debug, Clone, PartialEq, Eq)]
pub(crate) struct TranscriptLocation {
    pub path: String,
    pub received_offset: u64,
    pub total_bytes: u64,
    pub earliest_offset: u64,
}

#[derive(Clone)]
pub(crate) struct RemoteTranscriptSink {
    requests: mpsc::Sender<SinkRequest>,
    request_timeout: Duration,
}

enum SinkRequest {
    Open {
        reply: oneshot::Sender<anyhow::Result<TranscriptLocation>>,
    },
    Append {
        from_offset: u64,
        bytes: Vec<u8>,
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
    Close {
        exit: ExecExit,
        terminal_reason: remote_exec_proto::wire_contract::TerminalReason,
        reply: oneshot::Sender<anyhow::Result<()>>,
    },
}

impl RemoteTranscriptSink {
    pub(crate) fn spawn(backend: TargetBackend, public_session_id: String) -> Self {
        let (requests, receiver) = mpsc::channel(SINK_QUEUE);
        let request_timeout = backend.remote_client().map_or_else(
            || Duration::from_millis(remote_exec_daemon::config::DEFAULT_REQUEST_TIMEOUT_MS),
            crate::daemon_client::DaemonClient::request_timeout,
        );
        tokio::spawn(run(receiver, backend, public_session_id));
        Self {
            requests,
            request_timeout,
        }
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
                .map_err(|_| anyhow::anyhow!("transcript sink is closed"))?;
            response
                .await
                .map_err(|_| anyhow::anyhow!("transcript sink is closed"))?
        })
        .await
        .map_err(|_| {
            remote_exec_proto::error::Error::new(
                remote_exec_proto::rpc::RpcErrorCode::RequestTimeout,
                "transcript sink request timed out",
            )
        })?
    }

    pub(crate) async fn open(&self) -> anyhow::Result<TranscriptLocation> {
        self.request(|reply| SinkRequest::Open { reply }).await
    }

    pub(crate) async fn append(
        &self,
        from_offset: u64,
        bytes: &[u8],
    ) -> anyhow::Result<TranscriptLocation> {
        self.request(|reply| SinkRequest::Append {
            from_offset,
            bytes: bytes.to_vec(),
            reply,
        })
        .await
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

    pub(crate) async fn close(
        &self,
        exit: ExecExit,
        terminal_reason: remote_exec_proto::wire_contract::TerminalReason,
    ) {
        if let Err(error) = self
            .request(|reply| SinkRequest::Close {
                exit,
                terminal_reason,
                reply,
            })
            .await
        {
            tracing::debug!(%error, "failed to close remote transcript");
        }
    }
}

struct Manager {
    backend: TargetBackend,
    public_session_id: String,
    stream: Option<MuxStream>,
    location: Option<TranscriptLocation>,
}

async fn run(
    mut requests: mpsc::Receiver<SinkRequest>,
    backend: TargetBackend,
    public_session_id: String,
) {
    let mut manager = Manager {
        backend,
        public_session_id,
        stream: None,
        location: None,
    };
    while let Some(request) = requests.recv().await {
        match request {
            SinkRequest::Open { mut reply } => {
                let result = serve_request(&mut reply, ensure_open(&mut manager)).await;
                manager.complete(reply, result);
            }
            SinkRequest::Append {
                from_offset,
                bytes,
                mut reply,
            } => {
                let result =
                    serve_request(&mut reply, append(&mut manager, from_offset, &bytes)).await;
                manager.complete(reply, result);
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
            SinkRequest::Close {
                exit,
                terminal_reason,
                mut reply,
            } => {
                let result =
                    serve_request(&mut reply, close(&mut manager, exit, terminal_reason)).await;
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

async fn close(
    manager: &mut Manager,
    exit: ExecExit,
    terminal_reason: remote_exec_proto::wire_contract::TerminalReason,
) -> anyhow::Result<()> {
    ensure_open(manager).await?;
    if let Some(mut stream) = manager.stream.take() {
        let total_bytes = manager
            .location
            .as_ref()
            .map_or(0, |location| location.received_offset);
        write_json(
            &mut stream,
            MessageKind::TranscriptClose,
            &TranscriptClose {
                total_bytes,
                exit,
                terminal_reason,
            },
        )
        .await?;
        tokio::io::AsyncWriteExt::shutdown(&mut stream).await?;
    }
    manager.location = None;
    Ok(())
}

async fn record_gap(manager: &mut Manager, gap: &GapInfo) -> anyhow::Result<TranscriptLocation> {
    ensure_open(manager).await?;
    let stream = manager
        .stream
        .as_mut()
        .ok_or_else(|| anyhow::anyhow!("transcript sink stream is missing"))?;
    write_json(stream, MessageKind::ExecGap, gap).await?;
    let (kind, body) = read_frame(stream).await?;
    let through = match kind {
        MessageKind::TranscriptAck => {
            serde_json::from_slice::<TranscriptAck>(&body)?.through_offset
        }
        MessageKind::Error => {
            let error: remote_exec_proto::wire_contract::Error = serde_json::from_slice(&body)?;
            return Err(remote_exec_mux::wire_to_domain(&error).into());
        }
        other => anyhow::bail!("unexpected transcript gap response {}", other.name()),
    };
    anyhow::ensure!(
        through >= gap.to_offset,
        "transcript gap acknowledgement is behind its logical end"
    );
    let location = manager.location.as_mut().unwrap();
    location.received_offset = through;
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
    write_json(
        stream,
        MessageKind::TranscriptRead,
        &TranscriptRead {
            from_offset,
            max_bytes,
        },
    )
    .await?;
    let (kind, body) = read_frame(stream).await?;
    match kind {
        MessageKind::TranscriptReadResult => {
            let result: TranscriptReadResult = serde_json::from_slice(&body)?;
            let (kind, bytes) = read_frame(stream).await?;
            if kind != MessageKind::RawData || bytes.len() as u64 != result.length {
                anyhow::bail!("invalid transcript read payload");
            }
            Ok((result.from_offset, result.total_bytes, bytes))
        }
        MessageKind::Error => {
            let error: remote_exec_proto::wire_contract::Error = serde_json::from_slice(&body)?;
            Err(remote_exec_mux::wire_to_domain(&error).into())
        }
        other => anyhow::bail!("unexpected transcript read frame {}", other.name()),
    }
}

async fn ensure_open(manager: &mut Manager) -> anyhow::Result<TranscriptLocation> {
    if let Some(location) = &manager.location {
        return Ok(location.clone());
    }
    let opened = manager
        .backend
        .open_transcript_sink(&manager.public_session_id)
        .await
        .map_err(crate::daemon_client::DaemonClientError::into_anyhow)?
        .ok_or_else(|| anyhow::anyhow!("local endpoint does not support transcript sinks"))?;
    let (stream, result) = opened;
    let location = location_from(&result);
    manager.stream = Some(stream);
    manager.location = Some(location.clone());
    Ok(location)
}

async fn append(
    manager: &mut Manager,
    from_offset: u64,
    bytes: &[u8],
) -> anyhow::Result<TranscriptLocation> {
    let mut last_error = anyhow::anyhow!("transcript sink request failed");
    for attempt in 0..2 {
        ensure_open(manager).await?;
        let stream = manager
            .stream
            .as_mut()
            .ok_or_else(|| anyhow::anyhow!("transcript sink stream is missing"))?;
        match append_once(stream, from_offset, bytes).await {
            Ok(through_offset) => {
                let location = manager
                    .location
                    .as_mut()
                    .ok_or_else(|| anyhow::anyhow!("transcript location is missing"))?;
                location.received_offset = through_offset;
                location.total_bytes = location.total_bytes.max(through_offset);
                return Ok(location.clone());
            }
            Err(error) => {
                last_error = error;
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

async fn append_once(
    stream: &mut MuxStream,
    from_offset: u64,
    bytes: &[u8],
) -> anyhow::Result<u64> {
    write_json(
        stream,
        MessageKind::TranscriptAppendHeader,
        &TranscriptAppendHeader {
            from_offset,
            length: bytes.len() as u64,
        },
    )
    .await?;
    write_frame(stream, MessageKind::RawData, bytes).await?;
    let (kind, body) = read_frame(stream).await?;
    match kind {
        MessageKind::TranscriptAck => {
            let ack: TranscriptAck = serde_json::from_slice(&body)?;
            Ok(ack.through_offset)
        }
        MessageKind::Error => {
            let error: remote_exec_proto::wire_contract::Error = serde_json::from_slice(&body)?;
            Err(remote_exec_mux::wire_to_domain(&error).into())
        }
        other => anyhow::bail!("unexpected transcript sink frame {}", other.name()),
    }
}

fn location_from(result: &TranscriptOpenResult) -> TranscriptLocation {
    TranscriptLocation {
        path: result.path.clone(),
        received_offset: result.received_offset,
        total_bytes: result.total_bytes,
        earliest_offset: result.earliest_offset,
    }
}

//! Broker client for the local endpoint's transcript sink.

use remote_exec_mux::{MuxStream, read_frame, write_frame, write_json};
use remote_exec_proto::generated::contract::MessageKind;
use remote_exec_proto::wire_contract::{
    ExecExit, TranscriptAck, TranscriptAppendHeader, TranscriptClose, TranscriptOpenResult,
    TranscriptRead, TranscriptReadResult,
};
use tokio::sync::{mpsc, oneshot};

use crate::target::TargetBackend;

const SINK_QUEUE: usize = 32;

type SinkReadResult = Result<(u64, u64, Vec<u8>), String>;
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
}

enum SinkRequest {
    Open {
        reply: oneshot::Sender<Result<TranscriptLocation, String>>,
    },
    Append {
        from_offset: u64,
        bytes: Vec<u8>,
        reply: oneshot::Sender<Result<TranscriptLocation, String>>,
    },
    Read {
        from_offset: u64,
        max_bytes: u64,
        reply: SinkReadReply,
    },
    Close {
        exit: ExecExit,
        terminal_reason: remote_exec_proto::wire_contract::TerminalReason,
        reply: oneshot::Sender<()>,
    },
}

impl RemoteTranscriptSink {
    pub(crate) fn spawn(backend: TargetBackend, public_session_id: String) -> Self {
        let (requests, receiver) = mpsc::channel(SINK_QUEUE);
        tokio::spawn(run(receiver, backend, public_session_id));
        Self { requests }
    }

    pub(crate) async fn open(&self) -> Result<TranscriptLocation, String> {
        let (reply, response) = oneshot::channel();
        self.requests
            .send(SinkRequest::Open { reply })
            .await
            .map_err(|_| "transcript sink is closed".to_string())?;
        response
            .await
            .map_err(|_| "transcript sink is closed".to_string())?
    }

    pub(crate) async fn append(
        &self,
        from_offset: u64,
        bytes: &[u8],
    ) -> Result<TranscriptLocation, String> {
        let (reply, response) = oneshot::channel();
        self.requests
            .send(SinkRequest::Append {
                from_offset,
                bytes: bytes.to_vec(),
                reply,
            })
            .await
            .map_err(|_| "transcript sink is closed".to_string())?;
        response
            .await
            .map_err(|_| "transcript sink is closed".to_string())?
    }

    pub(crate) async fn read(
        &self,
        from_offset: u64,
        max_bytes: u64,
    ) -> Result<(u64, u64, Vec<u8>), String> {
        let (reply, response) = oneshot::channel();
        self.requests
            .send(SinkRequest::Read {
                from_offset,
                max_bytes,
                reply,
            })
            .await
            .map_err(|_| "transcript sink is closed".to_string())?;
        response
            .await
            .map_err(|_| "transcript sink is closed".to_string())?
    }

    pub(crate) async fn close(
        &self,
        exit: ExecExit,
        terminal_reason: remote_exec_proto::wire_contract::TerminalReason,
    ) {
        let (reply, response) = oneshot::channel();
        if self
            .requests
            .send(SinkRequest::Close {
                exit,
                terminal_reason,
                reply,
            })
            .await
            .is_ok()
        {
            let _ = response.await;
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
            SinkRequest::Open { reply } => {
                let _ = reply.send(ensure_open(&mut manager).await);
            }
            SinkRequest::Append {
                from_offset,
                bytes,
                reply,
            } => {
                let _ = reply.send(append(&mut manager, from_offset, &bytes).await);
            }
            SinkRequest::Read {
                from_offset,
                max_bytes,
                reply,
            } => {
                let _ = reply.send(read(&mut manager, from_offset, max_bytes).await);
            }
            SinkRequest::Close {
                exit,
                terminal_reason,
                reply,
            } => {
                if let Some(mut stream) = manager.stream.take() {
                    let total_bytes = manager
                        .location
                        .as_ref()
                        .map(|location| location.received_offset)
                        .unwrap_or(0);
                    let _ = write_json(
                        &mut stream,
                        MessageKind::TranscriptClose,
                        &TranscriptClose {
                            total_bytes,
                            exit,
                            terminal_reason,
                        },
                    )
                    .await;
                    let _ = tokio::io::AsyncWriteExt::shutdown(&mut stream).await;
                }
                let _ = reply.send(());
                return;
            }
        }
    }
}

async fn read(
    manager: &mut Manager,
    from_offset: u64,
    max_bytes: u64,
) -> Result<(u64, u64, Vec<u8>), String> {
    let mut last_error = String::new();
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

async fn read_once(
    manager: &mut Manager,
    from_offset: u64,
    max_bytes: u64,
) -> Result<(u64, u64, Vec<u8>), String> {
    let stream = manager
        .stream
        .as_mut()
        .ok_or_else(|| "transcript sink stream is missing".to_string())?;
    write_json(
        stream,
        MessageKind::TranscriptRead,
        &TranscriptRead {
            from_offset,
            max_bytes,
        },
    )
    .await
    .map_err(|error| error.to_string())?;
    let (kind, body) = read_frame(stream)
        .await
        .map_err(|error| error.to_string())?;
    match kind {
        MessageKind::TranscriptReadResult => {
            let result: TranscriptReadResult =
                serde_json::from_slice(&body).map_err(|error| error.to_string())?;
            let (kind, bytes) = read_frame(stream)
                .await
                .map_err(|error| error.to_string())?;
            if kind != MessageKind::RawData || bytes.len() as u64 != result.length {
                return Err("invalid transcript read payload".to_string());
            }
            Ok((result.from_offset, result.total_bytes, bytes))
        }
        MessageKind::Error => {
            let error: remote_exec_proto::wire_contract::Error =
                serde_json::from_slice(&body).map_err(|error| error.to_string())?;
            Err(format!("{}: {}", error.code, error.message))
        }
        other => Err(format!("unexpected transcript read frame {}", other.name())),
    }
}

async fn ensure_open(manager: &mut Manager) -> Result<TranscriptLocation, String> {
    if let Some(location) = &manager.location {
        return Ok(location.clone());
    }
    let opened = manager
        .backend
        .open_transcript_sink(&manager.public_session_id)
        .await
        .map_err(|error| error.to_string())?
        .ok_or_else(|| "local endpoint does not support transcript sinks".to_string())?;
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
) -> Result<TranscriptLocation, String> {
    let mut last_error = String::new();
    for attempt in 0..2 {
        ensure_open(manager).await?;
        let stream = manager
            .stream
            .as_mut()
            .ok_or_else(|| "transcript sink stream is missing".to_string())?;
        match append_once(stream, from_offset, bytes).await {
            Ok(through_offset) => {
                let location = manager
                    .location
                    .as_mut()
                    .ok_or_else(|| "transcript location is missing".to_string())?;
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
) -> Result<u64, String> {
    write_json(
        stream,
        MessageKind::TranscriptAppendHeader,
        &TranscriptAppendHeader {
            from_offset,
            length: bytes.len() as u64,
        },
    )
    .await
    .map_err(|error| error.to_string())?;
    write_frame(stream, MessageKind::RawData, bytes)
        .await
        .map_err(|error| error.to_string())?;
    let (kind, body) = read_frame(stream)
        .await
        .map_err(|error| error.to_string())?;
    match kind {
        MessageKind::TranscriptAck => {
            let ack: TranscriptAck =
                serde_json::from_slice(&body).map_err(|error| error.to_string())?;
            Ok(ack.through_offset)
        }
        MessageKind::Error => {
            let error: remote_exec_proto::wire_contract::Error =
                serde_json::from_slice(&body).map_err(|error| error.to_string())?;
            Err(format!("{}: {}", error.code, error.message))
        }
        other => Err(format!("unexpected transcript sink frame {}", other.name())),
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

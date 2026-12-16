//! Broker-side yamux connection to one daemon.

use remote_exec_proto::generated::messages::message as msg;
use std::collections::HashMap;
use std::pin::Pin;
use std::sync::Arc;
use std::sync::atomic::{AtomicUsize, Ordering};
use std::task::{Context as TaskContext, Poll};
use std::time::Duration;

use anyhow::Context;
use bytes::Bytes;
use remote_exec_mux::{
    BoxedIo, BoxedIoStream, FrameError, FrameRead, FrameWrite, MuxHandle, MuxStream, RpcError,
    read_frame, read_response, read_welcome, start_client, write_hello, write_message,
    write_request,
};
use remote_exec_proto::generated::contract::{MAX_PROTOCOL_MINOR, MIN_PROTOCOL_MINOR, MessageKind};
use remote_exec_proto::generated::messages::{Rpc, RpcRequest, RpcResponse, TlvMessage};
use remote_exec_proto::id_tlv::value::{CodecError, Value};
use remote_exec_proto::identity::PeerAuthentication;
use remote_exec_proto::message_codec;
use remote_exec_proto::transfer::{TransferFailure, TransferReply};
use remote_exec_proto::wire_contract::{
    Activate, Activated, ExecInterruptRequest, ExecOpen, ExecProgress, ExecRelease, ExecReleased,
    ExecResume, ExecStop, ExecStopped, ExecTakeover, ExportOpen, ForwardAccept, ForwardRegister,
    ForwardRegisterAck, ForwardRemove, ForwardRemoveAck, Hello, ImportOpen, Roots, TranscriptOpen,
    TranscriptOpenResult, TransferAccept,
};
use remote_exec_util::reconnect_log::ReconnectLog;
use tokio::io::{AsyncRead, AsyncWrite, ReadBuf};
use tokio::sync::{Mutex, mpsc};
use yamux::Config;

#[cfg(test)]
use remote_exec_proto::wire_contract::Welcome;

use crate::config::TargetConfig;
use crate::daemon_client::DaemonClientError;

const CONTROL_TIMEOUT: Duration = Duration::from_secs(10);

fn mux_broker_identity(value: &str) -> String {
    #[cfg(test)]
    {
        test_identity_id(value)
    }
    #[cfg(not(test))]
    {
        value.to_owned()
    }
}

fn authoritative<T>(result: &Result<T, DaemonClientError>) -> bool {
    result.is_ok() || matches!(result, Err(DaemonClientError::Rpc { .. }))
}

async fn finish_terminal<W: AsyncWrite + Unpin>(
    abort: &mut remote_exec_mux::StreamAbortGuard,
    stream: &mut W,
    operation: &str,
) {
    if let Err(error) = abort.finish_terminal_ref(stream).await {
        tracing::debug!(operation, %error, "stream FIN failed after its authoritative result");
    }
}

async fn finish_terminal_result<W: AsyncWrite + Unpin, T>(
    abort: &mut remote_exec_mux::StreamAbortGuard,
    stream: &mut W,
    result: Result<T, DaemonClientError>,
    operation: &str,
) -> Result<T, DaemonClientError> {
    if authoritative(&result) {
        finish_terminal(abort, stream, operation).await;
    }
    result
}

/// An inbound forwarded stream accepted by a listen-side daemon.
pub(crate) struct InboundForward {
    pub(crate) abort: remote_exec_mux::StreamAbortGuard,
    pub(crate) stream: MuxStream,
    pub(crate) accept: ForwardAccept,
}

/// The daemon owns this process until the broker has saved its mapping and
/// accepts the output stream. Dropping this resets the unaccepted start.
pub(crate) struct PendingExecStart {
    abort: remote_exec_mux::StreamAbortGuard,
    response: remote_exec_proto::rpc::ExecControlResponse,
    stream: MuxStream,
    deadline: tokio::time::Instant,
    _activity: ActivityGuard,
}

impl PendingExecStart {
    pub(crate) fn response(&self) -> &remote_exec_proto::rpc::ExecControlResponse {
        &self.response
    }

    pub(crate) async fn accept(self) -> Result<crate::exec_stream::ExecStream, DaemonClientError> {
        let Self {
            mut stream,
            deadline,
            _activity: activity,
            abort,
            ..
        } = self;
        tokio::time::timeout_at(deadline, async move {
            write_message::<msg::ExecTakeover>(&mut stream, &ExecTakeover {})
                .await
                .map_err(|error| DaemonClientError::Transport(error.into()))?;
            DaemonLink::finish_exec_stream(stream, abort, activity).await
        })
        .await
        .map_err(|_| {
            DaemonClientError::RequestTimeout(anyhow::anyhow!(
                "exec start initialization timed out"
            ))
        })?
    }
}

pub(crate) struct TrackedMuxStream {
    abort: Option<remote_exec_mux::StreamAbortGuard>,
    inner: MuxStream,
    _activity: ActivityGuard,
}

impl TrackedMuxStream {
    pub(crate) fn take_abort_guard(&mut self) -> remote_exec_mux::StreamAbortGuard {
        self.abort
            .take()
            .expect("stream cancellation owner transferred once")
    }
    pub(crate) fn complete(&mut self) {
        if let Some(abort) = self.abort.take() {
            abort.disarm();
        }
    }
    async fn finish_terminal(&mut self) {
        if let Some(mut abort) = self.abort.take() {
            finish_terminal(&mut abort, &mut self.inner, "daemon control reply").await;
        }
    }

    fn into_operation_parts(self) -> (MuxStream, remote_exec_mux::StreamAbortGuard, ActivityGuard) {
        let Self {
            abort,
            inner,
            _activity,
        } = self;
        (
            inner,
            abort.expect("stream cancellation owner transferred once"),
            _activity,
        )
    }

    fn into_inner_for_io(self) -> (MuxStream, ActivityGuard) {
        let (stream, abort, activity) = self.into_operation_parts();
        abort.disarm();
        (stream, activity)
    }
}

pub(crate) struct ActivityGuard(Arc<AtomicUsize>);

impl Drop for ActivityGuard {
    fn drop(&mut self) {
        self.0.fetch_sub(1, Ordering::AcqRel);
    }
}

const ROTATING: usize = usize::MAX;

impl AsyncRead for TrackedMuxStream {
    fn poll_read(
        self: Pin<&mut Self>,
        cx: &mut TaskContext<'_>,
        buf: &mut ReadBuf<'_>,
    ) -> Poll<std::io::Result<()>> {
        Pin::new(&mut self.get_mut().inner).poll_read(cx, buf)
    }
}

impl AsyncWrite for TrackedMuxStream {
    fn poll_write(
        self: Pin<&mut Self>,
        cx: &mut TaskContext<'_>,
        buf: &[u8],
    ) -> Poll<std::io::Result<usize>> {
        Pin::new(&mut self.get_mut().inner).poll_write(cx, buf)
    }

    fn poll_flush(self: Pin<&mut Self>, cx: &mut TaskContext<'_>) -> Poll<std::io::Result<()>> {
        Pin::new(&mut self.get_mut().inner).poll_flush(cx)
    }

    fn poll_shutdown(self: Pin<&mut Self>, cx: &mut TaskContext<'_>) -> Poll<std::io::Result<()>> {
        Pin::new(&mut self.get_mut().inner).poll_shutdown(cx)
    }
}

impl FrameRead for TrackedMuxStream {
    fn set_raw_data_limit(&mut self, max_bytes: u64) {
        self.inner.set_raw_data_limit(max_bytes);
    }
    fn protocol_minor(&self) -> u16 {
        self.inner.protocol_minor()
    }
    fn poll_frame(
        self: Pin<&mut Self>,
        cx: &mut TaskContext<'_>,
    ) -> Poll<Result<(MessageKind, Vec<u8>), FrameError>> {
        Pin::new(&mut self.get_mut().inner).poll_frame(cx)
    }
    fn poll_frame_piece(
        self: Pin<&mut Self>,
        cx: &mut TaskContext<'_>,
    ) -> Poll<Result<remote_exec_mux::FramePiece, FrameError>> {
        Pin::new(&mut self.get_mut().inner).poll_frame_piece(cx)
    }
}
impl FrameWrite for TrackedMuxStream {
    fn protocol_minor(&self) -> u16 {
        self.inner.protocol_minor()
    }
    fn enqueue_frame(&mut self, kind: MessageKind, body: &[u8]) -> Result<(), FrameError> {
        self.inner.enqueue_frame(kind, body)
    }
    fn enqueue_owned_frame(
        &mut self,
        kind: MessageKind,
        body: &mut remote_exec_proto::message_codec::MessageBody,
    ) -> Result<(), FrameError> {
        self.inner.enqueue_owned_frame(kind, body)
    }
    fn poll_flush_frame(
        self: Pin<&mut Self>,
        cx: &mut TaskContext<'_>,
    ) -> Poll<Result<(), FrameError>> {
        Pin::new(&mut self.get_mut().inner).poll_flush_frame(cx)
    }
    fn frame_pending(&self) -> bool {
        self.inner.frame_pending()
    }
}

trait ForwardAcknowledgement: Value {
    fn forward_id(&self) -> &str;
}
impl ForwardAcknowledgement for ForwardRegisterAck {
    fn forward_id(&self) -> &str {
        &self.forward_id
    }
}
impl ForwardAcknowledgement for ForwardRemoveAck {
    fn forward_id(&self) -> &str {
        &self.forward_id
    }
}

#[derive(Debug)]
pub(crate) enum TransferImportError {
    Client(DaemonClientError),
    Failure(TransferFailure),
}

impl From<DaemonClientError> for TransferImportError {
    fn from(error: DaemonClientError) -> Self {
        Self::Client(error)
    }
}

pub(crate) struct DaemonLink {
    handle: MuxHandle,
    activation: Option<(MuxStream, tokio::time::Instant)>,
    connection_id: String,
    info: Arc<remote_exec_proto::rpc::TargetInfoResponse>,
    forward_routes: Arc<Mutex<HashMap<String, mpsc::Sender<InboundForward>>>>,
    connected_at: std::time::Instant,
    active_operations: Arc<AtomicUsize>,
}

impl DaemonLink {
    pub(crate) fn protocol_minor(&self) -> u16 {
        self.handle.protocol_minor()
    }

    #[cfg(test)]
    pub(crate) async fn connect(
        target_name: &str,
        config: &TargetConfig,
        broker_id: &str,
    ) -> Result<Arc<Self>, DaemonClientError> {
        let directory = crate::daemon_client::DaemonIdentityDirectory::default();
        Self::connect_bound(
            target_name,
            config,
            broker_id,
            &directory.target(target_name),
            &mut ReconnectLog::new(config.alternative_addresses.len() + 1),
        )
        .await
    }

    pub(crate) async fn connect_bound(
        target_name: &str,
        config: &TargetConfig,
        broker_id: &str,
        identity: &crate::daemon_client::TargetIdentityBinding,
        diagnostics: &mut ReconnectLog,
    ) -> Result<Arc<Self>, DaemonClientError> {
        let mut last_error = None;
        for (index, address) in std::iter::once(config.base_url.as_str())
            .chain(config.alternative_addresses.iter().map(String::as_str))
            .enumerate()
        {
            let candidate =
                Self::connect_candidate(target_name, config, broker_id, address, identity).await;
            match candidate {
                Ok(link) => {
                    let report = diagnostics.connected(index);
                    if report.recovered || report.changed_address {
                        tracing::info!(
                            target = target_name,
                            candidate = address,
                            candidate_index = index,
                            recovered = report.recovered,
                            unavailable_for_secs = report.unavailable_for.as_secs(),
                            suppressed_attempts = report.suppressed_attempts,
                            "daemon connection ready"
                        );
                    } else {
                        tracing::debug!(
                            target = target_name,
                            candidate = address,
                            candidate_index = index,
                            "daemon connection ready"
                        );
                    }
                    return Ok(link);
                }
                Err(error) => {
                    let report = diagnostics.failed(
                        index,
                        error.to_string(),
                        error.is_connection_rejected(),
                    );
                    if report.visible && error.is_connection_rejected() {
                        tracing::error!(target = target_name, candidate = address, candidate_index = index,
                            %error, suppressed_attempts = report.suppressed_attempts,
                            "daemon address candidate rejected; retry remains enabled");
                    } else if report.visible {
                        tracing::warn!(target = target_name, candidate = address, candidate_index = index,
                            %error, suppressed_attempts = report.suppressed_attempts,
                            "daemon address candidate failed; retry remains enabled");
                    } else {
                        tracing::debug!(target = target_name, candidate = address, candidate_index = index,
                            %error, "daemon address candidate retry failed");
                    }
                    last_error = Some(error);
                }
            }
        }
        Err(last_error.unwrap_or_else(|| {
            transport_error(
                target_name,
                anyhow::anyhow!("no daemon address candidates were configured"),
            )
        }))
    }

    async fn connect_candidate(
        target_name: &str,
        config: &TargetConfig,
        broker_id: &str,
        address: &str,
        identity: &crate::daemon_client::TargetIdentityBinding,
    ) -> Result<Arc<Self>, DaemonClientError> {
        let deadline = tokio::time::Instant::now()
            + config.timeouts.connect_timeout()
            + config.timeouts.startup_probe_timeout();
        tokio::time::timeout_at(deadline, async {
            let (io, authentication) = connect_transport(config, address, broker_id).await?;
            let link = Self::connect_authenticated_io_until(
                target_name,
                io,
                broker_id,
                deadline,
                authentication,
            )
            .await?;
            link.initialize(target_name, config).await?;
            let link = identity.activate(link).await?;
            Ok(link)
        })
        .await
        .map_err(|_| {
            DaemonClientError::RequestTimeout(anyhow::anyhow!(
                "daemon `{target_name}` connection admission timed out"
            ))
        })?
    }

    pub(crate) async fn initialize(
        &self,
        target_name: &str,
        config: &TargetConfig,
    ) -> Result<(), DaemonClientError> {
        self.initialize_metadata(
            target_name,
            config.expected_daemon_name.as_deref(),
            config.expected_daemon_id.as_deref(),
        )
    }

    pub(crate) fn initialize_metadata(
        &self,
        target_name: &str,
        expected_name: Option<&str>,
        expected_id: Option<&str>,
    ) -> Result<(), DaemonClientError> {
        crate::target::ensure_expected_daemon_name(target_name, expected_name, &self.info.target)
            .and_then(|()| {
                crate::target::ensure_expected_daemon_id(
                    target_name,
                    expected_id,
                    &self.info.daemon_id,
                )
            })
            .map_err(DaemonClientError::ConnectionRejected)
    }

    pub(crate) async fn connect_io(
        target_name: &str,
        io: BoxedIo,
        broker_id: &str,
    ) -> Result<Self, DaemonClientError> {
        Self::connect_io_until(
            target_name,
            io,
            broker_id,
            tokio::time::Instant::now() + CONTROL_TIMEOUT,
        )
        .await
    }

    pub(crate) async fn connect_io_until(
        target_name: &str,
        io: BoxedIo,
        broker_id: &str,
        deadline: tokio::time::Instant,
    ) -> Result<Self, DaemonClientError> {
        Self::connect_authenticated_io_until(
            target_name,
            io,
            broker_id,
            deadline,
            PeerAuthentication::Plaintext,
        )
        .await
    }

    pub(crate) async fn connect_authenticated_io_until(
        target_name: &str,
        io: BoxedIo,
        broker_id: &str,
        deadline: tokio::time::Instant,
        authentication: PeerAuthentication,
    ) -> Result<Self, DaemonClientError> {
        let (handle, mut inbound, _state) = start_client(io, mux_config());
        let mut close_on_cancel = CandidateClose(Some(handle.clone()));
        let forward_routes = Arc::new(Mutex::new(HashMap::new()));

        let handshake_started = tokio::time::Instant::now();
        let (control, welcome) = tokio::time::timeout_at(deadline, async {
            let mut control = handle.open_stream().await?;
            write_hello(
                &mut control,
                &Hello {
                    min_minor: MIN_PROTOCOL_MINOR,
                    max_minor: MAX_PROTOCOL_MINOR,
                    broker_id: mux_broker_identity(broker_id),
                },
            )
            .await?;
            let welcome = read_welcome(&mut control).await?;
            Ok::<_, remote_exec_mux::MuxError>((control, welcome))
        })
        .await
        .map_err(|_| {
            transport_error(
                target_name,
                anyhow::anyhow!(
                    "mux handshake timed out at its connection admission deadline after {:?}",
                    handshake_started.elapsed()
                ),
            )
        })?
        .map_err(|error| match error {
            remote_exec_mux::MuxError::Protocol(_)
            | remote_exec_mux::MuxError::PeerRejected { .. }
            | remote_exec_mux::MuxError::Frame(_)
            | remote_exec_mux::MuxError::Codec(_) => DaemonClientError::ConnectionRejected(
                anyhow::Error::new(error)
                    .context(format!("daemon `{target_name}` rejected the mux handshake")),
            ),
            other => transport_error(target_name, other.into()),
        })?;
        let info = &welcome.metadata;
        let checked = (|| -> anyhow::Result<()> {
            authentication.verify_peer_id(&info.daemon_id)?;
            anyhow::ensure!(
                info.daemon_id == welcome.daemon_id,
                "daemon metadata identity differs from Welcome"
            );
            anyhow::ensure!(
                metadata_instance_id(&info.daemon_instance_id) == Some(welcome.instance_id.0),
                "daemon metadata instance differs from Welcome"
            );
            for bucket in [
                info.exec_yield_policy.exec_command,
                info.exec_yield_policy.write_stdin_poll,
                info.exec_yield_policy.write_stdin_input,
            ] {
                anyhow::ensure!(
                    bucket.min_ms <= bucket.max_ms
                        && (bucket.min_ms..=bucket.max_ms).contains(&bucket.default_ms),
                    "daemon advertised an invalid exec yield policy"
                );
            }
            Ok(())
        })();
        checked.map_err(DaemonClientError::ConnectionRejected)?;
        tracing::debug!(target = target_name, daemon_id = %info.daemon_id, ?authentication,
            "daemon identity admitted");
        handle
            .bind_protocol_minor(welcome.protocol_minor)
            .expect("a newly-created mux handle has no bound protocol minor");
        let dispatcher_routes = forward_routes.clone();
        tokio::spawn(async move {
            run_inbound_dispatcher(&mut inbound, dispatcher_routes).await;
        });
        close_on_cancel.0 = None;
        Ok(Self {
            handle,
            activation: Some((control, deadline)),
            info: Arc::new(welcome.metadata),
            connection_id: welcome.connection_id,
            forward_routes,
            connected_at: std::time::Instant::now(),
            active_operations: Arc::new(AtomicUsize::new(0)),
        })
    }

    pub(crate) async fn activate(&mut self) -> Result<(), DaemonClientError> {
        let Some((mut control, deadline)) = self.activation.take() else {
            return Err(DaemonClientError::Decode(anyhow::anyhow!(
                "daemon connection was already activated"
            )));
        };
        let mut close_on_cancel = CandidateClose(Some(self.handle.clone()));
        let minor = self.protocol_minor();
        tokio::time::timeout_at(deadline, async {
            write_message::<msg::Activate>(
                &mut control,
                &Activate {
                    connection_id: self.connection_id.clone(),
                },
            )
            .await
            .map_err(|error| transport_error("daemon", error.into()))?;
            let (kind, body) = read_frame(&mut control)
                .await
                .map_err(|error| transport_error("daemon", error.into()))?;
            if kind == MessageKind::Error {
                return Err(remote_wire_error(&body, minor));
            }
            if kind != MessageKind::Activated {
                return Err(DaemonClientError::ConnectionRejected(anyhow::anyhow!(
                    "unexpected daemon activation response {}",
                    kind.name()
                )));
            }
            let accepted: Activated = message_codec::decode::<msg::Activated>(&body, minor)
                .map_err(|error| DaemonClientError::ConnectionRejected(error.into()))?;
            if accepted.connection_id != self.connection_id {
                return Err(DaemonClientError::ConnectionRejected(anyhow::anyhow!(
                    "daemon activated another candidate connection"
                )));
            }
            tokio::io::AsyncWriteExt::shutdown(&mut control)
                .await
                .map_err(|error| transport_error("daemon", error.into()))?;
            Ok(())
        })
        .await
        .map_err(|_| {
            DaemonClientError::RequestTimeout(anyhow::anyhow!("daemon activation timed out"))
        })??;
        close_on_cancel.0 = None;
        Ok(())
    }

    pub(crate) fn daemon_id(&self) -> &str {
        &self.info.daemon_id
    }

    pub(crate) fn age(&self) -> Duration {
        self.connected_at.elapsed()
    }

    pub(crate) fn is_idle(&self) -> bool {
        self.active_operations.load(Ordering::Acquire) == 0
    }

    pub(crate) fn hold_activity(&self) -> Result<ActivityGuard, DaemonClientError> {
        self.active_operations
            .fetch_update(Ordering::AcqRel, Ordering::Acquire, |count| {
                (count != ROTATING).then(|| count + 1)
            })
            .map_err(|_| {
                DaemonClientError::Transport(anyhow::anyhow!("daemon connection is rotating"))
            })?;
        Ok(ActivityGuard(self.active_operations.clone()))
    }

    /// Close admission before the slot is cleared so a new stream cannot race
    /// the idle check.
    pub(crate) fn begin_rotation(&self) -> bool {
        self.active_operations
            .compare_exchange(0, ROTATING, Ordering::AcqRel, Ordering::Acquire)
            .is_ok()
    }

    pub(crate) fn supports_transcript_sink(&self) -> bool {
        self.info.supports_transcript_sink
    }
    pub(crate) fn supports_transfer_compression(&self) -> bool {
        self.info.supports_transfer_compression
    }

    pub(crate) async fn open_transfer_export(
        &self,
        open: &ExportOpen,
        deadline: tokio::time::Instant,
    ) -> Result<(TrackedMuxStream, Roots), DaemonClientError> {
        let minor = self.protocol_minor();
        tokio::time::timeout_at(deadline, async {
            let mut stream = self.open_stream().await?;
            write_message::<msg::ExportOpen>(&mut stream, open)
                .await
                .map_err(|error| DaemonClientError::Transport(error.into()))?;
            let (kind, body) = read_frame(&mut stream)
                .await
                .map_err(|error| DaemonClientError::Transport(error.into()))?;
            match kind {
                MessageKind::Roots => {
                    let roots = message_codec::decode::<msg::Roots>(&body, minor)
                        .map_err(|error| DaemonClientError::Decode(anyhow::Error::from(error)))?;
                    Ok((stream, roots))
                }
                MessageKind::Error => match TransferReply::decode(&body, minor) {
                    Ok(reply) => Err(DaemonClientError::Rpc {
                        error: reply.into_cause(),
                    }),
                    Err(error) => Err(DaemonClientError::Decode(error.into())),
                },
                other => Err(DaemonClientError::Decode(anyhow::anyhow!(
                    "unexpected transfer export response {}",
                    other.name()
                ))),
            }
        })
        .await
        .map_err(|_| {
            DaemonClientError::RequestTimeout(anyhow::anyhow!("transfer export setup timed out"))
        })?
    }

    pub(crate) async fn open_transfer_import(
        &self,
        open: &ImportOpen,
        deadline: tokio::time::Instant,
    ) -> Result<(TrackedMuxStream, TransferAccept), TransferImportError> {
        let minor = self.protocol_minor();
        tokio::time::timeout_at(deadline, async {
            let mut stream = self.open_stream().await?;
            write_message::<msg::ImportOpen>(&mut stream, open)
                .await
                .map_err(|error| DaemonClientError::Transport(error.into()))?;
            let (kind, body) = read_frame(&mut stream)
                .await
                .map_err(|error| DaemonClientError::Transport(error.into()))?;
            match kind {
                MessageKind::TransferAccept => {
                    let accept = message_codec::decode::<msg::TransferAccept>(&body, minor)
                        .map_err(|error| DaemonClientError::Decode(error.into()))?;
                    Ok((stream, accept))
                }
                MessageKind::Error => match TransferReply::decode(&body, minor)
                    .map_err(|error| DaemonClientError::Decode(error.into()))?
                {
                    TransferReply::Error(error) => Err(DaemonClientError::Rpc { error }.into()),
                    TransferReply::Failure(failure) => Err(TransferImportError::Failure(failure)),
                },
                other => Err(DaemonClientError::Decode(anyhow::anyhow!(
                    "unexpected transfer import response {}",
                    other.name()
                ))
                .into()),
            }
        })
        .await
        .map_err(|_| {
            DaemonClientError::RequestTimeout(anyhow::anyhow!("transfer import setup timed out"))
        })?
    }

    pub(crate) async fn open_transcript_sink(
        &self,
        public_session_id: &str,
        mode: remote_exec_proto::wire_contract::TranscriptOpenMode,
        from_offset: u64,
        gaps_from_offset: u64,
    ) -> Result<Option<(MuxStream, TranscriptOpenResult)>, DaemonClientError> {
        let minor = self.protocol_minor();
        if !self.supports_transcript_sink() {
            return Ok(None);
        }
        // A transcript manager keeps this stream while idle. It is reconstructible
        // from its saved cursor, so its lifetime must not defer idle rotation.
        let mut stream = self
            .handle
            .open_stream()
            .await
            .map_err(|error| DaemonClientError::Transport(error.into()))?;
        let abort = stream.abort_guard();
        write_message::<msg::TranscriptOpen>(
            &mut stream,
            &TranscriptOpen {
                public_session_id: public_session_id.to_string(),
                mode,
                from_offset,
                gaps_from_offset,
            },
        )
        .await
        .map_err(|error| DaemonClientError::Transport(error.into()))?;
        let (kind, body) = read_frame(&mut stream)
            .await
            .map_err(|error| DaemonClientError::Transport(error.into()))?;
        match kind {
            MessageKind::TranscriptOpenResult => {
                let result = message_codec::decode::<msg::TranscriptOpenResult>(&body, minor)
                    .map_err(|error| DaemonClientError::Decode(anyhow::Error::from(error)))?;
                abort.disarm();
                Ok(Some((stream, result)))
            }
            MessageKind::Error => {
                let error: remote_exec_proto::wire_contract::ErrorReply =
                    message_codec::decode::<msg::Error>(&body, minor)
                        .map_err(|error| DaemonClientError::Decode(anyhow::Error::from(error)))?;
                Err(DaemonClientError::Rpc {
                    error: remote_exec_mux::wire_to_domain(&error),
                })
            }
            other => Err(DaemonClientError::Decode(anyhow::anyhow!(
                "unexpected transcript sink response {}",
                other.name()
            ))),
        }
    }

    pub(crate) async fn open_stream(&self) -> Result<TrackedMuxStream, DaemonClientError> {
        let activity = self.hold_activity()?;
        let (inner, abort) = self.open_mux_stream().await?;
        Ok(TrackedMuxStream {
            abort: Some(abort),
            inner,
            _activity: activity,
        })
    }

    async fn open_mux_stream(
        &self,
    ) -> Result<(MuxStream, remote_exec_mux::StreamAbortGuard), DaemonClientError> {
        let inner = self
            .handle
            .open_stream()
            .await
            .map_err(|error| DaemonClientError::Transport(error.into()))?;
        let abort = inner.abort_guard();
        Ok((inner, abort))
    }

    pub(crate) fn state(&self) -> tokio::sync::watch::Receiver<remote_exec_mux::MuxState> {
        self.handle.state()
    }

    pub(crate) fn is_closed(&self) -> bool {
        self.handle.is_closed()
    }

    pub(crate) fn close(&self) {
        self.handle.close();
    }

    pub(crate) async fn wait_closed(&self) {
        self.handle.wait_closed().await;
    }

    pub(crate) async fn add_forward_route(
        &self,
        forward_id: String,
        sender: mpsc::Sender<InboundForward>,
    ) {
        self.forward_routes.lock().await.insert(forward_id, sender);
    }

    pub(crate) async fn remove_forward_route(&self, forward_id: &str) {
        self.forward_routes.lock().await.remove(forward_id);
    }

    pub(crate) async fn register_forward(
        &self,
        registration: &ForwardRegister,
    ) -> Result<Option<String>, DaemonClientError> {
        let ack: ForwardRegisterAck = self
            .forward_request::<msg::ForwardRegister, msg::ForwardRegisterAck>(
                registration,
                &registration.forward_id,
            )
            .await?;
        if let Some(error) = ack.error {
            return Err(DaemonClientError::Rpc {
                error: remote_exec_mux::wire_to_domain(&error),
            });
        }
        Ok(ack.listen_endpoint)
    }

    /// A cleanup backlog must not pin a link or defer ordinary idle rotation.
    /// Each attempt uses the ordinary control timeout, within the owner's total
    /// close deadline, without normal activity counters. Rotation may interrupt
    /// it; its target owner then retries.
    pub(crate) async fn remove_forward_cleanup(
        &self,
        forward_id: &str,
    ) -> Result<(), DaemonClientError> {
        let (mut stream, mut abort, result) = tokio::time::timeout(CONTROL_TIMEOUT, async {
            let mut stream = self
                .handle
                .open_stream()
                .await
                .map_err(|error| DaemonClientError::Transport(error.into()))?;
            let abort = stream.abort_guard();
            let result = Self::forward_exchange::<msg::ForwardRemove, msg::ForwardRemoveAck, _>(
                &mut stream,
                &ForwardRemove {
                    forward_id: forward_id.to_string(),
                },
                forward_id,
            )
            .await;
            Ok::<_, DaemonClientError>((stream, abort, result))
        })
        .await
        .map_err(|_| {
            DaemonClientError::RequestTimeout(anyhow::anyhow!("forward cleanup request timed out"))
        })??;
        if authoritative(&result) {
            finish_terminal(&mut abort, &mut stream, "forward removal").await;
        }
        result.map(|_| ())
    }

    async fn forward_request<Req: TlvMessage, Ack: TlvMessage>(
        &self,
        request: &Req::Payload,
        expected_forward_id: &str,
    ) -> Result<Ack::Payload, DaemonClientError>
    where
        Ack::Payload: ForwardAcknowledgement,
    {
        let (mut stream, result) = tokio::time::timeout(CONTROL_TIMEOUT, async {
            let mut stream = self.open_stream().await?;
            let result =
                Self::forward_exchange::<Req, Ack, _>(&mut stream, request, expected_forward_id)
                    .await;
            Ok::<_, DaemonClientError>((stream, result))
        })
        .await
        .map_err(|_| {
            DaemonClientError::RequestTimeout(anyhow::anyhow!(
                "forward management request timed out"
            ))
        })??;
        if authoritative(&result) {
            stream.finish_terminal().await;
        }
        result
    }

    async fn forward_exchange<Req: TlvMessage, Ack: TlvMessage, S>(
        stream: &mut S,
        request: &Req::Payload,
        expected_forward_id: &str,
    ) -> Result<Ack::Payload, DaemonClientError>
    where
        Ack::Payload: ForwardAcknowledgement,
        S: FrameRead + FrameWrite + Unpin,
    {
        write_message::<Req>(stream, request)
            .await
            .map_err(|error| DaemonClientError::Transport(error.into()))?;
        let minor = FrameRead::protocol_minor(stream);
        let (kind, body) = read_frame(stream)
            .await
            .map_err(|error| DaemonClientError::Transport(error.into()))?;
        if kind == MessageKind::Error {
            return Err(remote_wire_error(&body, minor));
        }
        if kind != Ack::KIND {
            return Err(DaemonClientError::Decode(anyhow::anyhow!(
                "unexpected forward acknowledgement {}",
                kind.name()
            )));
        }
        let value = message_codec::decode::<Ack>(&body, minor)
            .map_err(|error| DaemonClientError::Decode(error.into()))?;
        if value.forward_id() != expected_forward_id {
            return Err(DaemonClientError::Decode(anyhow::anyhow!(
                "forward acknowledgement belongs to another forward"
            )));
        }
        Ok(value)
    }

    pub(crate) fn info(&self) -> &remote_exec_proto::rpc::TargetInfoResponse {
        &self.info
    }

    pub(crate) fn cached_info(&self) -> Arc<remote_exec_proto::rpc::TargetInfoResponse> {
        self.info.clone()
    }

    #[cfg(test)]
    pub(crate) async fn ping(&self) -> Result<(), DaemonClientError> {
        self.ping_with_timeout(CONTROL_TIMEOUT).await
    }

    pub(crate) async fn ping_with_timeout(
        &self,
        timeout: Duration,
    ) -> Result<(), DaemonClientError> {
        self.handle
            .ping(timeout)
            .await
            .map_err(|error| transport_error("daemon", error.into()))
    }

    pub(crate) async fn attach_exec(
        &self,
        resume: &ExecResume,
    ) -> Result<crate::exec_stream::ExecStream, DaemonClientError> {
        let mut stream = self.open_stream().await?;
        write_message::<msg::ExecOpen>(&mut stream, &ExecOpen::Resume(resume.clone()))
            .await
            .map_err(|error| DaemonClientError::Transport(error.into()))?;
        let _: remote_exec_proto::rpc::ExecControlResponse = read_exec_opened(&mut stream).await?;
        let (stream, abort, activity) = stream.into_operation_parts();
        Self::finish_exec_stream(stream, abort, activity).await
    }
    async fn finish_exec_stream(
        mut stream: remote_exec_mux::Framed<impl AsyncRead + AsyncWrite + Send + Unpin + 'static>,
        mut abort: remote_exec_mux::StreamAbortGuard,
        activity: ActivityGuard,
    ) -> Result<crate::exec_stream::ExecStream, DaemonClientError> {
        let minor = stream.protocol_minor();
        let (kind, body) = read_frame(&mut stream)
            .await
            .map_err(|error| DaemonClientError::Transport(error.into()))?;
        if kind == MessageKind::Error {
            return Err(remote_wire_error(&body, minor));
        }
        let first = decode_exec_event(kind, body, minor)?;
        let (mut reader, mut writer) = stream.into_split();
        let (events, event_rx) = mpsc::channel(EXEC_EVENT_QUEUE_CAPACITY);
        let (progress, mut updates) = tokio::sync::watch::channel(0u64);
        let task = tokio::spawn(async move {
            use crate::exec_stream::ExecEvent;
            let _activity = activity;
            let mut event = Some(first);
            let mut flushing = false;
            let interrupted = loop {
                tokio::select! {
                    permit = events.reserve(), if event.is_some() => {
                        let Ok(permit) = permit else { return; };
                        let next = event.take().unwrap();
                        let terminal = matches!(next, ExecEvent::Terminal(_) | ExecEvent::ReadFailure(_));
                        let interrupted = matches!(next, ExecEvent::Interrupted(_));
                        permit.send(next);
                        if terminal {
                            finish_terminal(&mut abort, &mut writer, "exec terminal").await;
                            return;
                        }
                        if interrupted { return; }
                    }
                    frame = read_frame(&mut reader), if event.is_none() => {
                        event = Some(match frame {
                            Ok((kind, body)) => decode_exec_event(kind, body, minor)
                                .unwrap_or_else(ExecEvent::interrupted),
                            Err(error) => ExecEvent::interrupted(DaemonClientError::Transport(
                                anyhow::Error::new(error).context("reading exec output event")
                            )),
                        });
                    }
                    result = remote_exec_mux::flush_frame(&mut writer), if flushing => {
                        if let Err(error) = result {
                            break DaemonClientError::Transport(
                                anyhow::Error::new(error).context("sending exec saved progress")
                            );
                        }
                        flushing = false;
                    }
                    changed = updates.changed(), if !flushing => {
                        if changed.is_err() { return; }
                        let through = *updates.borrow_and_update();
                        let message = message_codec::encode::<msg::ExecProgress>(
                            &ExecProgress { through_offset: through }, minor
                        ).expect("exec progress is a single baseline u64");
                        if let Err(error) = writer.enqueue_encoded(message) {
                            break DaemonClientError::Decode(
                                anyhow::Error::new(error).context("preparing exec saved progress")
                            );
                        }
                        flushing = true;
                    }
                }
            };
            // A complete inbound frame stays authoritative after the writer fails.
            if let Some(pending) = event {
                let ends_stream = matches!(
                    pending,
                    ExecEvent::Terminal(_) | ExecEvent::ReadFailure(_) | ExecEvent::Interrupted(_)
                );
                if events.send(pending).await.is_err() || ends_stream {
                    return;
                }
            }
            let _ = events.send(ExecEvent::interrupted(interrupted)).await;
        });
        Ok(crate::exec_stream::ExecStream::new(
            event_rx, progress, task,
        ))
    }
    pub(crate) async fn exec_write(
        &self,
        request: &remote_exec_proto::rpc::ExecWriteRequest,
        timeout: Duration,
    ) -> Result<remote_exec_proto::rpc::ExecControlResponse, DaemonClientError> {
        tokio::time::timeout(timeout, async {
            let stream = self.open_stream().await?;
            let (stream, _activity) = stream.into_inner_for_io();
            remote_exec_mux::exec::exec_write(stream, request)
                .await
                .map_err(map_rpc_error)
        })
        .await
        .map_err(|_| {
            DaemonClientError::RequestTimeout(anyhow::anyhow!("exec control request timed out"))
        })?
    }

    pub(crate) async fn exec_interrupt(
        &self,
        request: &ExecInterruptRequest,
        fallback: &remote_exec_proto::rpc::ExecWriteRequest,
        timeout: Duration,
    ) -> Result<remote_exec_proto::rpc::ExecControlResponse, DaemonClientError> {
        if self.protocol_minor() < 3 {
            return self.exec_write(fallback, timeout).await;
        }
        self.exec_control::<msg::ExecInterruptRequest, msg::ExecInterruptResponse>(request, timeout)
            .await
    }

    pub(crate) async fn start_exec(
        &self,
        request: remote_exec_proto::rpc::ExecStartRequest,
        timeout: Duration,
    ) -> Result<PendingExecStart, DaemonClientError> {
        let deadline = tokio::time::Instant::now() + timeout;
        let activity = self.hold_activity()?;
        let (stream, response, abort, activity) = tokio::time::timeout_at(deadline, async move {
            let (mut stream, abort) = self.open_mux_stream().await?;
            write_message::<msg::ExecOpen>(&mut stream, &ExecOpen::Start(request))
                .await
                .map_err(|error| DaemonClientError::Transport(error.into()))?;
            let response = read_exec_opened(&mut stream).await?;
            Ok::<_, DaemonClientError>((stream, response, abort, activity))
        })
        .await
        .map_err(|_| {
            DaemonClientError::RequestTimeout(anyhow::anyhow!(
                "exec start initialization timed out"
            ))
        })??;
        Ok(PendingExecStart {
            response,
            stream,
            deadline,
            _activity: activity,
            abort,
        })
    }

    pub(crate) async fn exec_stop(
        &self,
        request: &ExecStop,
        timeout: Duration,
    ) -> Result<ExecStopped, DaemonClientError> {
        self.exec_control::<msg::ExecStop, msg::ExecStopped>(request, timeout)
            .await
    }
    pub(crate) async fn exec_release(
        &self,
        request: &ExecRelease,
        timeout: Duration,
    ) -> Result<ExecReleased, DaemonClientError> {
        self.exec_control::<msg::ExecRelease, msg::ExecReleased>(request, timeout)
            .await
    }
    async fn exec_control<Req: TlvMessage, Resp: TlvMessage>(
        &self,
        request: &Req::Payload,
        timeout: Duration,
    ) -> Result<Resp::Payload, DaemonClientError> {
        let minor = self.protocol_minor();
        let (mut stream, result) = tokio::time::timeout(timeout, async {
            let mut stream = self.open_stream().await?;
            write_message::<Req>(&mut stream, request)
                .await
                .map_err(|error| DaemonClientError::Transport(error.into()))?;
            let (kind, body) = read_frame(&mut stream)
                .await
                .map_err(|error| DaemonClientError::Transport(error.into()))?;
            let result = if kind == MessageKind::Error {
                Err(remote_wire_error(&body, minor))
            } else if kind != Resp::KIND {
                Err(DaemonClientError::Decode(anyhow::anyhow!(
                    "unexpected exec control response"
                )))
            } else {
                message_codec::decode::<Resp>(&body, minor)
                    .map_err(|error| DaemonClientError::Decode(error.into()))
            };
            Ok::<_, DaemonClientError>((stream, result))
        })
        .await
        .map_err(|_| {
            DaemonClientError::RequestTimeout(anyhow::anyhow!("exec control request timed out"))
        })??;
        if authoritative(&result) {
            stream.finish_terminal().await;
        }
        result
    }

    pub(crate) async fn rpc_with_timeout<R: Rpc>(
        &self,
        request: &RpcRequest<R>,
        timeout: Duration,
    ) -> Result<RpcResponse<R>, DaemonClientError> {
        self.rpc_decode_with_timeout::<R, _>(request, timeout, |body, minor| {
            message_codec::decode::<R::ResponseMessage>(&body, minor)
        })
        .await
    }

    async fn open_read_request<M: TlvMessage>(
        &self,
        request: &M::Payload,
        deadline: tokio::time::Instant,
        idle_timeout: Duration,
    ) -> Result<(TrackedMuxStream, remote_exec_mux::StreamAbortGuard), DaemonClientError> {
        tokio::time::timeout_at(deadline, async {
            let mut stream = self.open_stream().await?;
            let abort = stream.take_abort_guard();
            write_message::<M>(&mut stream, request)
                .await
                .map_err(|error| DaemonClientError::Transport(error.into()))?;
            stream.inner.set_read_idle_timeout(deadline, idle_timeout);
            Ok((stream, abort))
        })
        .await
        .map_err(|error| DaemonClientError::RequestTimeout(error.into()))?
    }

    pub(crate) async fn image_read_with_timeout(
        &self,
        request: &remote_exec_proto::rpc::ImageReadRequest,
        deadline: tokio::time::Instant,
        idle_timeout: Duration,
    ) -> Result<crate::image_data::ImageData, DaemonClientError> {
        let (mut stream, mut abort) = self
            .open_read_request::<msg::ImageReadRequest>(request, deadline, idle_timeout)
            .await?;
        let result = remote_exec_mux::image::read_image_response(
            &mut stream,
            remote_exec_host::image::MAX_IMAGE_BYTES,
        )
        .await
        .map(crate::image_data::ImageData::from)
        .map_err(map_streaming_error);
        finish_terminal_result(&mut abort, &mut stream, result, "image read RPC").await
    }

    pub(crate) async fn file_read_with_timeout(
        &self,
        request: &remote_exec_proto::rpc::FileReadRequest,
        max_response_bytes: u64,
        deadline: tokio::time::Instant,
        idle_timeout: Duration,
    ) -> Result<remote_exec_proto::rpc::FileReadResponse, DaemonClientError> {
        let (mut stream, mut abort) = self
            .open_read_request::<msg::FileReadRequest>(request, deadline, idle_timeout)
            .await?;
        let result =
            remote_exec_mux::file::read_file_response(&mut stream, max_response_bytes).await;
        if let Err(RpcError::Local(error)) = result {
            // The producer may still be sending. The abort guard resets this stream.
            return Err(DaemonClientError::Rpc {
                error: error.with_extension(
                    "path",
                    remote_exec_proto::id_tlv::extensions::ExtensionValue::string(&request.path),
                ),
            });
        }
        finish_terminal_result(
            &mut abort,
            &mut stream,
            result.map_err(map_streaming_error),
            "file read RPC",
        )
        .await
    }

    pub(crate) async fn file_write_with_timeout(
        &self,
        request: &remote_exec_proto::rpc::FileWriteRequest,
        deadline: tokio::time::Instant,
        idle_timeout: Duration,
    ) -> Result<remote_exec_proto::rpc::FileWriteResponse, DaemonClientError> {
        let stream = tokio::time::timeout_at(deadline, self.open_stream())
            .await
            .map_err(|error| DaemonClientError::RequestTimeout(error.into()))??;
        let (stream, _activity) = stream.into_inner_for_io();
        remote_exec_mux::file::file_write_with_timeout(stream, request, deadline, idle_timeout)
            .await
            .map_err(map_streaming_error)
    }

    async fn rpc_decode_with_timeout<R: Rpc, T>(
        &self,
        request: &RpcRequest<R>,
        timeout: Duration,
        decode: impl FnOnce(Bytes, u16) -> Result<T, CodecError>,
    ) -> Result<T, DaemonClientError> {
        let (mut stream, mut abort, result) =
            tokio::time::timeout(timeout, self.rpc_inner::<R, T>(request, decode))
                .await
                .map_err(|_| {
                    DaemonClientError::RequestTimeout(anyhow::anyhow!(
                        "{:?} RPC timed out after {timeout:?}",
                        R::OPERATION
                    ))
                })??;
        finish_terminal_result(&mut abort, &mut stream, result, "RPC reply").await
    }

    async fn rpc_inner<R: Rpc, T>(
        &self,
        request: &RpcRequest<R>,
        decode: impl FnOnce(Bytes, u16) -> Result<T, CodecError>,
    ) -> Result<
        (
            TrackedMuxStream,
            remote_exec_mux::StreamAbortGuard,
            Result<T, DaemonClientError>,
        ),
        DaemonClientError,
    > {
        let mut stream = self.open_stream().await?;
        let abort = stream.take_abort_guard();
        write_request::<R>(&mut stream.inner, request)
            .await
            .map_err(|error| DaemonClientError::Transport(error.into()))?;
        let result = match read_response::<R>(&mut stream.inner).await {
            Ok(body) => decode(body.into(), FrameRead::protocol_minor(&stream))
                .map_err(|error| RpcError::Protocol(format!("invalid response body: {error}"))),
            Err(error) => Err(error),
        };
        Ok((stream, abort, result.map_err(map_rpc_error)))
    }
}

struct CandidateClose(Option<MuxHandle>);
impl Drop for CandidateClose {
    fn drop(&mut self) {
        if let Some(handle) = &self.0 {
            handle.close();
        }
    }
}

impl Drop for DaemonLink {
    fn drop(&mut self) {
        self.handle.close();
    }
}

async fn read_exec_opened(
    stream: &mut impl FrameRead,
) -> Result<remote_exec_proto::rpc::ExecControlResponse, DaemonClientError> {
    let minor = FrameRead::protocol_minor(stream);
    let (kind, body) = read_frame(stream)
        .await
        .map_err(|error| DaemonClientError::Transport(error.into()))?;
    if kind == MessageKind::Error {
        return Err(remote_wire_error(&body, minor));
    }
    if kind != MessageKind::ExecOpened {
        return Err(DaemonClientError::Decode(anyhow::anyhow!(
            "expected ExecOpened"
        )));
    }
    message_codec::decode::<msg::ExecOpened>(&body, minor)
        .map_err(|error| DaemonClientError::Decode(error.into()))
}
const EXEC_EVENT_QUEUE_CAPACITY: usize = 64;

fn decode_exec_event(
    kind: MessageKind,
    body: Vec<u8>,
    minor: u16,
) -> Result<crate::exec_stream::ExecEvent, DaemonClientError> {
    use crate::exec_stream::ExecEvent;
    let body = bytes::Bytes::from(body);
    let malformed = |error: CodecError| {
        DaemonClientError::Decode(
            anyhow::Error::new(error).context(format!("decoding exec {} event", kind.name())),
        )
    };
    match kind {
        MessageKind::ReplayInfo => message_codec::decode::<msg::ReplayInfo>(&body, minor)
            .map(ExecEvent::Replay)
            .map_err(malformed),
        MessageKind::ExecOutputChunk => {
            let chunk =
                remote_exec_proto::generated::wire_tlv::ExecOutputChunkView::decode(&body, minor)
                    .map_err(malformed)?;
            Ok(ExecEvent::Output {
                from_offset: chunk.from_offset,
                text: body.slice_ref(chunk.text.as_bytes()),
            })
        }
        MessageKind::ExecGap => message_codec::decode::<msg::ExecGap>(&body, minor)
            .map(ExecEvent::Gap)
            .map_err(malformed),
        MessageKind::ExecTerminal => message_codec::decode::<msg::ExecTerminal>(&body, minor)
            .map(|terminal| ExecEvent::Terminal(terminal.into()))
            .map_err(malformed),
        MessageKind::ExecReadFailure => message_codec::decode::<msg::ExecReadFailure>(&body, minor)
            .map(|failure| ExecEvent::ReadFailure(Box::new(failure)))
            .map_err(malformed),
        MessageKind::Error => Err(remote_wire_error(&body, minor)),
        _ => Err(DaemonClientError::Decode(anyhow::anyhow!(
            "unexpected exec frame {}",
            kind.name()
        ))),
    }
}

async fn run_inbound_dispatcher(
    inbound: &mut mpsc::Receiver<MuxStream>,
    routes: Arc<Mutex<HashMap<String, mpsc::Sender<InboundForward>>>>,
) {
    const MAX_PENDING_PREFACES: usize = 64;
    let mut pending = tokio::task::JoinSet::new();
    loop {
        let mut stream = tokio::select! {
            completed = pending.join_next(), if !pending.is_empty() => {
                if let Some(Err(error)) = completed {
                    tracing::debug!(%error, "inbound mux preface task ended");
                }
                continue;
            }
            stream = inbound.recv() => {
                let Some(stream) = stream else { break; };
                stream
            }
        };
        let minor = stream.protocol_minor();
        if pending.len() >= MAX_PENDING_PREFACES {
            stream.abort_handle().abort();
            tracing::debug!("rejecting inbound mux stream: too many pending prefaces");
            continue;
        }
        let routes = routes.clone();
        let abort = stream.abort_guard();
        pending.spawn(async move {
        match tokio::time::timeout(CONTROL_TIMEOUT, read_frame(&mut stream)).await {
            Err(_) => tracing::debug!("inbound mux stream preface timed out"),
            Ok(result) => match result {
            Ok((MessageKind::ForwardAccept, body)) => {
                match message_codec::decode::<msg::ForwardAccept>(&body, minor) {
                    Ok(accept) => {
                        let sender = routes.lock().await.get(&accept.forward_id).cloned();
                        if let Some(sender) = sender {
                            if let Err(error) = sender.try_send(InboundForward { stream, accept, abort }) {
                                tracing::debug!(%error, "forward route unavailable; rejecting stream");
                            }
                        } else {
                            tracing::debug!(
                                forward_id = %accept.forward_id,
                                "forward accept for an unknown route"
                            );
                        }
                    }
                    Err(error) => {
                        tracing::debug!(%error, "invalid ForwardAccept preface");
                    }
                }
            }
            Ok((kind, _)) => {
                tracing::debug!("unexpected inbound mux stream {}", kind.name());
            }
            Err(error) => {
                tracing::debug!(%error, "inbound mux stream preface failed");
            }
            }
        }
        });
    }
}

fn transport_error(target_name: &str, error: anyhow::Error) -> DaemonClientError {
    DaemonClientError::Transport(
        error.context(format!("daemon mux connection to `{target_name}` failed")),
    )
}

async fn connect_transport(
    config: &TargetConfig,
    address: &str,
    _broker_id: &str,
) -> Result<(BoxedIo, PeerAuthentication), DaemonClientError> {
    let url = reqwest::Url::parse(address)
        .map_err(|error| transport_error("daemon", anyhow::Error::new(error)))?;
    let host = url
        .host_str()
        .context("target address is missing a host")
        .map_err(|error| transport_error("daemon", error))?
        .trim_start_matches('[')
        .trim_end_matches(']')
        .to_string();
    let port = url
        .port_or_known_default()
        .context("target address is missing a port")
        .map_err(|error| transport_error("daemon", error))?;
    let socket_address = if host.contains(':') {
        format!("[{host}]:{port}")
    } else {
        format!("{host}:{port}")
    };
    let connect = tokio::time::timeout(
        config.timeouts.connect_timeout(),
        remote_exec_util::connect_tcp(socket_address.as_str()),
    )
    .await
    .map_err(|_| {
        transport_error(
            "daemon",
            anyhow::anyhow!(
                "daemon mux connect timed out after {:?}",
                config.timeouts.connect_timeout()
            ),
        )
    })?
    .map_err(|error| transport_error("daemon", error.into()))?;
    connect
        .set_nodelay(true)
        .map_err(|error| transport_error("daemon", error.into()))?;

    match config.transport_kind() {
        crate::config::TargetTransportKind::Http => Ok((
            Box::new(connect) as Box<dyn BoxedIoStream>,
            PeerAuthentication::Plaintext,
        )),
        crate::config::TargetTransportKind::Https => {
            #[cfg(feature = "broker-tls")]
            {
                let connector = crate::broker_tls::build_daemon_tls_connector(
                    config,
                    &mux_broker_identity(_broker_id),
                )
                .await
                .map_err(|error| transport_error("daemon", error))?;
                let server_name = rustls::pki_types::ServerName::try_from(host.clone())
                    .with_context(|| format!("invalid TLS server name `{host}`"))
                    .map_err(|error| transport_error("daemon", error))?;
                let tls = tokio::time::timeout(
                    config.timeouts.connect_timeout(),
                    connector.connect(server_name, connect),
                )
                .await
                .map_err(|_| {
                    transport_error(
                        "daemon",
                        anyhow::anyhow!("daemon mux TLS handshake timed out"),
                    )
                })?
                .map_err(|error| {
                    let error = anyhow::Error::new(error);
                    if error
                        .downcast_ref::<std::io::Error>()
                        .is_some_and(|io_error| io_error.kind() == std::io::ErrorKind::InvalidData)
                    {
                        DaemonClientError::ConnectionRejected(error.context(format!(
                            "TLS certificate or peer handshake validation failed for `{address}`"
                        )))
                    } else {
                        transport_error("daemon", error)
                    }
                })?;
                let certificate = tls
                    .get_ref()
                    .1
                    .peer_certificates()
                    .and_then(|certificates| certificates.first())
                    .context("TLS daemon did not present a certificate")
                    .map_err(DaemonClientError::ConnectionRejected)?;
                let peer_id = remote_exec_pki::required_principal_id(
                    certificate.as_ref(),
                    remote_exec_pki::Principal::Daemon(String::new()),
                    "server",
                )
                .map_err(DaemonClientError::ConnectionRejected)?;
                Ok((
                    Box::new(tls) as Box<dyn BoxedIoStream>,
                    PeerAuthentication::MutualTls { peer_id },
                ))
            }
            #[cfg(not(feature = "broker-tls"))]
            {
                Err(transport_error(
                    "daemon",
                    anyhow::anyhow!(
                        "https:// support requires the remote-exec-broker `broker-tls` Cargo feature"
                    ),
                ))
            }
        }
    }
}

fn mux_config() -> Config {
    Config::default()
}

fn metadata_instance_id(value: &str) -> Option<[u8; 16]> {
    let mut bytes = [0u8; 16];
    if let Some(raw) = value.strip_prefix("inst_") {
        let raw = raw.as_bytes();
        if raw.len() != 32 {
            return None;
        }
        for (byte, pair) in bytes.iter_mut().zip(raw.chunks_exact(2)) {
            *byte = (canonical_hex_digit(pair[0])? << 4) | canonical_hex_digit(pair[1])?;
        }
    } else {
        // Older C++ daemons send a decimal millisecond counter and mirror its
        // first sixteen bytes in Welcome. Keep the full string as the identity.
        if value.is_empty() || !value.bytes().all(|byte| byte.is_ascii_digit()) {
            return None;
        }
        let len = bytes.len().min(value.len());
        bytes[..len].copy_from_slice(&value.as_bytes()[..len]);
    }
    Some(bytes)
}

fn canonical_hex_digit(value: u8) -> Option<u8> {
    match value {
        b'0'..=b'9' => Some(value - b'0'),
        b'a'..=b'f' => Some(value - b'a' + 10),
        _ => None,
    }
}

#[cfg(test)]
pub(crate) fn test_metadata(
    daemon_id: &str,
    instance_id: &str,
) -> remote_exec_proto::rpc::TargetInfoResponse {
    remote_exec_proto::rpc::TargetInfoResponse {
        exec_yield_policy: remote_exec_host::config::YieldTimeConfig::default().into(),
        target: daemon_id.into(),
        daemon_id: test_identity_id(daemon_id),
        daemon_instance_id: instance_id.into(),
        identity: remote_exec_proto::rpc::DaemonIdentity {
            daemon_version: "test".into(),
            hostname: "test".into(),
            platform: "test".into(),
            arch: "test".into(),
        },
        capabilities: remote_exec_proto::rpc::TargetCapabilities {
            supports_exec: true,
            supports_apply_patch: true,
            supports_pty: false,
            supports_port_forward: true,
            supports_file_tools: true,
            supports_transfer: None,
        },
        supports_image_read: true,
        supports_transfer_compression: false,
        supports_transcript_sink: true,
    }
}

#[cfg(test)]
pub(crate) fn test_identity_id(label: &str) -> String {
    if remote_exec_proto::identity::is_canonical_uuid(label) {
        label.to_owned()
    } else {
        uuid::Uuid::new_v5(&uuid::Uuid::NAMESPACE_OID, label.as_bytes()).to_string()
    }
}

#[cfg(test)]
fn hex_id(bytes: &[u8; 16]) -> String {
    const DIGITS: &[u8; 16] = b"0123456789abcdef";
    let mut text = String::with_capacity(32);
    for byte in bytes {
        text.push(DIGITS[(byte >> 4) as usize] as char);
        text.push(DIGITS[(byte & 0x0f) as usize] as char);
    }
    text
}

fn remote_wire_error(body: &[u8], minor: u16) -> DaemonClientError {
    match message_codec::decode::<msg::Error>(body, minor) {
        Ok(error) => DaemonClientError::Rpc {
            error: remote_exec_mux::wire_to_domain(&error),
        },
        Err(error) => DaemonClientError::Decode(anyhow::Error::from(error)),
    }
}

#[cfg(test)]
mod inbound_tests {
    use super::*;
    use tokio::io::AsyncWriteExt;

    async fn check_routes(partial_preface: bool) {
        let (client_io, server_io) = tokio::io::duplex(1024 * 1024);
        let (client, mut inbound, _) = start_client(Box::new(client_io), Config::default());
        let (server, _incoming, _) =
            remote_exec_mux::start_server(Box::new(server_io), Config::default());
        let (blocked_tx, mut blocked_rx) = mpsc::channel(1);
        let (ready_tx, mut ready_rx) = mpsc::channel(1);
        let routes = Arc::new(Mutex::new(HashMap::from([
            ("blocked".to_string(), blocked_tx),
            ("ready".to_string(), ready_tx),
        ])));
        let dispatcher = tokio::spawn(async move {
            run_inbound_dispatcher(&mut inbound, routes).await;
        });
        let mut held = Vec::new();
        if partial_preface {
            let mut stream = server.open_stream().await.unwrap();
            stream.write_all(&[0x80]).await.unwrap();
            held.push(stream);
        } else {
            for sequence in 0..2 {
                let mut stream = server.open_stream().await.unwrap();
                write_message::<msg::ForwardAccept>(
                    &mut stream,
                    &ForwardAccept {
                        forward_id: "blocked".into(),
                        stream_seq: sequence,
                        peer: "127.0.0.1:1234".into(),
                    },
                )
                .await
                .unwrap();
                held.push(stream);
            }
        }
        let mut healthy = server.open_stream().await.unwrap();
        write_message::<msg::ForwardAccept>(
            &mut healthy,
            &ForwardAccept {
                forward_id: "ready".into(),
                stream_seq: 10,
                peer: "127.0.0.1:1234".into(),
            },
        )
        .await
        .unwrap();
        let accepted = tokio::time::timeout(Duration::from_secs(2), ready_rx.recv())
            .await
            .expect("a blocked stream or route must not prevent another route dispatch")
            .unwrap();
        assert_eq!(accepted.accept.forward_id, "ready");
        if !partial_preface {
            assert_eq!(blocked_rx.len(), 1);
            let _ = blocked_rx.recv().await;
        }
        client.close();
        server.close();
        dispatcher.abort();
    }

    #[tokio::test]
    async fn partial_preface_does_not_block_other_forward_routes() {
        check_routes(true).await;
    }

    #[tokio::test]
    async fn congested_route_does_not_block_other_forward_routes() {
        check_routes(false).await;
    }

    #[tokio::test]
    async fn rejected_prefaces_reclaim_capacity_without_closing_the_link() {
        let (client_io, server_io) = tokio::io::duplex(64 * 1024);
        let (client, mut inbound, _) = start_client(Box::new(client_io), Config::default());
        let (server, _incoming, _) =
            remote_exec_mux::start_server(Box::new(server_io), Config::default());
        let (sender, mut ready) = mpsc::channel(1);
        let routes = Arc::new(Mutex::new(HashMap::from([("ready".into(), sender)])));
        let dispatcher = tokio::spawn(async move {
            run_inbound_dispatcher(&mut inbound, routes).await;
        });

        let mut held = Vec::new();
        for _ in 0..65 {
            let mut stream = server.open_stream().await.unwrap();
            stream.write_all(&[0x80]).await.unwrap();
            held.push(stream);
        }
        let excess = held.pop().unwrap();
        tokio::time::timeout(Duration::from_secs(3), excess.abort_handle().closed())
            .await
            .expect("the sixty-fifth pending preface must be rejected");
        assert!(
            held.iter()
                .all(|stream| !stream.get_ref().get_ref().is_closed())
        );
        client.ping(Duration::from_secs(2)).await.unwrap();

        tokio::time::timeout(CONTROL_TIMEOUT + Duration::from_secs(3), async {
            for stream in &held {
                stream.abort_handle().closed().await;
            }
        })
        .await
        .expect("partial prefaces must time out and release admission");

        for forward_id in ["unknown", "ready"] {
            let mut stream = server.open_stream().await.unwrap();
            write_message::<msg::ForwardAccept>(
                &mut stream,
                &ForwardAccept {
                    forward_id: forward_id.into(),
                    stream_seq: 1,
                    peer: "127.0.0.1:1234".into(),
                },
            )
            .await
            .unwrap();
            if forward_id == "unknown" {
                tokio::time::timeout(Duration::from_secs(3), stream.abort_handle().closed())
                    .await
                    .unwrap();
                assert!(ready.is_empty());
            } else {
                let accepted = tokio::time::timeout(Duration::from_secs(3), ready.recv())
                    .await
                    .unwrap()
                    .unwrap();
                assert_eq!(accepted.accept.forward_id, "ready");
            }
        }
        client.ping(Duration::from_secs(2)).await.unwrap();
        server.close();
        client.close();
        tokio::time::timeout(Duration::from_secs(3), dispatcher)
            .await
            .unwrap()
            .unwrap();
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::config::{TargetConfig, TargetTimeoutConfig};
    use remote_exec_proto::wire_contract::{ForwardProtocol, ForwardRegister, ForwardRole};

    #[tokio::test]
    async fn handshake_rejection_reports_received_and_expected_major() {
        use remote_exec_proto::generated::contract::PROTOCOL_MAJOR;
        use remote_exec_proto::handshake::protocol_preface;

        let (client, server) = tokio::io::duplex(64 * 1024);
        let (_handle, mut inbound, _) =
            remote_exec_mux::start_server(Box::new(server), mux_config());
        let connecting = tokio::spawn(DaemonLink::connect_io(
            "wrong-major",
            Box::new(client),
            "broker",
        ));
        let mut control = inbound.recv().await.unwrap();
        remote_exec_mux::read_hello(&mut control).await.unwrap();
        let mut preface = protocol_preface();
        let major = PROTOCOL_MAJOR ^ 1;
        preface[8..].copy_from_slice(&major.to_le_bytes());
        remote_exec_mux::write_frame(&mut control, MessageKind::Welcome, &preface)
            .await
            .unwrap();

        let Err(error @ DaemonClientError::ConnectionRejected(_)) = connecting.await.unwrap()
        else {
            panic!("broker must reject an incompatible Welcome");
        };
        let message = error.to_string();
        assert!(message.contains("wrong-major"), "{message}");
        assert!(
            message.contains(&format!(
                "unsupported protocol major: received {major}, expected {PROTOCOL_MAJOR}"
            )),
            "{message}"
        );
    }

    #[tokio::test]
    async fn silent_peer_cannot_hold_mux_handshake_open() {
        let (io, mut peer) = tokio::io::duplex(64 * 1024);
        let result = tokio::time::timeout(
            super::CONTROL_TIMEOUT + std::time::Duration::from_secs(2),
            DaemonLink::connect_io("silent-daemon", Box::new(io), "broker"),
        )
        .await
        .expect("handshake must have a deadline");
        let error = match result {
            Ok(_) => panic!("silent peer must not complete the handshake"),
            Err(error) => error,
        };
        assert!(
            error.to_string().contains("mux handshake timed out"),
            "{error}"
        );

        let mut sent = Vec::new();
        tokio::time::timeout(
            std::time::Duration::from_secs(2),
            tokio::io::AsyncReadExt::read_to_end(&mut peer, &mut sent),
        )
        .await
        .expect("timed-out handshake must release its socket")
        .unwrap();
        assert!(!sent.is_empty(), "broker must have attempted Hello");
    }

    #[tokio::test]
    async fn mux_handshake_timeout_reports_the_passed_admission_deadline() {
        let (io, _peer) = tokio::io::duplex(64 * 1024);
        let deadline = tokio::time::Instant::now() + Duration::from_millis(40);
        let result =
            DaemonLink::connect_io_until("short-deadline-daemon", Box::new(io), "broker", deadline)
                .await;
        let error = match result {
            Ok(_) => panic!("silent peer must reach the supplied deadline"),
            Err(error) => error,
        };
        let message = error.to_string();
        assert!(
            message.contains("connection admission deadline"),
            "{message}"
        );
        assert!(message.contains("mux handshake timed out"), "{message}");
        assert!(
            !message.contains(&format!("{CONTROL_TIMEOUT:?}")),
            "message must not report the unrelated control timeout: {message}"
        );
    }

    #[tokio::test]
    async fn file_read_times_out_before_the_first_response_byte() {
        let (client_io, server_io) = tokio::io::duplex(64 * 1024);
        let (_handle, mut inbound, _state) =
            remote_exec_mux::start_server(Box::new(server_io), yamux::Config::default());
        tokio::spawn(async move {
            let Some(mut control) = inbound.recv().await else {
                return;
            };
            let _ = remote_exec_mux::read_hello(&mut control).await;
            let welcome = remote_exec_proto::wire_contract::Welcome {
                protocol_minor: remote_exec_proto::generated::contract::MIN_PROTOCOL_MINOR,
                daemon_id: test_identity_id("slow-daemon"),
                instance_id: remote_exec_proto::wire_contract::InstanceId([7; 16]),
                connection_id: "slow-connection".to_string(),
                metadata: test_metadata("slow-daemon", &format!("inst_{}", hex_id(&[7; 16]))),
            };
            let _ = remote_exec_mux::write_welcome(&mut control, &welcome).await;
            let (kind, body) = read_frame(&mut control).await.unwrap();
            assert_eq!(kind, MessageKind::Activate);
            let activate: Activate =
                message_codec::decode::<msg::Activate>(&body, control.protocol_minor()).unwrap();
            write_message::<msg::Activated>(
                &mut control,
                &Activated {
                    connection_id: activate.connection_id,
                },
            )
            .await
            .unwrap();
            while let Some(mut stream) = inbound.recv().await {
                let _ = remote_exec_mux::read_frame(&mut stream).await;
                tokio::time::sleep(std::time::Duration::from_secs(5)).await;
            }
        });

        let mut link = DaemonLink::connect_io("slow-daemon", Box::new(client_io), "broker")
            .await
            .unwrap();
        link.activate().await.unwrap();
        let result = link
            .file_read_with_timeout(
                &remote_exec_proto::rpc::FileReadRequest {
                    path: "slow.txt".to_string(),
                    offset: None,
                    limit: 1,
                    encoding: None,
                },
                1024,
                tokio::time::Instant::now() + Duration::from_millis(50),
                Duration::from_millis(50),
            )
            .await;
        let error = match result {
            Ok(_) => panic!("stalled daemon must not complete the RPC"),
            Err(error) => error,
        };
        assert!(
            matches!(error, DaemonClientError::RequestTimeout(_)),
            "{error}"
        );
    }

    async fn spawn_daemon() -> (
        std::net::SocketAddr,
        tempfile::TempDir,
        tokio::sync::oneshot::Sender<()>,
        tokio::task::JoinHandle<anyhow::Result<()>>,
    ) {
        spawn_daemon_with_id("daemon-a").await
    }

    async fn spawn_daemon_with_id(
        daemon_id: &str,
    ) -> (
        std::net::SocketAddr,
        tempfile::TempDir,
        tokio::sync::oneshot::Sender<()>,
        tokio::task::JoinHandle<anyhow::Result<()>>,
    ) {
        let tempdir = tempfile::tempdir().unwrap();
        let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
        let addr = listener.local_addr().unwrap();
        let config = daemon_config(tempdir.path(), addr, daemon_id);
        let (shutdown_tx, shutdown_rx) = tokio::sync::oneshot::channel();
        let handle = tokio::spawn(remote_exec_daemon::test_support::run_until_on_listener(
            config,
            listener,
            async move {
                let _ = shutdown_rx.await;
            },
        ));
        (addr, tempdir, shutdown_tx, handle)
    }

    fn daemon_config(
        root: &std::path::Path,
        addr: std::net::SocketAddr,
        daemon_id: &str,
    ) -> remote_exec_daemon::config::DaemonConfig {
        let workdir = root.join("workdir");
        std::fs::create_dir_all(&workdir).unwrap();
        remote_exec_daemon::config::DaemonConfig {
            target: "builder-a".to_string(),
            daemon_id: Some(test_identity_id(daemon_id)),
            state_dir: Some(root.join("daemon-state")),
            allowed_brokers: None,
            expected_broker_id: None,
            max_sessions_per_broker: 64,
            max_connections: 256,
            max_forward_streams_per_broker: 256,
            max_transcript_bytes_per_broker: 1024 * 1024 * 1024,
            listen: addr,
            connection_mode: remote_exec_daemon::config::DaemonConnectionMode::Listen,
            reverse: None,
            default_workdir: workdir,
            windows_posix_root: None,
            transport: remote_exec_daemon::config::DaemonTransport::Http,
            sandbox: None,
            enable_transfer_compression: true,
            transfer_limits: remote_exec_proto::transfer::TransferLimits::default(),
            max_open_sessions: remote_exec_host::config::DEFAULT_MAX_OPEN_SESSIONS,
            allow_login_shell: true,
            allow_exec: true,
            allow_apply_patch: true,
            pty: remote_exec_host::config::PtyMode::None,
            default_shell: None,
            yield_time: remote_exec_host::config::YieldTimeConfig::default(),
            exec_replay: remote_exec_host::ExecReplayConfig {
                dir: root.join("exec-replay"),
                ..Default::default()
            },
            exec_output: remote_exec_host::exec::transcript_store::TranscriptConfig {
                dir: root.join("transcripts"),
                ..Default::default()
            },
            port_forward_limits: remote_exec_host::config::HostPortForwardLimits::default(),
            request_timeout_ms: remote_exec_daemon::config::DEFAULT_REQUEST_TIMEOUT_MS,
            liveness: Default::default(),
            broker_disconnect_ttl_seconds: 3600,
            experimental_apply_patch_target_encoding_autodetect: false,
            process_environment: remote_exec_host::config::ProcessEnvironment::capture_current(),
            tls: None,
        }
    }

    #[tokio::test]
    async fn direct_connect_tries_next_address_after_identity_rejection() {
        let (wrong_addr, _wrong_dir, wrong_shutdown, wrong_handle) =
            spawn_daemon_with_id("wrong-daemon").await;
        let (right_addr, _right_dir, right_shutdown, right_handle) = spawn_daemon().await;
        let mut config = target_config(wrong_addr);
        config.alternative_addresses = vec![format!("http://{right_addr}")];
        config.expected_daemon_id = Some(test_identity_id("daemon-a"));

        let link = DaemonLink::connect("builder-a", &config, "broker-test")
            .await
            .unwrap();
        assert_eq!(link.daemon_id(), test_identity_id("daemon-a"));
        drop(link);

        // Without an expected identity the primary is valid, and remains first.
        config.expected_daemon_id = None;
        let primary = DaemonLink::connect("builder-a", &config, "broker-test")
            .await
            .unwrap();
        assert_eq!(primary.daemon_id(), test_identity_id("wrong-daemon"));

        let _ = wrong_shutdown.send(());
        let _ = right_shutdown.send(());
        let _ = wrong_handle.await;
        let _ = right_handle.await;
    }

    #[tokio::test]
    async fn duplicate_runtime_daemon_is_rejected_before_activation_and_target_recovers_after_rebind()
     {
        let (addr, _first_dir, first_shutdown, first_server) = spawn_daemon().await;
        let (other, _second_dir, second_shutdown, second_server) =
            spawn_daemon_with_id("daemon-b").await;
        let directory = crate::daemon_client::DaemonIdentityDirectory::default();
        let first_binding = directory.target("first");
        let second_binding = directory.target("second");
        let config = target_config(addr);
        let first = DaemonLink::connect_bound(
            "first",
            &config,
            "broker",
            &first_binding,
            &mut ReconnectLog::new(1),
        )
        .await
        .unwrap();
        let daemon_id = first.daemon_id().to_owned();
        assert_eq!(
            directory.target_for(&daemon_id, None).as_deref(),
            Some("first")
        );
        let rejected = DaemonLink::connect_bound(
            "second",
            &config,
            "broker",
            &second_binding,
            &mut ReconnectLog::new(1),
        )
        .await;
        match rejected {
            Err(error) => {
                assert!(error.is_connection_rejected());
                assert!(
                    error
                        .to_string()
                        .contains("already bound to target `first`")
                );
            }
            Ok(_) => panic!("two targets cannot activate the same daemon"),
        }
        first.ping().await.unwrap();
        first_binding.slot().close_current();
        assert_eq!(
            directory.target_for(&daemon_id, None).as_deref(),
            Some("first")
        );
        assert!(directory.connection(&daemon_id, None).link.is_none());
        drop(first);
        assert!(
            DaemonLink::connect_bound(
                "second",
                &config,
                "broker",
                &second_binding,
                &mut ReconnectLog::new(1)
            )
            .await
            .is_err(),
            "a transport disconnect must retain its target identity claim"
        );
        let rebound = DaemonLink::connect_bound(
            "second",
            &target_config(other),
            "broker",
            &second_binding,
            &mut ReconnectLog::new(1),
        )
        .await
        .unwrap();
        rebound.ping().await.unwrap();
        assert_eq!(rebound.daemon_id(), test_identity_id("daemon-b"));
        drop(rebound);
        let _ = first_shutdown.send(());
        let _ = second_shutdown.send(());
        first_server.await.unwrap().unwrap();
        second_server.await.unwrap().unwrap();
    }

    #[tokio::test]
    async fn failed_metadata_validation_and_abandoned_candidate_preserve_the_current_connection() {
        let (addr, _dir, shutdown, server) = spawn_daemon().await;
        let directory = crate::daemon_client::DaemonIdentityDirectory::default();
        let binding = directory.target("builder-a");
        let config = target_config(addr);
        let first = DaemonLink::connect_bound(
            "builder-a",
            &config,
            "broker",
            &binding,
            &mut ReconnectLog::new(1),
        )
        .await
        .unwrap();
        let mut invalid = config.clone();
        invalid.expected_daemon_name = Some("wrong-name".into());
        assert!(
            DaemonLink::connect_bound(
                "builder-a",
                &invalid,
                "broker",
                &binding,
                &mut ReconnectLog::new(1)
            )
            .await
            .is_err()
        );
        first.ping().await.unwrap();
        let (io, _) = connect_transport(&config, &config.base_url, "broker")
            .await
            .unwrap();
        let candidate = DaemonLink::connect_io("builder-a", io, "broker")
            .await
            .unwrap();
        drop(candidate);
        first.ping().await.unwrap();
        drop(first);
        let _ = shutdown.send(());
        server.await.unwrap().unwrap();
    }

    #[tokio::test]
    async fn a_different_identity_cannot_replace_an_active_target() {
        let (first_addr, _first_dir, first_stop, first_server) = spawn_daemon().await;
        let (second_addr, _second_dir, second_stop, second_server) =
            spawn_daemon_with_id("daemon-b").await;
        let binding = crate::daemon_client::DaemonIdentityDirectory::default().target("builder");
        let first = DaemonLink::connect_bound(
            "builder",
            &target_config(first_addr),
            "broker",
            &binding,
            &mut ReconnectLog::new(1),
        )
        .await
        .unwrap();
        let error = DaemonLink::connect_bound(
            "builder",
            &target_config(second_addr),
            "broker",
            &binding,
            &mut ReconnectLog::new(1),
        )
        .await
        .err()
        .unwrap();
        assert!(
            error.to_string().contains("already has a live daemon"),
            "{error}"
        );
        first.ping().await.unwrap();
        binding.slot().close_current();
        let second = DaemonLink::connect_bound(
            "builder",
            &target_config(second_addr),
            "broker",
            &binding,
            &mut ReconnectLog::new(1),
        )
        .await
        .unwrap();
        assert_eq!(second.daemon_id(), test_identity_id("daemon-b"));
        drop(second);
        drop(first);
        let _ = first_stop.send(());
        let _ = second_stop.send(());
        first_server.await.unwrap().unwrap();
        second_server.await.unwrap().unwrap();
    }

    #[tokio::test]
    async fn cancelled_direct_candidate_closes_its_transport() {
        use tokio::io::AsyncReadExt;
        let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
        let config = target_config(listener.local_addr().unwrap());
        let binding = crate::daemon_client::DaemonIdentityDirectory::default().target("builder-a");
        let candidate_owner = binding.clone();
        let task = tokio::spawn(async move {
            DaemonLink::connect_bound(
                "builder-a",
                &config,
                "broker",
                &candidate_owner,
                &mut ReconnectLog::new(1),
            )
            .await
        });
        let (mut peer, _) = listener.accept().await.unwrap();
        let mut first = [0; 1];
        peer.read_exact(&mut first).await.unwrap();
        task.abort();
        assert!(matches!(task.await, Err(error) if error.is_cancelled()));
        let mut remaining = Vec::new();
        tokio::time::timeout(Duration::from_secs(1), peer.read_to_end(&mut remaining))
            .await
            .expect("cancelled candidate must close its transport")
            .unwrap();
    }

    #[cfg(feature = "broker-tls")]
    #[tokio::test]
    async fn tls_alternative_uses_its_own_server_name() {
        use remote_exec_pki::{DaemonCertSpec, DevInitSpec, SubjectAltName};

        crate::install_crypto_provider().unwrap();
        let tempdir = tempfile::tempdir().unwrap();
        let certs = remote_exec_test_support::certs::write_test_certs_for_spec(
            tempdir.path(),
            &DevInitSpec {
                broker_id: Some(test_identity_id("broker-test")),
                ca_common_name: "remote-exec-ca".to_string(),
                broker_common_name: "remote-exec-broker".to_string(),
                daemon_specs: vec![DaemonCertSpec {
                    target: "builder-a".to_string(),
                    daemon_id: "00000000-0000-4000-8000-0000000000b1".to_string(),
                    sans: vec![SubjectAltName::Dns("localhost".to_string())],
                }],
            },
        );
        let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
        let addr = listener.local_addr().unwrap();
        let mut daemon =
            daemon_config(tempdir.path(), addr, "00000000-0000-4000-8000-0000000000b1");
        daemon.transport = remote_exec_daemon::config::DaemonTransport::Tls;
        daemon.tls = Some(remote_exec_daemon::config::TlsConfig {
            cert_pem: certs.daemon_cert,
            key_pem: certs.daemon_key,
            ca_pem: certs.ca_cert.clone(),
            pinned_client_cert_pem: None,
        });
        let (shutdown_tx, shutdown_rx) = tokio::sync::oneshot::channel();
        let server = tokio::spawn(remote_exec_daemon::test_support::run_until_on_listener(
            daemon,
            listener,
            async move {
                let _ = shutdown_rx.await;
            },
        ));

        let config = TargetConfig {
            base_url: format!("https://127.0.0.1:{}", addr.port()),
            alternative_addresses: vec![format!("https://localhost:{}", addr.port())],
            timeouts: TargetTimeoutConfig::default(),
            ca_pem: Some(certs.ca_cert),
            client_cert_pem: Some(certs.client_cert),
            client_key_pem: Some(certs.client_key),
            allow_insecure_http: false,
            reverse_listener: None,
            verify_server_name: true,
            pinned_server_cert_pem: None,
            expected_daemon_name: Some("builder-a".to_string()),
            expected_daemon_id: Some("00000000-0000-4000-8000-0000000000b1".to_string()),
        };
        let rejected = DaemonLink::connect_candidate(
            "builder-a",
            &config,
            "broker-test",
            &config.base_url,
            &crate::daemon_client::DaemonIdentityDirectory::default().target("builder-a"),
        )
        .await;
        match rejected {
            Err(error) => assert!(error.is_connection_rejected(), "{error}"),
            Ok(_) => panic!("IP candidate without a matching IP SAN must be rejected"),
        }
        let link = DaemonLink::connect("builder-a", &config, "broker-test")
            .await
            .unwrap();
        assert_eq!(link.daemon_id(), "00000000-0000-4000-8000-0000000000b1");

        let _ = shutdown_tx.send(());
        let _ = server.await;
    }

    fn target_config(addr: std::net::SocketAddr) -> TargetConfig {
        TargetConfig {
            base_url: format!("http://{addr}"),
            alternative_addresses: Vec::new(),
            timeouts: TargetTimeoutConfig::default(),
            ca_pem: None,
            client_cert_pem: None,
            client_key_pem: None,
            allow_insecure_http: true,
            reverse_listener: None,
            verify_server_name: true,
            pinned_server_cert_pem: None,
            expected_daemon_name: Some("builder-a".to_string()),
            expected_daemon_id: None,
        }
    }

    #[tokio::test]
    async fn rotation_activity_tracks_streams_and_releases_after_forward_requests() {
        let (addr, _tempdir, shutdown, handle) = spawn_daemon().await;
        let link = DaemonLink::connect("builder-a", &target_config(addr), "broker-test")
            .await
            .unwrap();
        assert!(link.is_idle());

        let stream = link.open_stream().await.unwrap();
        assert!(!link.is_idle());
        drop(stream);
        assert!(link.is_idle());

        let registration = ForwardRegister {
            forward_id: "fwd-rotation-test".to_string(),
            role: ForwardRole::Listen,
            protocol: ForwardProtocol::Tcp,
            listen_endpoint: "127.0.0.1:0".to_string(),
            connect_endpoint: "127.0.0.1:9".to_string(),
        };
        link.register_forward(&registration).await.unwrap();
        assert!(link.is_idle());
        link.remove_forward_route("fwd-rotation-test").await;
        assert!(link.is_idle());
        link.remove_forward_cleanup("fwd-rotation-test")
            .await
            .unwrap();
        assert!(link.is_idle());

        let _ = shutdown.send(());
        let _ = handle.await;
    }

    #[tokio::test]
    async fn link_handshakes_and_runs_rpc() {
        let (addr, _tempdir, shutdown, handle) = spawn_daemon().await;
        let link = DaemonLink::connect("builder-a", &target_config(addr), "broker-test")
            .await
            .unwrap();
        assert_eq!(link.daemon_id(), test_identity_id("daemon-a"));

        link.ping().await.unwrap();
        let info = link.cached_info();
        assert_eq!(info.target, "builder-a");
        assert!(info.identity.daemon_version.contains("+rust."));

        let pending = link
            .start_exec(
                remote_exec_proto::rpc::ExecStartRequest {
                    cmd: "printf mux-link".to_string(),
                    workdir: None,
                    shell: None,
                    tty: false,
                    login: None,
                },
                std::time::Duration::from_secs(10),
            )
            .await
            .unwrap();
        let mut output = pending.accept().await.unwrap();
        let mut text = String::new();
        while let Some(event) = output.recv().await {
            match event {
                crate::exec_stream::ExecEvent::Output { text: chunk, .. } => {
                    text.push_str(std::str::from_utf8(&chunk).unwrap())
                }
                crate::exec_stream::ExecEvent::Terminal(_) => break,
                _ => {}
            }
        }
        assert_eq!(text, "mux-link");

        link.ping().await.unwrap();
        assert_eq!(
            link.cached_info().daemon_instance_id,
            info.daemon_instance_id
        );

        let _ = shutdown.send(());
        let _ = handle.await;
    }
}

#[cfg(test)]
mod instance_id_tests {
    use super::{hex_id, metadata_instance_id};

    #[test]
    fn welcome_instance_id_renders_the_startup_id_shape() {
        let bytes = [
            0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef, 0x01, 0x23, 0x45, 0x67, 0x89, 0xab,
            0xcd, 0xef,
        ];
        let value = format!("inst_{}", hex_id(&bytes));
        assert_eq!(value, "inst_0123456789abcdef0123456789abcdef");
        assert_eq!(metadata_instance_id(&value), Some(bytes));
        assert_eq!(
            metadata_instance_id("inst_0123456789ABCDEF0123456789abcdef"),
            None
        );
        assert_eq!(metadata_instance_id("inst_0123456789abcdef"), None);
        assert_eq!(metadata_instance_id("not-an-instance-id"), None);
        assert_eq!(
            metadata_instance_id("123456789"),
            Some(*b"123456789\0\0\0\0\0\0\0")
        );
        assert_eq!(
            metadata_instance_id("12345678901234567890"),
            Some(*b"1234567890123456")
        );
    }
}

#[cfg(test)]
pub(crate) mod health_tests {
    use super::*;
    use crate::daemon_client::DaemonLinkSlot;
    use crate::target::CachedTargetHealthStatus;
    use futures_util::task::AtomicWaker;
    use remote_exec_proto::{error::Error as DomainError, rpc::RpcErrorCode};
    use std::sync::atomic::AtomicU8;

    #[derive(Default)]
    pub(crate) struct PauseGate {
        mode: AtomicU8,
        wake: AtomicWaker,
        pong_held: tokio::sync::Notify,
    }
    impl PauseGate {
        pub(crate) fn set(&self, paused: bool) {
            self.mode.store(u8::from(paused), Ordering::Release);
            self.wake.wake();
        }
        pub(crate) fn hold_pongs(&self) {
            self.mode.store(2, Ordering::Release);
        }
        pub(crate) async fn wait_for_held_pong(&self) {
            self.pong_held.notified().await;
        }
        fn blocked(&self, cx: &TaskContext<'_>) -> bool {
            self.wake.register(cx.waker());
            self.mode.load(Ordering::Acquire) == 1
        }
        fn hold_pong(&self, bytes: &[u8]) -> bool {
            // The test peer writes native yamux headers separately from their
            // bodies. Hold a Ping ACK before any bytes leave the peer: observing
            // this write proves the request reached the peer, with no Pong yet.
            if self.mode.load(Ordering::Acquire) == 2 && bytes.starts_with(&[0, 2, 0, 2]) {
                self.pong_held.notify_one();
                true
            } else {
                false
            }
        }
    }
    struct PausableIo {
        io: tokio::io::DuplexStream,
        gate: Arc<PauseGate>,
    }
    impl AsyncRead for PausableIo {
        fn poll_read(
            mut self: Pin<&mut Self>,
            cx: &mut TaskContext<'_>,
            buf: &mut ReadBuf<'_>,
        ) -> Poll<std::io::Result<()>> {
            if self.gate.blocked(cx) {
                return Poll::Pending;
            }
            Pin::new(&mut self.io).poll_read(cx, buf)
        }
    }
    impl AsyncWrite for PausableIo {
        fn poll_write(
            mut self: Pin<&mut Self>,
            cx: &mut TaskContext<'_>,
            bytes: &[u8],
        ) -> Poll<std::io::Result<usize>> {
            if self.gate.blocked(cx) || self.gate.hold_pong(bytes) {
                return Poll::Pending;
            }
            Pin::new(&mut self.io).poll_write(cx, bytes)
        }
        fn poll_flush(
            mut self: Pin<&mut Self>,
            cx: &mut TaskContext<'_>,
        ) -> Poll<std::io::Result<()>> {
            if self.gate.blocked(cx) {
                return Poll::Pending;
            }
            Pin::new(&mut self.io).poll_flush(cx)
        }
        fn poll_shutdown(
            mut self: Pin<&mut Self>,
            cx: &mut TaskContext<'_>,
        ) -> Poll<std::io::Result<()>> {
            Pin::new(&mut self.io).poll_shutdown(cx)
        }
    }

    async fn peer_candidate(
        daemon: &str,
    ) -> (
        DaemonLink,
        MuxHandle,
        mpsc::Receiver<MuxStream>,
        Arc<PauseGate>,
        MuxStream,
    ) {
        let (client, server) = tokio::io::duplex(64 * 1024);
        let gate = Arc::new(PauseGate::default());
        let (handle, mut inbound, _) = remote_exec_mux::start_server(
            Box::new(PausableIo {
                io: server,
                gate: gate.clone(),
            }),
            mux_config(),
        );
        let connecting = tokio::spawn(DaemonLink::connect_io("test", Box::new(client), "broker"));
        let mut control = inbound.recv().await.unwrap();
        remote_exec_mux::read_hello(&mut control).await.unwrap();
        remote_exec_mux::write_welcome(
            &mut control,
            &Welcome {
                protocol_minor: MIN_PROTOCOL_MINOR,
                daemon_id: test_identity_id(daemon),
                instance_id: remote_exec_proto::wire_contract::InstanceId([1; 16]),
                connection_id: "test".into(),
                metadata: test_metadata(daemon, &format!("inst_{}", hex_id(&[1; 16]))),
            },
        )
        .await
        .unwrap();
        (
            connecting.await.unwrap().unwrap(),
            handle,
            inbound,
            gate,
            control,
        )
    }

    #[tokio::test]
    async fn malformed_daemon_identity_is_rejected_before_candidate_activation() {
        let (client, server) = tokio::io::duplex(64 * 1024);
        let (_handle, mut inbound, _) =
            remote_exec_mux::start_server(Box::new(server), mux_config());
        let connecting = tokio::spawn(DaemonLink::connect_io("target", Box::new(client), "broker"));
        let mut control = inbound.recv().await.unwrap();
        remote_exec_mux::read_hello(&mut control).await.unwrap();
        let id = "00000000-0000-4000-8000-00000000000A";
        let mut metadata = test_metadata(id, "inst_07070707070707070707070707070707");
        metadata.daemon_id = id.to_owned();
        remote_exec_mux::write_welcome(
            &mut control,
            &Welcome {
                protocol_minor: MIN_PROTOCOL_MINOR,
                daemon_id: id.to_owned(),
                instance_id: remote_exec_proto::wire_contract::InstanceId([7; 16]),
                connection_id: "candidate".to_owned(),
                metadata,
            },
        )
        .await
        .unwrap();
        let error = match connecting.await.unwrap() {
            Ok(_) => panic!("noncanonical daemon identity must be rejected"),
            Err(error) => error,
        };
        assert!(error.is_connection_rejected(), "{error}");
        assert!(error.to_string().contains("peer identity must be"));
    }

    pub(crate) async fn peer_link() -> (
        Arc<DaemonLink>,
        MuxHandle,
        mpsc::Receiver<MuxStream>,
        Arc<PauseGate>,
    ) {
        peer_link_as("test", true).await
    }

    pub(crate) async fn peer_link_as(
        daemon: &str,
        supports_exec: bool,
    ) -> (
        Arc<DaemonLink>,
        MuxHandle,
        mpsc::Receiver<MuxStream>,
        Arc<PauseGate>,
    ) {
        let (mut link, handle, inbound, gate, mut control) = peer_candidate(daemon).await;
        Arc::make_mut(&mut link.info).capabilities.supports_exec = supports_exec;
        let activation = tokio::spawn(async move {
            link.activate().await.unwrap();
            link
        });
        let (kind, body) = read_frame(&mut control).await.unwrap();
        assert_eq!(kind, MessageKind::Activate);
        let activate: Activate =
            message_codec::decode::<msg::Activate>(&body, control.protocol_minor()).unwrap();
        write_message::<msg::Activated>(
            &mut control,
            &Activated {
                connection_id: activate.connection_id,
            },
        )
        .await
        .unwrap();
        tokio::io::AsyncWriteExt::shutdown(&mut control)
            .await
            .unwrap();
        let link = Arc::new(activation.await.unwrap());
        drop(control);
        (link, handle, inbound, gate)
    }

    #[tokio::test]
    async fn rejected_activation_closes_the_candidate_and_preserves_the_typed_error() {
        let (incumbent, _peer, _inbound, _gate) = peer_link().await;
        for (reply, expected_detail) in [
            ("error", "activation refused"),
            ("kind", "unexpected daemon activation response"),
            ("id", "daemon activated another candidate connection"),
            ("silence", "daemon activation timed out"),
        ] {
            let (mut candidate, peer, _inbound, _gate, mut control) = peer_candidate("test").await;
            if reply == "silence" {
                candidate.activation.as_mut().unwrap().1 =
                    tokio::time::Instant::now() + Duration::from_millis(500);
            }
            let activation = tokio::spawn(async move { candidate.activate().await });
            assert_eq!(
                read_frame(&mut control).await.unwrap().0,
                MessageKind::Activate
            );
            match reply {
                "error" => remote_exec_mux::write_error(
                    &mut control,
                    &DomainError::new(RpcErrorCode::BadRequest, "activation refused"),
                )
                .await
                .unwrap(),
                "kind" => {
                    remote_exec_mux::write_frame(&mut control, MessageKind::RawData, b"unexpected")
                        .await
                        .unwrap()
                }
                "id" => write_message::<msg::Activated>(
                    &mut control,
                    &Activated {
                        connection_id: "different".into(),
                    },
                )
                .await
                .unwrap(),
                "silence" => {}
                _ => unreachable!(),
            }
            let error = tokio::time::timeout(Duration::from_secs(3), activation)
                .await
                .unwrap()
                .unwrap()
                .unwrap_err();
            match reply {
                "error" => assert!(error.is_rpc_error_code(RpcErrorCode::BadRequest)),
                "silence" => assert!(matches!(error, DaemonClientError::RequestTimeout(_))),
                _ => assert!(matches!(error, DaemonClientError::ConnectionRejected(_))),
            }
            assert!(error.to_string().contains(expected_detail), "{error:#}");
            tokio::time::timeout(Duration::from_secs(3), peer.wait_closed())
                .await
                .unwrap();
            incumbent.ping().await.unwrap();
        }
    }

    #[tokio::test]
    async fn cancelled_forward_request_does_not_poison_link_or_another_reply() {
        use tokio::io::AsyncWriteExt;
        let (link, _handle, mut inbound, _gate) = peer_link().await;
        let requester = link.clone();
        let pending = tokio::spawn(async move {
            requester
                .register_forward(&ForwardRegister {
                    forward_id: "first".into(),
                    role: remote_exec_proto::wire_contract::ForwardRole::Connect,
                    protocol: remote_exec_proto::wire_contract::ForwardProtocol::Tcp,
                    listen_endpoint: "127.0.0.1:0".into(),
                    connect_endpoint: "127.0.0.1:9".into(),
                })
                .await
        });
        let mut first = inbound.recv().await.unwrap();
        assert_eq!(
            read_frame(&mut first).await.unwrap().0,
            MessageKind::ForwardRegister
        );
        first.write_all(&[0x80]).await.unwrap();
        link.ping_with_timeout(Duration::from_secs(1))
            .await
            .unwrap();
        pending.abort();
        assert!(pending.await.unwrap_err().is_cancelled());
        let requester = link.clone();
        let next = tokio::spawn(async move { requester.remove_forward_cleanup("second").await });
        let mut second = inbound.recv().await.unwrap();
        assert_eq!(
            read_frame(&mut second).await.unwrap().0,
            MessageKind::ForwardRemove
        );
        write_message::<msg::ForwardRemoveAck>(
            &mut second,
            &ForwardRemoveAck {
                forward_id: "second".into(),
            },
        )
        .await
        .unwrap();
        next.await.unwrap().unwrap();
        assert!(!link.is_closed());
    }

    #[tokio::test]
    async fn wrong_forward_reply_fails_only_that_stream() {
        let (link, _handle, mut inbound, _gate) = peer_link().await;
        let requester = link.clone();
        let pending =
            tokio::spawn(async move { requester.remove_forward_cleanup("expected").await });
        let mut stream = inbound.recv().await.unwrap();
        read_frame(&mut stream).await.unwrap();
        write_message::<msg::ForwardRemoveAck>(
            &mut stream,
            &ForwardRemoveAck {
                forward_id: "other".into(),
            },
        )
        .await
        .unwrap();
        assert!(pending.await.unwrap().is_err());
        link.ping_with_timeout(Duration::from_secs(1))
            .await
            .unwrap();
        assert!(!link.is_closed());
    }

    #[tokio::test]
    async fn stale_connection_events_cannot_change_replacement_health() {
        let (old, _old_handle, _old_inbound, _old_gate) = peer_link().await;
        let (new, _new_handle, _new_inbound, _new_gate) = peer_link().await;
        let slot = DaemonLinkSlot::default();
        slot.install(old.clone());
        slot.install(new.clone());
        slot.update(&old, CachedTargetHealthStatus::MaybeUnhealthy);
        slot.clear(&old);
        assert_eq!(
            slot.snapshot().health,
            Some(CachedTargetHealthStatus::Healthy)
        );
        assert!(Arc::ptr_eq(&slot.snapshot().link.unwrap(), &new));
        assert!(!new.is_closed());
        slot.clear(&new);
        assert!(new.is_closed());
        assert!(slot.snapshot().link.is_none());
    }
}

fn map_streaming_error(error: RpcError) -> DaemonClientError {
    match error {
        RpcError::Transport(remote_exec_mux::MuxError::Frame(FrameError::Io(error)))
            if error.kind() == std::io::ErrorKind::TimedOut =>
        {
            DaemonClientError::RequestTimeout(error.into())
        }
        error => map_rpc_error(error),
    }
}

fn map_rpc_error(error: RpcError) -> DaemonClientError {
    match error {
        RpcError::Remote(error) | RpcError::Local(error) => DaemonClientError::Rpc { error },
        RpcError::Transport(error) => DaemonClientError::Transport(error.into()),
        RpcError::Protocol(message) => DaemonClientError::Decode(anyhow::anyhow!(message)),
    }
}

#[cfg(test)]
mod error_delivery_tests {
    use super::*;
    use crate::exec_stream::ExecEvent;
    use std::future::Future;
    use tokio::io::{AsyncReadExt, AsyncWriteExt};

    struct FailingProgressIo {
        input: std::io::Cursor<Vec<u8>>,
        input_consumed: Arc<tokio::sync::Notify>,
        fail_flush: tokio::sync::oneshot::Receiver<()>,
        flush_failed: Arc<tokio::sync::Notify>,
    }

    impl AsyncRead for FailingProgressIo {
        fn poll_read(
            mut self: Pin<&mut Self>,
            cx: &mut TaskContext<'_>,
            buf: &mut ReadBuf<'_>,
        ) -> Poll<std::io::Result<()>> {
            std::task::ready!(Pin::new(&mut self.input).poll_read(cx, buf))?;
            if self.input.position() == self.input.get_ref().len() as u64 {
                self.input_consumed.notify_one();
            }
            Poll::Ready(Ok(()))
        }
    }

    impl AsyncWrite for FailingProgressIo {
        fn poll_write(
            self: Pin<&mut Self>,
            _: &mut TaskContext<'_>,
            bytes: &[u8],
        ) -> Poll<std::io::Result<usize>> {
            Poll::Ready(Ok(bytes.len()))
        }

        fn poll_flush(
            mut self: Pin<&mut Self>,
            cx: &mut TaskContext<'_>,
        ) -> Poll<std::io::Result<()>> {
            std::task::ready!(Pin::new(&mut self.fail_flush).poll(cx)).unwrap();
            self.flush_failed.notify_one();
            Poll::Ready(Err(std::io::Error::other(
                "injected saved-progress flush failure",
            )))
        }

        fn poll_shutdown(
            self: Pin<&mut Self>,
            _: &mut TaskContext<'_>,
        ) -> Poll<std::io::Result<()>> {
            Poll::Ready(Ok(()))
        }
    }

    #[tokio::test]
    async fn saved_progress_flush_failure_preserves_pending_exec_results() {
        use remote_exec_mux::{Framed, FramedWrite};
        use remote_exec_proto::wire_contract::{
            ExecOutputChunk, ExecReadFailure, ProcessExit, ReplayInfo, SourceOutcome,
            SourceTerminal,
        };

        let (link, _handle, _inbound, _gate) = super::health_tests::peer_link().await;
        let output_bytes = (EXEC_EVENT_QUEUE_CAPACITY - 1) as u64;
        for read_failure in [false, true] {
            let terminal = SourceTerminal {
                final_offset: output_bytes,
                outcome: SourceOutcome::Exited(ProcessExit::Code(7)),
                wall_time_ms: 42,
            };
            let failure = ExecReadFailure {
                error: remote_exec_proto::error::Error::unknown(
                    "read_failed",
                    "source became unavailable",
                )
                .into(),
                known_terminal: Some(terminal.clone()),
            };
            let mut input_bytes = Vec::new();
            let mut input = FramedWrite::new(&mut input_bytes);
            write_message::<msg::ReplayInfo>(
                &mut input,
                &ReplayInfo {
                    earliest_offset: 0,
                    total_bytes: output_bytes,
                },
            )
            .await
            .unwrap();
            for from_offset in 0..output_bytes {
                write_message::<msg::ExecOutputChunk>(
                    &mut input,
                    &ExecOutputChunk {
                        from_offset,
                        text: "x".into(),
                    },
                )
                .await
                .unwrap();
            }
            if read_failure {
                write_message::<msg::ExecReadFailure>(&mut input, &failure)
                    .await
                    .unwrap();
            } else {
                write_message::<msg::ExecTerminal>(&mut input, &terminal)
                    .await
                    .unwrap();
            }
            let input_consumed = Arc::new(tokio::sync::Notify::new());
            let flush_failed = Arc::new(tokio::sync::Notify::new());
            let (fail, fail_flush) = tokio::sync::oneshot::channel();
            let stream = Framed::new(FailingProgressIo {
                input: std::io::Cursor::new(input_bytes),
                input_consumed: input_consumed.clone(),
                fail_flush,
                flush_failed: flush_failed.clone(),
            });
            let lane = link.handle.open_stream().await.unwrap();
            let mut events = DaemonLink::finish_exec_stream(
                stream,
                lane.abort_guard(),
                link.hold_activity().unwrap(),
            )
            .await
            .unwrap();
            events.saved(output_bytes);

            tokio::time::timeout(Duration::from_secs(3), async {
                // Fill the event queue so the source result stays pending
                // until the progress flush has failed.
                input_consumed.notified().await;
                fail.send(()).unwrap();
                flush_failed.notified().await;
                assert!(matches!(events.recv().await, Some(ExecEvent::Replay(_))));
                for offset in 0..output_bytes {
                    let Some(ExecEvent::Output { from_offset, text }) = events.recv().await else {
                        panic!("expected output at offset {offset}");
                    };
                    assert_eq!(from_offset, offset);
                    assert_eq!(&text[..], b"x");
                }
                match events.recv().await {
                    Some(ExecEvent::Terminal(received)) if !read_failure => {
                        assert_eq!(
                            remote_exec_proto::wire_contract::SourceTerminal::from(received),
                            terminal
                        )
                    }
                    Some(ExecEvent::ReadFailure(received)) if read_failure => {
                        assert_eq!(*received, failure)
                    }
                    event => {
                        panic!("saved-progress failure displaced the source result: {event:?}")
                    }
                }
                assert!(events.recv().await.is_none());
            })
            .await
            .expect("saved-progress flush and terminal delivery must both finish");
        }
    }

    struct DelayedShutdown {
        stream: MuxStream,
        delay: Pin<Box<tokio::time::Sleep>>,
        fail: bool,
    }
    impl AsyncWrite for DelayedShutdown {
        fn poll_write(
            mut self: Pin<&mut Self>,
            cx: &mut TaskContext<'_>,
            bytes: &[u8],
        ) -> Poll<std::io::Result<usize>> {
            Pin::new(&mut self.stream).poll_write(cx, bytes)
        }
        fn poll_flush(
            mut self: Pin<&mut Self>,
            cx: &mut TaskContext<'_>,
        ) -> Poll<std::io::Result<()>> {
            Pin::new(&mut self.stream).poll_flush(cx)
        }
        fn poll_shutdown(
            mut self: Pin<&mut Self>,
            cx: &mut TaskContext<'_>,
        ) -> Poll<std::io::Result<()>> {
            std::task::ready!(self.delay.as_mut().poll(cx));
            std::task::ready!(Pin::new(&mut self.stream).poll_shutdown(cx))?;
            if self.fail {
                Poll::Ready(Err(std::io::Error::other("injected FIN release failure")))
            } else {
                Poll::Ready(Ok(()))
            }
        }
    }

    #[tokio::test]
    async fn terminal_release_preserves_success_and_domain_error_after_deadline_and_fin_failure() {
        let (link, _handle, mut inbound, _gate) = super::health_tests::peer_link().await;
        for fail in [false, true] {
            for remote_failure in [false, true] {
                let mut stream = link.handle.open_stream().await.unwrap();
                stream.write_all(b"r").await.unwrap();
                let mut peer = inbound.recv().await.unwrap();
                assert_eq!(peer.read_u8().await.unwrap(), b'r');
                let mut abort = stream.abort_guard();
                let original = remote_exec_proto::error::Error::unknown(
                    "backend_paused",
                    "specific remote cause",
                )
                .with_extension(
                    "unknown_context",
                    remote_exec_proto::id_tlv::extensions::ExtensionValue::uint(17),
                );
                let confirmed = if remote_failure {
                    Err(DaemonClientError::Rpc {
                        error: original.clone(),
                    })
                } else {
                    Ok(17)
                };
                // The result is fixed before the operation deadline. Release
                // then blocks beyond it, and can independently fail.
                let confirmed = tokio::time::timeout(Duration::from_millis(1), async { confirmed })
                    .await
                    .unwrap();
                let mut writer = DelayedShutdown {
                    stream,
                    delay: Box::pin(tokio::time::sleep(Duration::from_millis(10))),
                    fail,
                };
                let received =
                    finish_terminal_result(&mut abort, &mut writer, confirmed, "test result").await;
                if remote_failure {
                    let Err(DaemonClientError::Rpc { error }) = received else {
                        panic!("remote result replaced");
                    };
                    assert_eq!(error, original);
                } else {
                    assert_eq!(received.unwrap(), 17);
                }
                drop(abort);
                drop(writer);
                assert_eq!(
                    peer.read(&mut [0]).await.unwrap(),
                    0,
                    "terminal release must leave graceful FIN"
                );
            }
        }
        link.ping_with_timeout(Duration::from_secs(1))
            .await
            .unwrap();
    }

    #[tokio::test]
    async fn exec_attachment_delivers_precise_failure_after_accepted_output() {
        let (link, _handle, mut inbound, _gate) = super::health_tests::peer_link().await;
        for failure in 0..3 {
            let mut stream = link.handle.open_stream().await.unwrap();
            let abort = stream.abort_guard();
            write_message::<msg::ExecOpen>(
                &mut stream,
                &ExecOpen::Resume(ExecResume {
                    daemon_session_id: "retained-source".into(),
                    from_offset: 3,
                }),
            )
            .await
            .unwrap();
            let mut peer = inbound.recv().await.unwrap();
            read_frame(&mut peer).await.unwrap();
            let opening = tokio::spawn(DaemonLink::finish_exec_stream(
                stream,
                abort,
                link.hold_activity().unwrap(),
            ));
            write_message::<msg::ReplayInfo>(
                &mut peer,
                &remote_exec_proto::wire_contract::ReplayInfo {
                    earliest_offset: 0,
                    total_bytes: 6,
                },
            )
            .await
            .unwrap();
            let mut events = opening.await.unwrap().unwrap();
            write_message::<msg::ExecOutputChunk>(
                &mut peer,
                &remote_exec_proto::wire_contract::ExecOutputChunk {
                    from_offset: 3,
                    text: "def".into(),
                },
            )
            .await
            .unwrap();
            let remote =
                remote_exec_proto::error::Error::unknown("output_backend_paused", "leaf cause")
                    .with_extension(
                        "future",
                        remote_exec_proto::id_tlv::extensions::ExtensionValue::string("retained"),
                    );
            match failure {
                0 => remote_exec_mux::write_frame(&mut peer, MessageKind::ExecOutputChunk, &[])
                    .await
                    .unwrap(),
                1 => peer.shutdown().await.unwrap(),
                _ => remote_exec_mux::write_error(&mut peer, &remote)
                    .await
                    .unwrap(),
            }
            assert!(matches!(events.recv().await, Some(ExecEvent::Replay(_))));
            let Some(ExecEvent::Output { from_offset, text }) = events.recv().await else {
                panic!("output was lost before its failure");
            };
            assert_eq!(from_offset, 3);
            assert_eq!(&text[..], b"def");
            events.saved(6);
            let Some(ExecEvent::Interrupted(error)) = events.recv().await else {
                panic!("attachment failure was hidden as EOF");
            };
            let error = *error;
            match failure {
                0 => {
                    assert!(matches!(error, DaemonClientError::Decode(_)));
                    let cause = error.to_string();
                    assert!(cause.contains("ExecOutputChunk"));
                    assert!(cause.contains("missing required field"));
                }
                1 => assert!(matches!(error, DaemonClientError::Transport(_))),
                _ => {
                    let DaemonClientError::Rpc { error } = error else {
                        panic!("typed error replaced");
                    };
                    assert_eq!(error, remote);
                }
            }
            assert!(events.recv().await.is_none());
            drop(events);
        }
        link.ping_with_timeout(Duration::from_secs(1))
            .await
            .unwrap();
    }
}

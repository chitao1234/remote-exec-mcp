//! Broker-side yamux connection to one daemon.

use std::collections::{HashMap, HashSet};
use std::pin::Pin;
use std::sync::Arc;
use std::sync::Mutex as StdMutex;
use std::sync::atomic::{AtomicU64, Ordering};
use std::task::{Context as TaskContext, Poll};
use std::time::Duration;

use anyhow::Context;
use remote_exec_host::exec::replay_log::{ReplayGap, ReplayGapReason};
use remote_exec_host::exec::session::{ReplaySnapshot, SessionEvent, SessionExit};
use remote_exec_mux::{
    BoxedIo, BoxedIoStream, FrameError, FrameRead, FrameWrite, MuxHandle, MuxStream, RpcError,
    RpcOperation, flush_frame, read_frame, read_response_json, read_welcome, start_client,
    write_hello, write_json, write_request,
};
use remote_exec_proto::error::Error as DomainError;
use remote_exec_proto::generated::contract::{MessageKind, PROTOCOL_VERSION};
use remote_exec_proto::wire_contract::{
    ControlPing, ExecAck, ExecAttach, ExecExit, ExecOutputChunk, ExecTerminateRequest,
    ExecTerminateResponse, ExportOpen, ForwardAccept, ForwardRegister, ForwardRegisterAck,
    ForwardRemove, ForwardRemoveAck, GapInfo, Hello, ImportOpen, ReplayInfo, Roots, TranscriptOpen,
    TranscriptOpenResult, TransferAccept, Welcome,
};
use serde::Serialize;
use serde::de::DeserializeOwned;
use tokio::io::{AsyncRead, AsyncWrite, ReadBuf};
use tokio::net::TcpStream;
use tokio::sync::{Mutex, mpsc};
use yamux::Config;

use crate::config::TargetConfig;
use crate::daemon_client::DaemonClientError;

const CONTROL_TIMEOUT: Duration = Duration::from_secs(10);

/// An inbound forwarded stream accepted by a listen-side daemon.
pub(crate) struct InboundForward {
    pub(crate) stream: MuxStream,
    pub(crate) accept: ForwardAccept,
}

pub(crate) struct TrackedMuxStream {
    inner: MuxStream,
    _activity: StreamActivity,
}

struct StreamActivity(Arc<AtomicU64>);

impl StreamActivity {
    fn new(counter: Arc<AtomicU64>) -> Self {
        counter.fetch_add(1, Ordering::AcqRel);
        Self(counter)
    }
}

impl Drop for StreamActivity {
    fn drop(&mut self) {
        self.0.fetch_sub(1, Ordering::AcqRel);
    }
}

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

// A cancelled forwarding request cannot leave its late ACK for the next caller.
struct ControlStream {
    stream: MuxStream,
    request_active: bool,
}

impl FrameRead for TrackedMuxStream {
    fn poll_frame(
        self: Pin<&mut Self>,
        cx: &mut TaskContext<'_>,
    ) -> Poll<Result<(MessageKind, Vec<u8>), FrameError>> {
        Pin::new(&mut self.get_mut().inner).poll_frame(cx)
    }
}
impl FrameWrite for TrackedMuxStream {
    fn enqueue_frame(&mut self, kind: MessageKind, body: &[u8]) -> Result<(), FrameError> {
        self.inner.enqueue_frame(kind, body)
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

pub(crate) struct DaemonLink {
    handle: MuxHandle,
    control: Mutex<ControlStream>,
    welcome: Welcome,
    cached_info: std::sync::RwLock<Option<remote_exec_proto::rpc::TargetInfoResponse>>,
    next_ping: AtomicU64,
    forward_routes: Arc<Mutex<HashMap<String, mpsc::Sender<InboundForward>>>>,
    connected_at: std::time::Instant,
    in_flight: AtomicU64,
    active_streams: Arc<AtomicU64>,
    active_forwards: Arc<StdMutex<HashSet<String>>>,
    rotate: tokio::sync::Notify,
}

impl DaemonLink {
    pub(crate) async fn connect(
        target_name: &str,
        config: &TargetConfig,
        broker_id: &str,
    ) -> Result<Self, DaemonClientError> {
        let mut last_error = None;
        for (index, address) in std::iter::once(config.base_url.as_str())
            .chain(config.alternative_addresses.iter().map(String::as_str))
            .enumerate()
        {
            match Self::connect_candidate(target_name, config, broker_id, address).await {
                Ok(link) => {
                    if index > 0 {
                        tracing::info!(
                            target = target_name,
                            candidate = address,
                            candidate_index = index,
                            "daemon mux connected through an alternative address"
                        );
                    }
                    return Ok(link);
                }
                Err(error) => {
                    if error.is_connection_rejected() {
                        tracing::error!(
                            target = target_name,
                            candidate = address,
                            candidate_index = index,
                            %error,
                            "daemon address candidate rejected"
                        );
                    } else {
                        tracing::warn!(
                            target = target_name,
                            candidate = address,
                            candidate_index = index,
                            %error,
                            "daemon address candidate failed"
                        );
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
    ) -> Result<Self, DaemonClientError> {
        let io = connect_transport(config, address).await?;
        let link = Self::connect_io(target_name, io, broker_id).await?;
        if let Some(expected_daemon_id) = &config.expected_daemon_id {
            if &link.welcome.daemon_id != expected_daemon_id {
                return Err(DaemonClientError::ConnectionRejected(anyhow::anyhow!(
                    "daemon `{target_name}` welcomed as `{}` instead of expected `{expected_daemon_id}`",
                    link.welcome.daemon_id
                )));
            }
        }
        link.initialize(target_name, config).await?;

        Ok(link)
    }

    pub(crate) async fn initialize(
        &self,
        target_name: &str,
        config: &TargetConfig,
    ) -> Result<(), DaemonClientError> {
        let info = self
            .target_info(config.timeouts.startup_probe_timeout())
            .await?;
        for bucket in [
            info.exec_yield_policy.exec_command,
            info.exec_yield_policy.write_stdin_poll,
            info.exec_yield_policy.write_stdin_input,
        ] {
            if bucket.min_ms > bucket.max_ms
                || !(bucket.min_ms..=bucket.max_ms).contains(&bucket.default_ms)
            {
                return Err(DaemonClientError::ConnectionRejected(anyhow::anyhow!(
                    "daemon advertised an invalid exec yield policy"
                )));
            }
        }
        let checked = crate::target::ensure_expected_daemon_name(
            target_name,
            config.expected_daemon_name.as_deref(),
            &info.target,
        )
        .and_then(|()| {
            crate::target::ensure_expected_daemon_id(
                target_name,
                config.expected_daemon_id.as_deref(),
                &info.daemon_id,
            )
        })
        .and_then(|()| {
            anyhow::ensure!(
                info.daemon_id == self.welcome.daemon_id,
                "daemon metadata identity differs from Welcome"
            );
            Ok(())
        });
        checked.map_err(DaemonClientError::ConnectionRejected)
    }

    pub(crate) async fn connect_io(
        target_name: &str,
        io: BoxedIo,
        broker_id: &str,
    ) -> Result<Self, DaemonClientError> {
        let (handle, mut inbound, _state) = start_client(io, mux_config());
        let forward_routes = Arc::new(Mutex::new(HashMap::new()));
        let dispatcher_routes = forward_routes.clone();
        tokio::spawn(async move {
            run_inbound_dispatcher(&mut inbound, dispatcher_routes).await;
        });

        let (control, welcome) = tokio::time::timeout(CONTROL_TIMEOUT, async {
            let mut control = handle.open_stream().await?;
            write_hello(
                &mut control,
                &Hello {
                    protocol_version: PROTOCOL_VERSION,
                    broker_id: broker_id.to_string(),
                    capabilities: capabilities(),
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
                anyhow::anyhow!("mux handshake timed out after {CONTROL_TIMEOUT:?}"),
            )
        })?
        .map_err(|error| match error {
            remote_exec_mux::MuxError::Protocol(_)
            | remote_exec_mux::MuxError::Frame(_)
            | remote_exec_mux::MuxError::Json(_) => DaemonClientError::ConnectionRejected(
                anyhow::Error::new(error)
                    .context(format!("daemon `{target_name}` rejected the mux handshake")),
            ),
            other => transport_error(target_name, other.into()),
        })?;
        if welcome.protocol_version != PROTOCOL_VERSION {
            return Err(DaemonClientError::ConnectionRejected(anyhow::anyhow!(
                "daemon `{target_name}` negotiated protocol version {}, expected {PROTOCOL_VERSION}",
                welcome.protocol_version
            )));
        }
        tracing::info!(
            target = target_name,
            daemon_id = %welcome.daemon_id,
            connection_id = %welcome.connection_id,
            "daemon mux connection established"
        );
        Ok(Self {
            handle,
            control: Mutex::new(ControlStream {
                stream: control,
                request_active: false,
            }),
            welcome,
            cached_info: std::sync::RwLock::new(None),
            next_ping: AtomicU64::new(1),
            forward_routes,
            connected_at: std::time::Instant::now(),
            in_flight: AtomicU64::new(0),
            active_streams: Arc::new(AtomicU64::new(0)),
            active_forwards: Arc::new(StdMutex::new(HashSet::new())),
            rotate: tokio::sync::Notify::new(),
        })
    }

    pub(crate) fn welcome(&self) -> &Welcome {
        &self.welcome
    }

    pub(crate) fn age(&self) -> Duration {
        self.connected_at.elapsed()
    }

    pub(crate) fn is_idle(&self) -> bool {
        self.in_flight.load(Ordering::Acquire) == 0
            && self.active_streams.load(Ordering::Acquire) == 0
            && self
                .active_forwards
                .lock()
                .unwrap_or_else(|poison| poison.into_inner())
                .is_empty()
    }

    /// Ask the reconnect loop to replace this connection.
    pub(crate) fn request_rotation(&self) {
        self.rotate.notify_one();
    }

    pub(crate) async fn rotation_requested(&self) {
        self.rotate.notified().await;
    }

    pub(crate) fn supports_exec_stream(&self) -> bool {
        self.welcome
            .capabilities
            .iter()
            .any(|capability| capability == "exec_stream")
    }

    pub(crate) fn supports_transcript_sink(&self) -> bool {
        self.welcome
            .capabilities
            .iter()
            .any(|capability| capability == "transcript_sink")
    }
    pub(crate) fn supports_transfer(&self) -> bool {
        self.welcome
            .capabilities
            .iter()
            .any(|capability| capability == "transfer")
    }

    pub(crate) fn supports_transfer_compression(&self) -> bool {
        self.welcome
            .capabilities
            .iter()
            .any(|capability| capability == "transfer_zstd")
    }

    pub(crate) async fn open_transfer_export(
        &self,
        open: &ExportOpen,
    ) -> Result<(TrackedMuxStream, Roots), DaemonClientError> {
        let mut stream = self.open_stream().await?;
        write_json(&mut stream, MessageKind::ExportOpen, open)
            .await
            .map_err(|error| DaemonClientError::Transport(error.into()))?;
        let (kind, body) = read_frame(&mut stream)
            .await
            .map_err(|error| DaemonClientError::Transport(error.into()))?;
        match kind {
            MessageKind::Roots => {
                let roots = serde_json::from_slice(&body)
                    .map_err(|error| DaemonClientError::Decode(anyhow::Error::from(error)))?;
                Ok((stream, roots))
            }
            MessageKind::Error => Err(remote_wire_error(&body)),
            other => Err(DaemonClientError::Decode(anyhow::anyhow!(
                "unexpected transfer export response {}",
                other.name()
            ))),
        }
    }

    pub(crate) async fn open_transfer_import(
        &self,
        open: &ImportOpen,
    ) -> Result<(TrackedMuxStream, TransferAccept), DaemonClientError> {
        let mut stream = self.open_stream().await?;
        write_json(&mut stream, MessageKind::ImportOpen, open)
            .await
            .map_err(|error| DaemonClientError::Transport(error.into()))?;
        let (kind, body) = read_frame(&mut stream)
            .await
            .map_err(|error| DaemonClientError::Transport(error.into()))?;
        match kind {
            MessageKind::TransferAccept => {
                let accept = serde_json::from_slice(&body)
                    .map_err(|error| DaemonClientError::Decode(anyhow::Error::from(error)))?;
                Ok((stream, accept))
            }
            MessageKind::Error => Err(remote_wire_error(&body)),
            other => Err(DaemonClientError::Decode(anyhow::anyhow!(
                "unexpected transfer import response {}",
                other.name()
            ))),
        }
    }

    pub(crate) async fn open_transcript_sink(
        &self,
        public_session_id: &str,
    ) -> Result<Option<(MuxStream, TranscriptOpenResult)>, DaemonClientError> {
        if !self.supports_transcript_sink() {
            return Ok(None);
        }
        let mut stream = self
            .handle
            .open_stream()
            .await
            .map_err(|error| DaemonClientError::Transport(error.into()))?;
        write_json(
            &mut stream,
            MessageKind::TranscriptOpen,
            &TranscriptOpen {
                public_session_id: public_session_id.to_string(),
            },
        )
        .await
        .map_err(|error| DaemonClientError::Transport(error.into()))?;
        let (kind, body) = read_frame(&mut stream)
            .await
            .map_err(|error| DaemonClientError::Transport(error.into()))?;
        match kind {
            MessageKind::TranscriptOpenResult => {
                let result = serde_json::from_slice(&body)
                    .map_err(|error| DaemonClientError::Decode(anyhow::Error::from(error)))?;
                Ok(Some((stream, result)))
            }
            MessageKind::Error => {
                let error: remote_exec_proto::wire_contract::Error = serde_json::from_slice(&body)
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
        let activity = StreamActivity::new(self.active_streams.clone());
        let inner = self
            .handle
            .open_stream()
            .await
            .map_err(|error| DaemonClientError::Transport(error.into()))?;
        Ok(TrackedMuxStream {
            inner,
            _activity: activity,
        })
    }

    pub(crate) fn state(&self) -> tokio::sync::watch::Receiver<remote_exec_mux::MuxState> {
        self.handle.state()
    }

    pub(crate) fn is_closed(&self) -> bool {
        self.handle.is_closed()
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
            .control_request(
                MessageKind::ForwardRegister,
                registration,
                MessageKind::ForwardRegisterAck,
                &registration.forward_id,
            )
            .await?;
        if let Some(error) = ack.error {
            return Err(DaemonClientError::Rpc {
                error: remote_exec_mux::wire_to_domain(&error),
            });
        }
        self.active_forwards
            .lock()
            .unwrap_or_else(|poison| poison.into_inner())
            .insert(registration.forward_id.clone());
        Ok(ack.listen_endpoint)
    }

    pub(crate) async fn remove_forward(&self, forward_id: &str) -> Result<(), DaemonClientError> {
        let removal = ForwardRemove {
            forward_id: forward_id.to_string(),
        };
        let _: ForwardRemoveAck = self
            .control_request(
                MessageKind::ForwardRemove,
                &removal,
                MessageKind::ForwardRemoveAck,
                forward_id,
            )
            .await?;
        self.active_forwards
            .lock()
            .unwrap_or_else(|poison| poison.into_inner())
            .remove(forward_id);
        Ok(())
    }

    async fn control_request<Req, Ack>(
        &self,
        kind: MessageKind,
        request: &Req,
        expected: MessageKind,
        expected_forward_id: &str,
    ) -> Result<Ack, DaemonClientError>
    where
        Req: Serialize,
        Ack: DeserializeOwned,
    {
        let _in_flight = RpcInFlight::new(&self.in_flight);
        let mut control = self.control.lock().await;
        if control.request_active {
            self.handle.close();
            return Err(transport_error(
                "daemon",
                anyhow::anyhow!("interrupted control request; reconnecting"),
            ));
        }
        control.request_active = true;
        let result = tokio::time::timeout(CONTROL_TIMEOUT, async {
            // Only an earlier timed-out ping may leave bytes pending here.
            flush_frame(&mut control.stream)
                .await
                .map_err(|error| DaemonClientError::Transport(error.into()))?;
            write_json(&mut control.stream, kind, request)
                .await
                .map_err(|error| DaemonClientError::Transport(error.into()))?;
            loop {
                let (kind, body) = read_frame(&mut control.stream)
                    .await
                    .map_err(|error| DaemonClientError::Transport(error.into()))?;
                match kind {
                    MessageKind::Ping => {
                        let ping: ControlPing = serde_json::from_slice(&body)
                            .map_err(|error| DaemonClientError::Decode(error.into()))?;
                        write_json(&mut control.stream, MessageKind::Pong, &ping)
                            .await
                            .map_err(|error| DaemonClientError::Transport(error.into()))?;
                    }
                    MessageKind::Pong => {}
                    MessageKind::Error => return Err(remote_wire_error(&body)),
                    kind if kind == expected => {
                        let value: serde_json::Value = serde_json::from_slice(&body)
                            .map_err(|error| DaemonClientError::Decode(error.into()))?;
                        if value.get("forward_id").and_then(serde_json::Value::as_str)
                            != Some(expected_forward_id)
                        {
                            return Err(DaemonClientError::Decode(anyhow::anyhow!(
                                "control acknowledgement belongs to another forward"
                            )));
                        }
                        return serde_json::from_value(value)
                            .map_err(|error| DaemonClientError::Decode(error.into()));
                    }
                    other => {
                        return Err(DaemonClientError::Decode(anyhow::anyhow!(
                            "unexpected control message {}",
                            other.name()
                        )));
                    }
                }
            }
        })
        .await;
        match result {
            Ok(result) => {
                control.request_active = false;
                if matches!(&result, Err(error) if !matches!(error, DaemonClientError::Rpc { .. }))
                {
                    self.handle.close();
                }
                result
            }
            Err(_) => {
                self.handle.close();
                Err(transport_error(
                    "daemon",
                    anyhow::anyhow!("daemon control request timed out; reconnecting"),
                ))
            }
        }
    }

    pub(crate) fn cached_info(&self) -> Option<remote_exec_proto::rpc::TargetInfoResponse> {
        self.cached_info
            .read()
            .expect("daemon metadata lock poisoned")
            .clone()
    }

    #[cfg(test)]
    pub(crate) async fn ping(&self) -> Result<(), DaemonClientError> {
        self.ping_with_timeout(CONTROL_TIMEOUT).await
    }

    pub(crate) async fn ping_with_timeout(
        &self,
        timeout: Duration,
    ) -> Result<(), DaemonClientError> {
        let sequence = self.next_ping.fetch_add(1, Ordering::Relaxed);
        let result = tokio::time::timeout(timeout, async {
            let mut control = self.control.lock().await;
            if control.request_active {
                self.handle.close();
                return Err(transport_error(
                    "daemon",
                    anyhow::anyhow!("interrupted control request; reconnecting"),
                ));
            }
            flush_frame(&mut control.stream)
                .await
                .map_err(|error| transport_error("daemon", error.into()))?;
            write_json(
                &mut control.stream,
                MessageKind::Ping,
                &ControlPing { sequence },
            )
            .await
            .map_err(|error| transport_error("daemon", error.into()))?;
            loop {
                let (kind, body) = remote_exec_mux::read_frame(&mut control.stream)
                    .await
                    .map_err(|error| transport_error("daemon", error.into()))?;
                match kind {
                    MessageKind::Pong => {
                        let pong: ControlPing = serde_json::from_slice(&body).map_err(|error| {
                            DaemonClientError::Decode(anyhow::Error::from(error))
                        })?;
                        if pong.sequence == sequence {
                            return Ok(());
                        }
                    }
                    MessageKind::Error => {
                        let error: remote_exec_proto::wire_contract::Error =
                            serde_json::from_slice(&body).map_err(|error| {
                                DaemonClientError::Decode(anyhow::Error::from(error))
                            })?;
                        return Err(DaemonClientError::Rpc {
                            error: remote_exec_mux::wire_to_domain(&error),
                        });
                    }
                    other => {
                        return Err(DaemonClientError::Decode(anyhow::anyhow!(
                            "unexpected control message {}",
                            other.name()
                        )));
                    }
                }
            }
        })
        .await;
        match result {
            Ok(result) => {
                if result.is_err() {
                    self.handle.close();
                }
                result
            }
            Err(_) => Err(DaemonClientError::Transport(anyhow::anyhow!(
                "daemon control ping timed out"
            ))),
        }
    }

    pub(crate) async fn target_info(
        &self,
        timeout: Duration,
    ) -> Result<remote_exec_proto::rpc::TargetInfoResponse, DaemonClientError> {
        let info: remote_exec_proto::rpc::TargetInfoResponse = self
            .rpc_with_timeout(RpcOperation::TargetInfo, &(), timeout)
            .await?;
        *self
            .cached_info
            .write()
            .expect("daemon metadata lock poisoned") = Some(info.clone());
        Ok(info)
    }

    pub(crate) async fn attach_exec(
        &self,
        attach: &ExecAttach,
    ) -> Result<crate::exec_stream::ExecStream, DaemonClientError> {
        let mut stream = self
            .handle
            .open_stream()
            .await
            .map_err(|error| DaemonClientError::Transport(error.into()))?;
        write_json(&mut stream, MessageKind::ExecAttach, attach)
            .await
            .map_err(|error| DaemonClientError::Transport(error.into()))?;

        // The daemon answers an attach with either a replay/output frame or a
        // structured error before any stream data. Surface the error instead of
        // silently ending the relay stream.
        let (first_kind, first_body) = read_frame(&mut stream)
            .await
            .map_err(|error| DaemonClientError::Transport(error.into()))?;
        if first_kind == MessageKind::Error {
            let error: DomainError = serde_json::from_slice(&first_body)
                .map_err(|error| DaemonClientError::Decode(anyhow::Error::new(error)))?;
            return Err(DaemonClientError::Rpc { error });
        }
        let first_event = decode_exec_event(first_kind, &first_body).ok_or_else(|| {
            DaemonClientError::Decode(anyhow::anyhow!(
                "unexpected exec attach frame {}",
                first_kind.name()
            ))
        })?;
        let (mut reader, mut writer) = stream.into_split();
        let (event_tx, event_rx) = mpsc::channel(64);
        let (ack_tx, mut ack_rx) = mpsc::channel::<crate::exec_stream::ExecAckRequest>(64);
        let (terminal_tx, terminal_rx) = tokio::sync::oneshot::channel::<ExecAck>();
        let _ = event_tx.send(first_event).await;

        // ExecExit completes output delivery. The stream stays readable until
        // the daemon confirms that terminal ACK retired its ownership slot.
        let reader_task = tokio::spawn(async move {
            loop {
                let Ok((kind, body)) = read_frame(&mut reader).await else {
                    break;
                };
                if kind == MessageKind::Error {
                    break;
                }
                if kind == MessageKind::ExecAck {
                    if let Ok(ack) = serde_json::from_slice::<ExecAck>(&body) {
                        if ack.terminal {
                            let _ = terminal_tx.send(ack);
                            break;
                        }
                    }
                    continue;
                }
                let Some(event) = decode_exec_event(kind, &body) else {
                    continue;
                };
                if event_tx.send(event).await.is_err() {
                    break;
                }
            }
        });

        let ack_task = tokio::spawn(async move {
            while let Some(request) = ack_rx.recv().await {
                let ack = ExecAck {
                    through_offset: request.through_offset,
                    terminal: request.terminal,
                    caller_fetch: request.caller_fetch,
                };
                if request.terminal {
                    let retired = tokio::time::timeout(CONTROL_TIMEOUT, async {
                        write_json(&mut writer, MessageKind::ExecAck, &ack)
                            .await
                            .ok()?;
                        let peer = terminal_rx.await.ok()?;
                        if !peer.terminal || peer.through_offset < request.through_offset {
                            return None;
                        }
                        tokio::io::AsyncWriteExt::shutdown(&mut writer).await.ok()?;
                        Some(())
                    })
                    .await;
                    if matches!(retired, Ok(Some(()))) {
                        if let Some(confirmed) = request.confirmed {
                            let _ = confirmed.send(());
                        }
                    }
                    return;
                }
                if write_json(&mut writer, MessageKind::ExecAck, &ack)
                    .await
                    .is_err()
                {
                    break;
                }
                if let Some(written) = request.confirmed {
                    let _ = written.send(());
                }
            }
            let _ = tokio::io::AsyncWriteExt::shutdown(&mut writer).await;
        });

        Ok(crate::exec_stream::ExecStream::new(
            event_rx,
            ack_tx,
            vec![reader_task, ack_task],
        ))
    }

    pub(crate) async fn exec_start(
        &self,
        request: &remote_exec_proto::rpc::ExecStartRequest,
        timeout: Duration,
    ) -> Result<remote_exec_proto::rpc::ExecControlResponse, DaemonClientError> {
        self.rpc_with_timeout(RpcOperation::ExecStart, request, timeout)
            .await
    }

    pub(crate) async fn exec_write(
        &self,
        request: &remote_exec_proto::rpc::ExecWriteRequest,
        timeout: Duration,
    ) -> Result<remote_exec_proto::rpc::ExecControlResponse, DaemonClientError> {
        self.rpc_with_timeout(RpcOperation::ExecWrite, request, timeout)
            .await
    }

    pub(crate) async fn exec_terminate(
        &self,
        request: &ExecTerminateRequest,
        timeout: Duration,
    ) -> Result<ExecTerminateResponse, DaemonClientError> {
        self.rpc_with_timeout(RpcOperation::ExecTerminate, request, timeout)
            .await
    }

    pub(crate) async fn rpc_with_timeout<Req, Resp>(
        &self,
        operation: RpcOperation,
        request: &Req,
        timeout: Duration,
    ) -> Result<Resp, DaemonClientError>
    where
        Req: Serialize,
        Resp: DeserializeOwned,
    {
        match tokio::time::timeout(timeout, self.rpc_inner(operation, request)).await {
            Ok(result) => result,
            Err(_) => Err(DaemonClientError::RequestTimeout(anyhow::anyhow!(
                "{operation:?} RPC timed out after {timeout:?}"
            ))),
        }
    }

    async fn rpc_inner<Req, Resp>(
        &self,
        operation: RpcOperation,
        request: &Req,
    ) -> Result<Resp, DaemonClientError>
    where
        Req: Serialize,
        Resp: DeserializeOwned,
    {
        let _in_flight = RpcInFlight::new(&self.in_flight);
        let mut stream = self
            .handle
            .open_stream()
            .await
            .map_err(|error| DaemonClientError::Transport(error.into()))?;
        write_request(&mut stream, operation, request)
            .await
            .map_err(|error| DaemonClientError::Transport(error.into()))?;
        read_response_json(&mut stream, operation)
            .await
            .map_err(map_rpc_error)
    }
}

struct RpcInFlight<'a> {
    counter: &'a AtomicU64,
}

impl<'a> RpcInFlight<'a> {
    fn new(counter: &'a AtomicU64) -> Self {
        counter.fetch_add(1, Ordering::AcqRel);
        Self { counter }
    }
}

impl Drop for RpcInFlight<'_> {
    fn drop(&mut self) {
        self.counter.fetch_sub(1, Ordering::AcqRel);
    }
}

fn decode_exec_event(kind: MessageKind, body: &[u8]) -> Option<SessionEvent> {
    match kind {
        MessageKind::ReplayInfo => serde_json::from_slice::<ReplayInfo>(body).ok().map(|info| {
            SessionEvent::ReplayInfo(ReplaySnapshot {
                earliest_offset: info.earliest_offset,
                total_bytes: info.total_bytes,
                gaps: info.gaps.into_iter().map(map_gap).collect(),
            })
        }),
        MessageKind::ExecOutputChunk => {
            serde_json::from_slice::<ExecOutputChunk>(body)
                .ok()
                .map(|chunk| SessionEvent::Output {
                    seq: chunk.seq,
                    text: chunk.text,
                })
        }
        MessageKind::ExecGap => {
            serde_json::from_slice::<GapInfo>(body)
                .ok()
                .map(|gap| SessionEvent::Gap {
                    from_offset: gap.from_offset,
                    to_offset: gap.to_offset,
                })
        }
        MessageKind::ExecExit => serde_json::from_slice::<ExecExit>(body).ok().map(|frame| {
            let exit = match frame.signal {
                Some(signal) => SessionExit::Signaled(signal),
                None => SessionExit::Exited(frame.code),
            };
            SessionEvent::Exit {
                exit,
                wall_time_ms: frame.wall_time_ms,
            }
        }),
        _ => None,
    }
}

fn map_gap(gap: GapInfo) -> ReplayGap {
    ReplayGap {
        from_offset: gap.from_offset,
        to_offset: gap.to_offset,
        reason: ReplayGapReason::ReplayOverflow,
    }
}

fn map_rpc_error(error: RpcError) -> DaemonClientError {
    match error {
        RpcError::Transport(error) => DaemonClientError::Transport(error.into()),
        RpcError::Remote(error) => DaemonClientError::Rpc { error },
        RpcError::Protocol(message) => DaemonClientError::Decode(anyhow::anyhow!(message)),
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
        if pending.len() >= MAX_PENDING_PREFACES {
            tracing::debug!("rejecting inbound mux stream: too many pending prefaces");
            continue;
        }
        let routes = routes.clone();
        pending.spawn(async move {
        match tokio::time::timeout(CONTROL_TIMEOUT, read_frame(&mut stream)).await {
            Err(_) => tracing::debug!("inbound mux stream preface timed out"),
            Ok(result) => match result {
            Ok((MessageKind::ForwardAccept, body)) => {
                match serde_json::from_slice::<ForwardAccept>(&body) {
                    Ok(accept) => {
                        let sender = routes.lock().await.get(&accept.forward_id).cloned();
                        if let Some(sender) = sender {
                            if let Err(error) = sender.try_send(InboundForward { stream, accept }) {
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
) -> Result<BoxedIo, DaemonClientError> {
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
        TcpStream::connect(&socket_address),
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
        crate::config::TargetTransportKind::Http => Ok(Box::new(connect) as Box<dyn BoxedIoStream>),
        crate::config::TargetTransportKind::Https => {
            #[cfg(feature = "broker-tls")]
            {
                let connector = crate::broker_tls::build_daemon_tls_connector(config)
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
                Ok(Box::new(tls) as Box<dyn BoxedIoStream>)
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

fn capabilities() -> Vec<String> {
    vec!["mux".to_string(), "rpc".to_string(), "forward".to_string()]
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

fn remote_wire_error(body: &[u8]) -> DaemonClientError {
    match serde_json::from_slice::<remote_exec_proto::wire_contract::Error>(body) {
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
                write_json(
                    &mut stream,
                    MessageKind::ForwardAccept,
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
        write_json(
            &mut healthy,
            MessageKind::ForwardAccept,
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
}

#[cfg(test)]
mod tests {
    use super::DaemonLink;
    use crate::config::{TargetConfig, TargetTimeoutConfig};
    use remote_exec_mux::RpcOperation;
    use remote_exec_proto::wire_contract::{ForwardProtocol, ForwardRegister, ForwardRole};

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
    async fn bounded_rpc_times_out_without_a_daemon_response() {
        let (client_io, server_io) = tokio::io::duplex(64 * 1024);
        let (_handle, mut inbound, _state) =
            remote_exec_mux::start_server(Box::new(server_io), yamux::Config::default());
        tokio::spawn(async move {
            let Some(mut control) = inbound.recv().await else {
                return;
            };
            let _ = remote_exec_mux::read_hello(&mut control).await;
            let welcome = remote_exec_proto::wire_contract::Welcome {
                protocol_version: remote_exec_proto::generated::contract::PROTOCOL_VERSION,
                daemon_id: "slow-daemon".to_string(),
                instance_id: remote_exec_proto::wire_contract::InstanceId([7; 16]),
                connection_id: "slow-connection".to_string(),
                capabilities: vec!["rpc".to_string()],
            };
            let _ = remote_exec_mux::write_welcome(&mut control, &welcome).await;
            while let Some(mut stream) = inbound.recv().await {
                let _ = remote_exec_mux::read_frame(&mut stream).await;
                tokio::time::sleep(std::time::Duration::from_secs(5)).await;
            }
        });

        let link = DaemonLink::connect_io("slow-daemon", Box::new(client_io), "broker")
            .await
            .unwrap();
        let result = link
            .rpc_with_timeout::<_, remote_exec_proto::rpc::FileReadResponse>(
                RpcOperation::FileRead,
                &remote_exec_proto::rpc::FileReadRequest {
                    path: "slow.txt".to_string(),
                    offset: None,
                    limit: 1,
                    max_bytes: 1024,
                },
                std::time::Duration::from_millis(50),
            )
            .await;
        let error = match result {
            Ok(_) => panic!("stalled daemon must not complete the RPC"),
            Err(error) => error,
        };
        assert!(error.to_string().contains("timed out"), "{error}");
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
            daemon_id: Some(daemon_id.to_string()),
            state_dir: Some(root.join("daemon-state")),
            source_path: None,
            allowed_brokers: None,
            expected_broker_id: None,
            max_sessions_per_broker: 64,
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
        config.expected_daemon_id = Some("daemon-a".to_string());

        let link = DaemonLink::connect("builder-a", &config, "broker-test")
            .await
            .unwrap();
        assert_eq!(link.welcome().daemon_id, "daemon-a");
        drop(link);

        // Without an expected identity the primary is valid, and remains first.
        config.expected_daemon_id = None;
        let primary = DaemonLink::connect("builder-a", &config, "broker-test")
            .await
            .unwrap();
        assert_eq!(primary.welcome().daemon_id, "wrong-daemon");

        let _ = wrong_shutdown.send(());
        let _ = right_shutdown.send(());
        let _ = wrong_handle.await;
        let _ = right_handle.await;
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
                broker_id: None,
                ca_common_name: "remote-exec-ca".to_string(),
                broker_common_name: "remote-exec-broker".to_string(),
                daemon_specs: vec![DaemonCertSpec {
                    target: "builder-a".to_string(),
                    daemon_id: Some("daemon-a".to_string()),
                    sans: vec![SubjectAltName::Dns("localhost".to_string())],
                }],
            },
        );
        let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
        let addr = listener.local_addr().unwrap();
        let mut daemon = daemon_config(tempdir.path(), addr, "daemon-a");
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
            skip_server_name_verification: false,
            pinned_server_cert_pem: None,
            expected_daemon_name: Some("builder-a".to_string()),
            expected_daemon_id: Some("daemon-a".to_string()),
        };
        let rejected =
            DaemonLink::connect_candidate("builder-a", &config, "broker-test", &config.base_url)
                .await;
        match rejected {
            Err(error) => assert!(error.is_connection_rejected(), "{error}"),
            Ok(_) => panic!("IP candidate without a matching IP SAN must be rejected"),
        }
        let link = DaemonLink::connect("builder-a", &config, "broker-test")
            .await
            .unwrap();
        assert_eq!(link.welcome().daemon_id, "daemon-a");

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
            skip_server_name_verification: false,
            pinned_server_cert_pem: None,
            expected_daemon_name: Some("builder-a".to_string()),
            expected_daemon_id: None,
        }
    }

    #[tokio::test]
    async fn rotation_waits_for_active_streams_and_forward_registrations() {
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
        assert!(!link.is_idle());
        link.remove_forward("fwd-rotation-test").await.unwrap();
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
        assert_eq!(link.welcome().daemon_id, "daemon-a");

        link.ping().await.unwrap();
        let info = link
            .target_info(std::time::Duration::from_secs(10))
            .await
            .unwrap();
        assert_eq!(info.target, "builder-a");
        assert!(!info.identity.daemon_version.is_empty());

        let response = link
            .exec_start(
                &remote_exec_proto::rpc::ExecStartRequest {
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
        let mut output = link
            .attach_exec(&remote_exec_proto::wire_contract::ExecAttach {
                daemon_session_id: response.daemon_session_id,
                from_offset: 0,
            })
            .await
            .unwrap();
        let mut text = String::new();
        while let Some(event) = output.recv().await {
            match event {
                remote_exec_host::exec::session::SessionEvent::Output { text: chunk, .. } => {
                    text.push_str(&chunk)
                }
                remote_exec_host::exec::session::SessionEvent::Exit { .. } => break,
                _ => {}
            }
        }
        assert_eq!(text, "mux-link");

        link.ping().await.unwrap();
        assert_eq!(
            link.cached_info().unwrap().daemon_instance_id,
            info.daemon_instance_id
        );

        let _ = shutdown.send(());
        let _ = handle.await;
    }
}

#[cfg(test)]
mod instance_id_tests {
    use super::hex_id;

    #[test]
    fn welcome_instance_id_renders_the_startup_id_shape() {
        let bytes = [
            0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef, 0x01, 0x23, 0x45, 0x67, 0x89, 0xab,
            0xcd, 0xef,
        ];
        assert_eq!(
            format!("inst_{}", hex_id(&bytes)),
            "inst_0123456789abcdef0123456789abcdef"
        );
    }
}

#[cfg(test)]
pub(crate) mod health_tests {
    use super::*;
    use crate::daemon_client::DaemonLinkSlot;
    use crate::target::CachedTargetHealthStatus;

    pub(crate) async fn idle_link() -> (Arc<DaemonLink>, remote_exec_mux::MuxHandle, MuxStream) {
        let (client, server) = tokio::io::duplex(64 * 1024);
        let (handle, mut inbound, _) =
            remote_exec_mux::start_server(Box::new(server), mux_config());
        let connecting = tokio::spawn(DaemonLink::connect_io("test", Box::new(client), "broker"));
        let mut control = inbound.recv().await.unwrap();
        remote_exec_mux::read_hello(&mut control).await.unwrap();
        remote_exec_mux::write_welcome(
            &mut control,
            &Welcome {
                protocol_version: PROTOCOL_VERSION,
                daemon_id: "test".to_string(),
                instance_id: remote_exec_proto::wire_contract::InstanceId([1; 16]),
                connection_id: "test".to_string(),
                capabilities: vec!["rpc".to_string()],
            },
        )
        .await
        .unwrap();
        (
            Arc::new(connecting.await.unwrap().unwrap()),
            handle,
            control,
        )
    }

    #[tokio::test]
    async fn late_partial_pong_survives_timeout_at_every_frame_byte() {
        use tokio::io::AsyncWriteExt;
        let sample =
            remote_exec_proto::envelope::encode_frame(MessageKind::Pong, br#"{"sequence":1}"#)
                .unwrap();
        for cut in 1..sample.len() {
            let (link, _handle, mut control) = idle_link().await;
            let first_link = link.clone();
            let first = tokio::spawn(async move {
                first_link
                    .ping_with_timeout(Duration::from_millis(20))
                    .await
            });
            let (kind, body) = read_frame(&mut control).await.unwrap();
            assert_eq!(kind, MessageKind::Ping);
            let frame =
                remote_exec_proto::envelope::encode_frame(MessageKind::Pong, &body).unwrap();
            control.write_all(&frame[..cut]).await.unwrap();
            assert!(first.await.unwrap().is_err());
            assert!(
                !link.is_closed(),
                "a missed pong must retain reusable framing state"
            );
            let second_link = link.clone();
            let second =
                tokio::spawn(
                    async move { second_link.ping_with_timeout(Duration::from_secs(1)).await },
                );
            let (kind, body) = read_frame(&mut control).await.unwrap();
            assert_eq!(kind, MessageKind::Ping);
            control.write_all(&frame[cut..]).await.unwrap();
            write_json(
                &mut control,
                MessageKind::Pong,
                &serde_json::from_slice::<ControlPing>(&body).unwrap(),
            )
            .await
            .unwrap();
            second.await.unwrap().unwrap();
            assert!(!link.is_closed());
        }
    }

    #[tokio::test]
    async fn cancelled_control_request_cannot_lend_its_ack_to_another_request() {
        use tokio::io::AsyncWriteExt;
        let (link, _handle, mut control) = idle_link().await;
        let request_link = link.clone();
        let request = tokio::spawn(async move {
            request_link
                .register_forward(&ForwardRegister {
                    forward_id: "first-forward".into(),
                    role: remote_exec_proto::wire_contract::ForwardRole::Connect,
                    protocol: remote_exec_proto::wire_contract::ForwardProtocol::Tcp,
                    listen_endpoint: "127.0.0.1:0".into(),
                    connect_endpoint: "127.0.0.1:9".into(),
                })
                .await
        });
        let (kind, _) = read_frame(&mut control).await.unwrap();
        assert_eq!(kind, MessageKind::ForwardRegister);
        let ack = remote_exec_proto::envelope::encode_frame(
            MessageKind::ForwardRegisterAck,
            br#"{"forward_id":"first-forward"}"#,
        )
        .unwrap();
        control.write_all(&ack[..2]).await.unwrap();
        request.abort();
        assert!(request.await.unwrap_err().is_cancelled());
        assert!(link.remove_forward("second-forward").await.is_err());
        assert!(
            link.is_closed(),
            "abandoned side-effect acknowledgement must reconnect before reuse"
        );
    }

    #[tokio::test]
    async fn control_acknowledgement_must_match_the_forward() {
        let (link, _handle, mut control) = idle_link().await;
        let request_link = link.clone();
        let request =
            tokio::spawn(async move { request_link.remove_forward("expected-forward").await });
        let (kind, _) = read_frame(&mut control).await.unwrap();
        assert_eq!(kind, MessageKind::ForwardRemove);
        write_json(
            &mut control,
            MessageKind::ForwardRemoveAck,
            &ForwardRemoveAck {
                forward_id: "other-forward".into(),
            },
        )
        .await
        .unwrap();
        assert!(request.await.unwrap().is_err());
        assert!(link.is_closed());
    }

    #[tokio::test]
    async fn stale_connection_events_cannot_change_replacement_health() {
        let (old, _old_handle, _old_control) = idle_link().await;
        let (new, _new_handle, _new_control) = idle_link().await;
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
        slot.update(&new, CachedTargetHealthStatus::MaybeUnhealthy);
        assert_eq!(
            slot.snapshot().health,
            Some(CachedTargetHealthStatus::MaybeUnhealthy)
        );
        slot.clear(&new);
        assert!(slot.snapshot().link.is_none());
    }

    #[tokio::test]
    async fn ping_timeout_includes_control_queue_wait() {
        let (link, _handle, _control) = idle_link().await;
        let _held = link.control.lock().await;
        let result = tokio::time::timeout(
            Duration::from_secs(1),
            link.ping_with_timeout(Duration::from_millis(25)),
        )
        .await;
        assert!(
            result
                .expect("ping must time out while waiting for the control lock")
                .is_err()
        );
    }
}

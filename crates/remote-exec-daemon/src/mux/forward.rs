//! Daemon-side yamux forwarding.

use std::collections::HashMap;
use std::future::Future;
use std::net::SocketAddr;
use std::sync::atomic::{AtomicU64, AtomicUsize, Ordering};
use std::sync::{Arc, Mutex as StdMutex};

use remote_exec_mux::{MuxHandle, MuxStream, read_frame, write_frame, write_json};
use remote_exec_proto::error::Error as DomainError;
use remote_exec_proto::generated::contract::MessageKind;
use remote_exec_proto::rpc::RpcErrorCode;
use remote_exec_proto::system_error;
use remote_exec_proto::wire_contract::{
    DatagramHeader, ForwardAccept, ForwardDial, ForwardProtocol, ForwardRegister, ForwardRole,
};
use tokio::net::{TcpListener, TcpStream, UdpSocket, lookup_host};
use tokio::sync::{Mutex, Notify};
use tokio::task::{JoinHandle, JoinSet};
use tokio_util::sync::CancellationToken;

pub(crate) struct ForwardRuntimeLimits {
    pub(crate) connect_timeout: std::time::Duration,
    pub(crate) max_active_tcp_streams: usize,
    pub(crate) max_udp_peers: usize,
}

pub(crate) struct ForwardManager {
    handle: Arc<MuxHandle>,
    shutdown: CancellationToken,
    connection_id: String,
    broker_id: String,
    ownership: crate::ownership::Ownership,
    registry: Arc<ForwardRegistry>,
    connect_timeout: std::time::Duration,
    max_active_tcp_streams: usize,
    max_udp_peers: usize,
}

/// Forward records outlive the individual registration/removal waiter.
pub(crate) struct ForwardRegistry {
    entries: Mutex<HashMap<(String, String, bool), Arc<RetainedForward>>>,
    grace: std::time::Duration,
    jobs: StdMutex<JoinSet<()>>,
}

struct ForwardReservation {
    ownership: crate::ownership::Ownership,
    broker_id: String,
}

impl Drop for ForwardReservation {
    fn drop(&mut self) {
        self.ownership.release_forward(&self.broker_id);
    }
}

struct RetainedForward {
    broker_id: String,
    forward_id: String,
    role: ForwardRole,
    protocol: ForwardProtocol,
    connect_endpoint: String,
    active_tcp_streams: Arc<AtomicUsize>,
    state: StdMutex<ForwardState>,
    changed: Notify,
    closed: CancellationToken,
    reservation: StdMutex<Option<ForwardReservation>>,
}

enum ForwardState {
    Opening(Arc<PreparingForward>),
    Open(OpenForward),
    Closing { connection_id: String },
}

struct PreparingForward {
    connection_id: String,
    cancel: CancellationToken,
    accepted: CancellationToken,
    prepared: StdMutex<Option<Result<PreparedListener, DomainError>>>,
}

struct OpenForward {
    connection_id: String,
    bound_endpoint: Option<String>,
    listener: Option<RetainedListener>,
    cancel: CancellationToken,
    task: Option<JoinHandle<()>>,
    detached_at: Option<std::time::Instant>,
}

enum RetainedListener {
    Tcp(Arc<TcpListener>),
    Udp(Arc<UdpSocket>),
}

type PreparedListener = (Option<String>, Option<RetainedListener>);

/// A cancelled registration waiter abandons only its own provisional entry.
struct RegistrationInterest {
    cancel: CancellationToken,
    accepted: bool,
}

impl Drop for RegistrationInterest {
    fn drop(&mut self) {
        if !self.accepted {
            self.cancel.cancel();
        }
    }
}

impl RetainedForward {
    fn key(&self) -> (String, String, bool) {
        (
            self.broker_id.clone(),
            self.forward_id.clone(),
            self.role == ForwardRole::Connect,
        )
    }

    fn state(&self) -> std::sync::MutexGuard<'_, ForwardState> {
        self.state
            .lock()
            .unwrap_or_else(|poison| poison.into_inner())
    }
}

impl ForwardRegistry {
    pub(crate) fn new(
        _ownership: crate::ownership::Ownership,
        grace: std::time::Duration,
    ) -> Arc<Self> {
        let registry = Arc::new(Self {
            entries: Mutex::new(HashMap::new()),
            grace,
            jobs: StdMutex::new(JoinSet::new()),
        });
        if let Ok(handle) = tokio::runtime::Handle::try_current() {
            let weak = Arc::downgrade(&registry);
            handle.spawn(async move {
                loop {
                    tokio::time::sleep(std::time::Duration::from_secs(1)).await;
                    let Some(registry) = weak.upgrade() else {
                        break;
                    };
                    registry.sweep_expired().await;
                    registry.reap_jobs();
                }
            });
        }
        registry
    }

    fn reap_jobs(&self) {
        let mut jobs = self
            .jobs
            .lock()
            .unwrap_or_else(|poison| poison.into_inner());
        while let Some(result) = jobs.try_join_next() {
            if let Err(error) = result {
                tracing::error!(%error, "forward lifecycle job stopped unexpectedly");
            }
        }
    }

    fn spawn_job(&self, future: impl Future<Output = ()> + Send + 'static) {
        self.reap_jobs();
        self.jobs
            .lock()
            .unwrap_or_else(|poison| poison.into_inner())
            .spawn(future);
    }

    async fn finish(&self, entry: &Arc<RetainedForward>) {
        let mut entries = self.entries.lock().await;
        if entries
            .get(&entry.key())
            .is_some_and(|current| Arc::ptr_eq(current, entry))
        {
            entries.remove(&entry.key());
        }
        // Return quota when resources are actually gone, even if a waiter
        // still holds an Arc to the completed record.
        entry
            .reservation
            .lock()
            .unwrap_or_else(|poison| poison.into_inner())
            .take();
        entry.closed.cancel();
        entry.changed.notify_waiters();
    }

    fn close_open(self: &Arc<Self>, entry: Arc<RetainedForward>, mut open: OpenForward) {
        open.cancel.cancel();
        let registry = self.clone();
        self.spawn_job(async move {
            if let Some(task) = open.task.take() {
                let _ = task.await;
            }
            drop(open);
            registry.finish(&entry).await;
        });
    }

    async fn sweep_expired(self: &Arc<Self>) {
        let entries = self.entries.lock().await;
        let expired_at = std::time::Instant::now()
            .checked_sub(self.grace)
            .unwrap_or_else(std::time::Instant::now);
        for entry in entries.values() {
            let mut state = entry.state();
            let expired = matches!(&*state, ForwardState::Open(open)
                if open.detached_at.is_some_and(|at| at <= expired_at));
            if expired {
                let connection_id = match &*state {
                    ForwardState::Open(open) => open.connection_id.clone(),
                    _ => unreachable!(),
                };
                if let ForwardState::Open(open) =
                    std::mem::replace(&mut *state, ForwardState::Closing { connection_id })
                {
                    self.close_open(entry.clone(), open);
                }
            }
        }
    }
}

impl ForwardManager {
    pub(crate) fn new(
        handle: Arc<MuxHandle>,
        shutdown: CancellationToken,
        connection_id: String,
        broker_id: String,
        ownership: crate::ownership::Ownership,
        registry: Arc<ForwardRegistry>,
        limits: ForwardRuntimeLimits,
    ) -> Self {
        Self {
            handle,
            shutdown,
            connection_id,
            broker_id,
            ownership,
            registry,
            connect_timeout: limits.connect_timeout,
            max_active_tcp_streams: limits.max_active_tcp_streams.max(1),
            max_udp_peers: limits.max_udp_peers.max(1),
        }
    }

    pub(crate) async fn register(
        self: &Arc<Self>,
        registration: ForwardRegister,
    ) -> Result<Option<String>, DomainError> {
        let prepare = prepare_listener(registration.clone());
        self.register_with(registration, prepare).await
    }

    async fn register_with<F>(
        self: &Arc<Self>,
        registration: ForwardRegister,
        prepare: F,
    ) -> Result<Option<String>, DomainError>
    where
        F: Future<Output = Result<PreparedListener, DomainError>> + Send + 'static,
    {
        let key = (
            self.broker_id.clone(),
            registration.forward_id.clone(),
            registration.role == ForwardRole::Connect,
        );
        let mut prepare = Some(prepare);
        loop {
            let mut entries = self.registry.entries.lock().await;
            if self.shutdown.is_cancelled() {
                return Err(cancelled_registration());
            }
            if let Some(entry) = entries.get(&key).cloned() {
                if entry.role != registration.role
                    || entry.protocol != registration.protocol
                    || entry.connect_endpoint != registration.connect_endpoint
                {
                    return Err(DomainError::new(
                        RpcErrorCode::ForwardAlreadyAttached,
                        "forward role is already registered with different settings",
                    ));
                }
                let notified = entry.changed.notified();
                tokio::pin!(notified);
                notified.as_mut().enable();
                let existing = {
                    let mut state = entry.state();
                    match &mut *state {
                        ForwardState::Open(open) => {
                            let listener_stopped = open.listener.is_some()
                                && open.task.as_ref().is_none_or(|task| task.is_finished());
                            if open.connection_id != self.connection_id
                                || open.detached_at.is_some()
                                || listener_stopped
                            {
                                open.cancel.cancel();
                                if let Some(task) = open.task.take() {
                                    self.registry.spawn_job(async move {
                                        let _ = task.await;
                                    });
                                }
                                open.connection_id = self.connection_id.clone();
                                open.detached_at = None;
                                open.cancel = self.shutdown.child_token();
                                open.task = open.listener.as_ref().map(|listener| {
                                    spawn_listener_task(
                                        self.handle.clone(),
                                        registration.forward_id.clone(),
                                        listener,
                                        entry.active_tcp_streams.clone(),
                                        open.cancel.clone(),
                                        self.max_active_tcp_streams,
                                    )
                                });
                            }
                            Some(open.bound_endpoint.clone())
                        }
                        ForwardState::Opening(_) | ForwardState::Closing { .. } => None,
                    }
                };
                drop(entries);
                if let Some(endpoint) = existing {
                    return Ok(endpoint);
                }
                tokio::select! {
                    _ = self.shutdown.cancelled() => return Err(cancelled_registration()),
                    _ = notified => {},
                }
                continue;
            }
            self.ownership.reserve_forward(&self.broker_id)?;
            let pending = Arc::new(PreparingForward {
                connection_id: self.connection_id.clone(),
                cancel: self.shutdown.child_token(),
                accepted: CancellationToken::new(),
                prepared: StdMutex::new(None),
            });
            let entry = Arc::new(RetainedForward {
                broker_id: self.broker_id.clone(),
                forward_id: registration.forward_id.clone(),
                role: registration.role,
                protocol: registration.protocol,
                connect_endpoint: registration.connect_endpoint.clone(),
                active_tcp_streams: Arc::new(AtomicUsize::new(0)),
                state: StdMutex::new(ForwardState::Opening(pending.clone())),
                changed: Notify::new(),
                closed: CancellationToken::new(),
                reservation: StdMutex::new(Some(ForwardReservation {
                    ownership: self.ownership.clone(),
                    broker_id: self.broker_id.clone(),
                })),
            });
            entries.insert(key.clone(), entry.clone());
            let mut interest = RegistrationInterest {
                cancel: pending.cancel.clone(),
                accepted: false,
            };
            let registry = self.registry.clone();
            let owner_entry = entry.clone();
            let owner_pending = pending.clone();
            let prepare = prepare.take().expect("one preparation per registration");
            self.registry.spawn_job(async move {
                let prepared = tokio::select! {
                    _ = owner_pending.cancel.cancelled() => Err(cancelled_registration()),
                    prepared = prepare => prepared,
                };
                let mut prepared = Some(prepared);
                {
                    let entries = registry.entries.lock().await;
                    let state = owner_entry.state();
                    let current_record = entries
                        .get(&owner_entry.key())
                        .is_some_and(|current| Arc::ptr_eq(current, &owner_entry));
                    let current_prepare = matches!(
                        &*state,
                        ForwardState::Opening(current) if Arc::ptr_eq(current, &owner_pending)
                    );
                    if current_record && current_prepare && !owner_pending.cancel.is_cancelled() {
                        *owner_pending
                            .prepared
                            .lock()
                            .unwrap_or_else(|poison| poison.into_inner()) = prepared.take();
                    }
                }
                drop(prepared);
                owner_entry.changed.notify_waiters();
                loop {
                    let notified = owner_entry.changed.notified();
                    tokio::pin!(notified);
                    notified.as_mut().enable();
                    if owner_pending.accepted.is_cancelled() {
                        return;
                    }
                    if owner_pending.cancel.is_cancelled() {
                        break;
                    }
                    tokio::select! {
                        _ = owner_pending.cancel.cancelled() => break,
                        _ = notified => {}
                    }
                }
                // Remove may follow acceptance before this job is polled.
                // The accepted listener's close job then owns final cleanup.
                if owner_pending.accepted.is_cancelled() {
                    return;
                }
                owner_pending
                    .prepared
                    .lock()
                    .unwrap_or_else(|poison| poison.into_inner())
                    .take();
                registry.finish(&owner_entry).await;
            });
            drop(entries);
            loop {
                let notified = entry.changed.notified();
                tokio::pin!(notified);
                notified.as_mut().enable();
                {
                    let entries = self.registry.entries.lock().await;
                    if pending.cancel.is_cancelled() {
                        return Err(cancelled_registration());
                    }
                    let mut state = entry.state();
                    if !entries
                        .get(&key)
                        .is_some_and(|current| Arc::ptr_eq(current, &entry))
                        || !matches!(&*state, ForwardState::Opening(current) if Arc::ptr_eq(current, &pending))
                    {
                        return Err(cancelled_registration());
                    }
                    let prepared = pending
                        .prepared
                        .lock()
                        .unwrap_or_else(|poison| poison.into_inner())
                        .take();
                    if let Some(prepared) = prepared {
                        let (bound_endpoint, listener) = prepared?;
                        let cancel = pending.cancel.clone();
                        let task = listener.as_ref().map(|listener| {
                            spawn_listener_task(
                                self.handle.clone(),
                                registration.forward_id.clone(),
                                listener,
                                entry.active_tcp_streams.clone(),
                                cancel.clone(),
                                self.max_active_tcp_streams,
                            )
                        });
                        *state = ForwardState::Open(OpenForward {
                            connection_id: self.connection_id.clone(),
                            bound_endpoint: bound_endpoint.clone(),
                            listener,
                            cancel,
                            task,
                            detached_at: None,
                        });
                        interest.accepted = true;
                        pending.accepted.cancel();
                        entry.changed.notify_waiters();
                        return Ok(bound_endpoint);
                    }
                    drop(state);
                    drop(entries);
                }
                tokio::select! { _ = pending.cancel.cancelled() => return Err(cancelled_registration()), _ = notified => {} }
            }
        }
    }

    pub(crate) async fn remove(self: &Arc<Self>, forward_id: &str) {
        let closing = {
            let entries = self.registry.entries.lock().await;
            let mut closing = Vec::new();
            for ((broker, id, _), entry) in entries.iter() {
                if broker != &self.broker_id || id != forward_id {
                    continue;
                }
                let mut state = entry.state();
                let connection_id = match &*state {
                    ForwardState::Opening(pending)
                        if pending.connection_id == self.connection_id =>
                    {
                        pending.connection_id.clone()
                    }
                    ForwardState::Open(open)
                        if open.detached_at.is_some()
                            || open.connection_id == self.connection_id =>
                    {
                        open.connection_id.clone()
                    }
                    ForwardState::Closing { connection_id } => connection_id.clone(),
                    _ => continue,
                };
                match std::mem::replace(&mut *state, ForwardState::Closing { connection_id }) {
                    ForwardState::Opening(pending) => pending.cancel.cancel(),
                    ForwardState::Open(open) => self.registry.close_open(entry.clone(), open),
                    ForwardState::Closing { .. } => {}
                }
                entry.changed.notify_waiters();
                closing.push(entry.clone());
            }
            closing
        };
        futures_util::future::join_all(closing.iter().map(|entry| entry.closed.cancelled())).await;
    }

    /// A real transport loss retains accepted listeners for reconnect. Pending
    /// registrations were never accepted and are cancelled instead.
    pub(crate) async fn release_all(&self) {
        let entries = self.registry.entries.lock().await;
        let now = std::time::Instant::now();
        for entry in entries.values() {
            if entry.broker_id != self.broker_id {
                continue;
            }
            let mut state = entry.state();
            match &mut *state {
                ForwardState::Opening(pending) if pending.connection_id == self.connection_id => {
                    pending.cancel.cancel();
                    *state = ForwardState::Closing {
                        connection_id: self.connection_id.clone(),
                    };
                    entry.changed.notify_waiters();
                }
                ForwardState::Open(open) if open.connection_id == self.connection_id => {
                    open.cancel.cancel();
                    if let Some(task) = open.task.take() {
                        self.registry.spawn_job(async move {
                            let _ = task.await;
                        });
                    }
                    open.detached_at = Some(now);
                }
                _ => {}
            }
        }
    }

    pub(crate) async fn handle_dial(&self, mut stream: MuxStream, dial: ForwardDial) {
        let entry = {
            let entries = self.registry.entries.lock().await;
            entries
                .get(&(self.broker_id.clone(), dial.forward_id.clone(), true))
                .and_then(|entry| {
                    let state = entry.state();
                    match &*state {
                        ForwardState::Open(open)
                            if open.detached_at.is_none()
                                && open.connection_id == self.connection_id =>
                        {
                            Some((
                                entry.role,
                                entry.protocol,
                                entry.connect_endpoint.clone(),
                                entry.active_tcp_streams.clone(),
                                open.cancel.clone(),
                            ))
                        }
                        _ => None,
                    }
                })
        };
        let Some((role, protocol, connect_endpoint, active_tcp_streams, cancel)) = entry else {
            tracing::warn!(forward_id = %dial.forward_id, "forward dial for an unknown forward");
            return;
        };
        if role != ForwardRole::Connect {
            tracing::warn!(forward_id = %dial.forward_id, "listen side received ForwardDial");
            return;
        }
        match protocol {
            ForwardProtocol::Tcp => {
                let mut current = active_tcp_streams.load(Ordering::Acquire);
                loop {
                    if current >= self.max_active_tcp_streams {
                        tracing::debug!(
                            forward_id = %dial.forward_id,
                            limit = self.max_active_tcp_streams,
                            "TCP forward dial rejected at the daemon stream limit"
                        );
                        return;
                    }
                    match active_tcp_streams.compare_exchange_weak(
                        current,
                        current + 1,
                        Ordering::AcqRel,
                        Ordering::Acquire,
                    ) {
                        Ok(_) => break,
                        Err(observed) => current = observed,
                    }
                }
                let _active = ActiveTcpGuard(active_tcp_streams);
                if let Err(error) =
                    relay_tcp_connect(&mut stream, &connect_endpoint, cancel, self.connect_timeout)
                        .await
                {
                    log_relay_error(&dial.forward_id, "TCP", &error);
                }
            }
            ForwardProtocol::Udp => {
                if let Err(error) =
                    relay_udp_connect(stream, &connect_endpoint, self.max_udp_peers, cancel).await
                {
                    log_relay_error(&dial.forward_id, "UDP", &error);
                }
            }
        }
    }
}

fn cancelled_registration() -> DomainError {
    DomainError::new(
        RpcErrorCode::RequestTimeout,
        "forward registration was cancelled",
    )
}

async fn prepare_listener(registration: ForwardRegister) -> Result<PreparedListener, DomainError> {
    match (registration.role, registration.protocol) {
        (ForwardRole::Listen, ForwardProtocol::Tcp) => {
            let listener = Arc::new(bind_tcp(&registration.listen_endpoint).await?);
            let endpoint = listener
                .local_addr()
                .map_err(|error| system_error::bind_error(&registration.listen_endpoint, &error))?
                .to_string();
            Ok((Some(endpoint), Some(RetainedListener::Tcp(listener))))
        }
        (ForwardRole::Listen, ForwardProtocol::Udp) => {
            let socket = Arc::new(bind_udp(&registration.listen_endpoint).await?);
            let endpoint = socket
                .local_addr()
                .map_err(|error| system_error::bind_error(&registration.listen_endpoint, &error))?
                .to_string();
            Ok((Some(endpoint), Some(RetainedListener::Udp(socket))))
        }
        (ForwardRole::Connect, _) => Ok((None, None)),
    }
}

fn spawn_listener_task(
    handle: Arc<MuxHandle>,
    forward_id: String,
    listener: &RetainedListener,
    active_tcp_streams: Arc<AtomicUsize>,
    cancel: CancellationToken,
    max_active_tcp_streams: usize,
) -> JoinHandle<()> {
    match listener {
        RetainedListener::Tcp(listener) => {
            let listener = listener.clone();
            tokio::spawn(async move {
                run_tcp_listener(
                    handle,
                    forward_id,
                    listener,
                    active_tcp_streams,
                    cancel,
                    max_active_tcp_streams,
                )
                .await;
            })
        }
        RetainedListener::Udp(socket) => {
            let socket = socket.clone();
            tokio::spawn(async move {
                run_udp_listener(handle, forward_id, socket, cancel).await;
            })
        }
    }
}

struct ActiveTcpGuard(Arc<AtomicUsize>);

impl Drop for ActiveTcpGuard {
    fn drop(&mut self) {
        self.0.fetch_sub(1, Ordering::AcqRel);
    }
}

async fn run_tcp_listener(
    handle: Arc<MuxHandle>,
    forward_id: String,
    listener: Arc<TcpListener>,
    active_streams: Arc<AtomicUsize>,
    cancel: CancellationToken,
    max_active_tcp_streams: usize,
) {
    let listen_endpoint = listener
        .local_addr()
        .map(|address| address.to_string())
        .unwrap_or_else(|_| "listener".to_string());
    let stream_sequence = AtomicU64::new(1);
    let mut relays = JoinSet::new();
    loop {
        let accepted = tokio::select! {
            _ = cancel.cancelled() => break,
            _ = relays.join_next(), if !relays.is_empty() => continue,
            accepted = listener.accept() => accepted,
        };
        let (socket, peer) = match accepted {
            Ok(accepted) => accepted,
            Err(error) => {
                let domain = system_error::accept_error(&listen_endpoint, &error);
                tracing::debug!(
                    forward_id = %forward_id,
                    kind = %domain.kind.as_str(),
                    details = ?domain.details,
                    message = %domain.message,
                    "TCP forward accept failed"
                );
                continue;
            }
        };
        if active_streams.load(Ordering::Acquire) >= max_active_tcp_streams {
            tracing::debug!(
                forward_id = %forward_id,
                limit = max_active_tcp_streams,
                "TCP forward stream rejected at the daemon stream limit"
            );
            drop(socket);
            continue;
        }
        active_streams.fetch_add(1, Ordering::AcqRel);
        let active_guard = ActiveTcpGuard(active_streams.clone());
        let opened = tokio::select! {
            _ = cancel.cancelled() => break,
            opened = handle.open_stream() => opened,
        };
        let mut stream = match opened {
            Ok(stream) => stream,
            Err(error) => {
                tracing::debug!(forward_id = %forward_id, %error, "forward stream open failed");
                continue;
            }
        };
        let sequence = stream_sequence.fetch_add(1, Ordering::Relaxed);
        let accept = ForwardAccept {
            forward_id: forward_id.clone(),
            stream_seq: sequence,
            peer: peer.to_string(),
        };
        let written = tokio::select! {
            _ = cancel.cancelled() => break,
            written = write_json(&mut stream, MessageKind::ForwardAccept, &accept) => written,
        };
        if let Err(error) = written {
            tracing::debug!(forward_id = %forward_id, %error, "forward accept preface failed");
            continue;
        }
        let relay_cancel = cancel.clone();
        relays.spawn(async move {
            let _active = active_guard;
            let mut socket = socket;
            let result = tokio::select! {
                _ = relay_cancel.cancelled() => return,
                result = tokio::io::copy_bidirectional(&mut stream, &mut socket) => result,
            };
            if let Err(error) = result {
                let domain = system_error::read_error(&peer.to_string(), &error);
                tracing::debug!(
                    kind = %domain.kind.as_str(),
                    details = ?domain.details,
                    message = %domain.message,
                    "TCP forward relay failed"
                );
            }
        });
    }
    relays.abort_all();
    while relays.join_next().await.is_some() {}
}

async fn relay_tcp_connect(
    stream: &mut MuxStream,
    connect_endpoint: &str,
    cancel: CancellationToken,
    connect_timeout: std::time::Duration,
) -> anyhow::Result<()> {
    let mut socket = tokio::select! {
        _ = cancel.cancelled() => return Ok(()),
        socket = tokio::time::timeout(connect_timeout, TcpStream::connect(connect_endpoint)) => {
            match socket {
                Ok(socket) => socket.map_err(|error| {
                    anyhow::Error::new(system_error::connect_error(connect_endpoint, &error))
                })?,
                Err(_) => {
                    return Err(anyhow::Error::new(system_error::connect_error(
                        connect_endpoint,
                        &std::io::Error::new(std::io::ErrorKind::TimedOut, "connect timed out"),
                    )));
                }
            }
        }
    };
    socket.set_nodelay(true).map_err(|error| {
        anyhow::Error::new(system_error::connect_error(connect_endpoint, &error))
    })?;
    tokio::select! {
        _ = cancel.cancelled() => Ok(()),
        result = tokio::io::copy_bidirectional(stream, &mut socket) => {
            result.map_err(|error| {
                anyhow::Error::new(system_error::read_error(connect_endpoint, &error))
            })?;
            Ok(())
        }
    }
}

async fn run_udp_listener(
    handle: Arc<MuxHandle>,
    forward_id: String,
    socket: Arc<UdpSocket>,
    cancel: CancellationToken,
) {
    let mut stream = match handle.open_stream().await {
        Ok(stream) => stream,
        Err(error) => {
            tracing::debug!(forward_id = %forward_id, %error, "UDP forward stream open failed");
            return;
        }
    };
    if let Err(error) = write_json(
        &mut stream,
        MessageKind::ForwardAccept,
        &ForwardAccept {
            forward_id: forward_id.clone(),
            stream_seq: 0,
            peer: String::new(),
        },
    )
    .await
    {
        tracing::debug!(forward_id = %forward_id, %error, "UDP forward preface failed");
        return;
    }
    let (mut reader, mut writer) = stream.into_split();
    let read_cancel = cancel.clone();
    let read_socket = socket.clone();
    let mut read_task = tokio::spawn(async move {
        let mut pending_header = None;
        loop {
            let frame = tokio::select! {
                _ = read_cancel.cancelled() => break,
                frame = read_frame(&mut reader) => frame,
            };
            let Ok((kind, body)) = frame else {
                break;
            };
            let datagram = match decode_datagram_frame(&mut pending_header, kind, body) {
                Ok(datagram) => datagram,
                Err(_) => break,
            };
            if let Some((peer, body)) = datagram {
                let Ok(peer) = peer.parse::<SocketAddr>() else {
                    break;
                };
                if let Err(error) = read_socket.send_to(&body, peer).await {
                    let domain = system_error::write_error(&peer.to_string(), &error);
                    tracing::debug!(kind = %domain.kind.as_str(), details = ?domain.details,
                        message = %domain.message, "UDP forward send failed");
                    break;
                }
            }
        }
    });
    let write_cancel = cancel.clone();
    let mut write_task = tokio::spawn(async move {
        let mut buffer = vec![0u8; 65_536];
        loop {
            let received = tokio::select! {
                _ = write_cancel.cancelled() => break,
                received = socket.recv_from(&mut buffer) => received,
            };
            let (length, peer) = match received {
                Ok(received) => received,
                Err(error) => {
                    let domain = system_error::read_error("udp listener", &error);
                    tracing::debug!(
                        kind = %domain.kind.as_str(),
                        details = ?domain.details,
                        message = %domain.message,
                        "UDP forward read failed"
                    );
                    break;
                }
            };
            if write_json(
                &mut writer,
                MessageKind::DatagramHeader,
                &DatagramHeader {
                    peer: peer.to_string(),
                    length: length as u32,
                },
            )
            .await
            .is_err()
            {
                break;
            }
            if write_frame(&mut writer, MessageKind::RawData, &buffer[..length])
                .await
                .is_err()
            {
                break;
            }
        }
    });
    tokio::select! {
        _ = cancel.cancelled() => {}
        _ = &mut read_task => {}
        _ = &mut write_task => {}
    }
    read_task.abort();
    write_task.abort();
}

async fn relay_udp_connect(
    stream: MuxStream,
    connect_endpoint: &str,
    max_udp_peers: usize,
    cancel: CancellationToken,
) -> anyhow::Result<()> {
    let destination = resolve_endpoint(connect_endpoint).await?;
    let (mut reader, mut writer) = stream.into_split();
    let (reply_tx, mut reply_rx) = tokio::sync::mpsc::channel::<(String, Vec<u8>)>(256);
    let writer_task = tokio::spawn(async move {
        while let Some((peer, bytes)) = reply_rx.recv().await {
            if write_json(
                &mut writer,
                MessageKind::DatagramHeader,
                &DatagramHeader {
                    peer,
                    length: bytes.len() as u32,
                },
            )
            .await
            .is_err()
            {
                break;
            }
            if write_frame(&mut writer, MessageKind::RawData, &bytes)
                .await
                .is_err()
            {
                break;
            }
        }
    });

    let mut peers: HashMap<
        String,
        (
            Arc<UdpSocket>,
            CancellationToken,
            tokio::task::JoinHandle<()>,
        ),
    > = HashMap::new();
    let mut pending_header = None;
    loop {
        let frame = tokio::select! {
            _ = cancel.cancelled() => break,
            frame = read_frame(&mut reader) => frame,
        };
        let (kind, body) = match frame {
            Ok(frame) => frame,
            Err(_) => break,
        };
        let datagram = match decode_datagram_frame(&mut pending_header, kind, body) {
            Ok(datagram) => datagram,
            Err(_) => break,
        };
        if let Some((peer, body)) = datagram {
            let socket = match peers.get(&peer) {
                Some((socket, _, _)) => socket.clone(),
                None => {
                    if peers.len() >= max_udp_peers {
                        tracing::debug!(
                            peer = %peer,
                            limit = max_udp_peers,
                            "UDP forward peer rejected at the daemon peer limit"
                        );
                        continue;
                    }
                    let family = if destination.is_ipv6() {
                        "[::]:0"
                    } else {
                        "0.0.0.0:0"
                    };
                    let socket = Arc::new(UdpSocket::bind(family).await.map_err(|error| {
                        anyhow::Error::new(system_error::bind_error(family, &error))
                    })?);
                    let reply_tx = reply_tx.clone();
                    let peer_for_reply = peer.clone();
                    let socket_for_read = socket.clone();
                    let read_cancel = cancel.child_token();
                    let peer_cancel = read_cancel.clone();
                    let task = tokio::spawn(async move {
                        let mut buffer = vec![0u8; 65_536];
                        loop {
                            let received = tokio::select! {
                                _ = read_cancel.cancelled() => break,
                                received = socket_for_read.recv_from(&mut buffer) => received,
                            };
                            let (length, _) = match received {
                                Ok(received) => received,
                                Err(error) => {
                                    let domain = system_error::read_error(&peer_for_reply, &error);
                                    tracing::debug!(
                                        kind = %domain.kind.as_str(),
                                        details = ?domain.details,
                                        message = %domain.message,
                                        "UDP forward peer read failed"
                                    );
                                    break;
                                }
                            };
                            if reply_tx
                                .send((peer_for_reply.clone(), buffer[..length].to_vec()))
                                .await
                                .is_err()
                            {
                                break;
                            }
                        }
                    });
                    peers.insert(peer.clone(), (socket.clone(), peer_cancel, task));
                    socket
                }
            };
            if let Err(error) = socket.send_to(&body, destination).await {
                let domain = system_error::write_error(&destination.to_string(), &error);
                tracing::debug!(
                    kind = %domain.kind.as_str(),
                    details = ?domain.details,
                    message = %domain.message,
                    "UDP forward send failed"
                );
                continue;
            }
        }
    }
    writer_task.abort();
    for (_, peer_cancel, task) in peers.into_values() {
        peer_cancel.cancel();
        task.abort();
    }
    Ok(())
}

/// Headers and payloads form one datagram; a new header cannot replace an
/// unfinished datagram, and incomplete payloads never reach a UDP socket.
fn decode_datagram_frame(
    pending: &mut Option<DatagramHeader>,
    kind: MessageKind,
    body: Vec<u8>,
) -> Result<Option<(String, Vec<u8>)>, ()> {
    match kind {
        MessageKind::DatagramHeader if pending.is_none() => {
            let header: DatagramHeader = serde_json::from_slice(&body).map_err(|_| ())?;
            if header.length > 65_536 {
                return Err(());
            }
            *pending = Some(header);
            Ok(None)
        }
        MessageKind::RawData => {
            let header = pending.take().ok_or(())?;
            if header.length as usize != body.len() {
                return Err(());
            }
            Ok(Some((header.peer, body)))
        }
        _ => Err(()),
    }
}

fn log_relay_error(forward_id: &str, protocol: &str, error: &anyhow::Error) {
    if let Some(domain) = error.downcast_ref::<DomainError>() {
        tracing::debug!(
            forward_id = %forward_id,
            protocol = %protocol,
            kind = %domain.kind.as_str(),
            details = ?domain.details,
            message = %domain.message,
            "forward relay ended"
        );
    } else {
        tracing::debug!(
            forward_id = %forward_id,
            protocol = %protocol,
            %error,
            "forward relay ended"
        );
    }
}

async fn bind_tcp(endpoint: &str) -> Result<TcpListener, DomainError> {
    let address = resolve_endpoint(endpoint).await?;
    TcpListener::bind(address)
        .await
        .map_err(|error| system_error::bind_error(endpoint, &error))
}

async fn bind_udp(endpoint: &str) -> Result<UdpSocket, DomainError> {
    let address = resolve_endpoint(endpoint).await?;
    UdpSocket::bind(address)
        .await
        .map_err(|error| system_error::bind_error(endpoint, &error))
}

async fn resolve_endpoint(endpoint: &str) -> Result<SocketAddr, DomainError> {
    lookup_host(endpoint)
        .await
        .map_err(|error| system_error::resolve_error(endpoint, &error))?
        .next()
        .ok_or_else(|| system_error::no_addresses_error(endpoint))
}

#[cfg(test)]
mod lifecycle_tests {
    use super::*;
    use crate::ownership::{Ownership, OwnershipLimits};
    use std::time::Duration;
    use tokio::sync::oneshot;

    fn manager(limit: usize) -> Arc<ForwardManager> {
        let ownership = Ownership::new(OwnershipLimits {
            max_forward_streams_per_broker: limit,
            ..OwnershipLimits::default()
        });
        let registry = ForwardRegistry::new(ownership.clone(), Duration::from_secs(10));
        let (socket, _peer) = tokio::io::duplex(1024);
        let (handle, _inbound, _state) =
            remote_exec_mux::start_server(Box::new(socket), Default::default());
        Arc::new(ForwardManager::new(
            Arc::new(handle),
            CancellationToken::new(),
            "connection-test".to_string(),
            "broker-test".to_string(),
            ownership,
            registry,
            ForwardRuntimeLimits {
                connect_timeout: Duration::from_secs(1),
                max_active_tcp_streams: 8,
                max_udp_peers: 8,
            },
        ))
    }

    fn registration(id: &str, role: ForwardRole) -> ForwardRegister {
        ForwardRegister {
            forward_id: id.to_string(),
            role,
            protocol: ForwardProtocol::Tcp,
            listen_endpoint: "127.0.0.1:0".to_string(),
            connect_endpoint: "127.0.0.1:10001".to_string(),
        }
    }

    async fn record(manager: &ForwardManager, id: &str, role: ForwardRole) -> Arc<RetainedForward> {
        manager
            .registry
            .entries
            .lock()
            .await
            .get(&(
                manager.broker_id.clone(),
                id.to_string(),
                role == ForwardRole::Connect,
            ))
            .unwrap()
            .clone()
    }

    #[tokio::test]
    async fn slow_prepare_does_not_hold_registry_or_block_other_registration() {
        let manager = manager(2);
        let (started_tx, started_rx) = oneshot::channel();
        let (release_tx, release_rx) = oneshot::channel();
        let slow = tokio::spawn({
            let manager = manager.clone();
            async move {
                manager
                    .register_with(registration("slow", ForwardRole::Listen), async {
                        let _ = started_tx.send(());
                        let _ = release_rx.await;
                        Ok((None, None))
                    })
                    .await
            }
        });
        started_rx.await.unwrap();
        tokio::time::timeout(
            Duration::from_millis(200),
            manager.register(registration("healthy", ForwardRole::Connect)),
        )
        .await
        .expect("registry lock must not wait for slow DNS/bind")
        .unwrap();
        release_tx.send(()).unwrap();
        slow.await.unwrap().unwrap();
        manager.remove("slow").await;
        manager.remove("healthy").await;
    }

    #[tokio::test]
    async fn dropping_register_waiter_cancels_preparation_and_returns_quota() {
        let manager = manager(1);
        let (started_tx, started_rx) = oneshot::channel();
        let slow = tokio::spawn({
            let manager = manager.clone();
            async move {
                manager
                    .register_with(registration("cancelled", ForwardRole::Listen), async {
                        let _ = started_tx.send(());
                        std::future::pending::<Result<PreparedListener, DomainError>>().await
                    })
                    .await
            }
        });
        started_rx.await.unwrap();
        let entry = record(&manager, "cancelled", ForwardRole::Listen).await;
        slow.abort();
        assert!(slow.await.unwrap_err().is_cancelled());
        tokio::time::timeout(Duration::from_secs(1), entry.closed.cancelled())
            .await
            .unwrap();
        assert!(manager.registry.entries.lock().await.is_empty());
        manager
            .register(registration("next", ForwardRole::Connect))
            .await
            .unwrap();
        manager.remove("next").await;
    }

    #[tokio::test]
    async fn remove_during_prepare_prevents_late_listener_installation() {
        let manager = manager(1);
        let (started_tx, started_rx) = oneshot::channel();
        let (release_tx, release_rx) = oneshot::channel();
        let listener = Arc::new(TcpListener::bind("127.0.0.1:0").await.unwrap());
        let address = listener.local_addr().unwrap();
        let weak_listener = Arc::downgrade(&listener);
        let pending = tokio::spawn({
            let manager = manager.clone();
            async move {
                manager
                    .register_with(registration("removed", ForwardRole::Listen), async move {
                        let _ = started_tx.send(());
                        let _ = release_rx.await;
                        Ok((
                            Some(address.to_string()),
                            Some(RetainedListener::Tcp(listener)),
                        ))
                    })
                    .await
            }
        });
        started_rx.await.unwrap();
        let entry = record(&manager, "removed", ForwardRole::Listen).await;
        // Remove cancels the accepted prepare operation; its owned socket is
        // released before the deletion can report success.
        tokio::time::timeout(Duration::from_secs(1), manager.remove("removed"))
            .await
            .unwrap();
        assert!(entry.closed.is_cancelled());
        assert!(weak_listener.upgrade().is_none());
        assert!(release_tx.send(()).is_err());
        assert!(pending.await.unwrap().is_err());
        TcpListener::bind(address).await.unwrap();
    }

    #[tokio::test]
    async fn failed_prepare_preserves_original_error_and_releases_slot() {
        let manager = manager(1);
        let error = manager
            .register_with(registration("bad", ForwardRole::Listen), async {
                Err(DomainError::new(
                    RpcErrorCode::PortInUse,
                    "test bind conflict",
                ))
            })
            .await
            .unwrap_err();
        assert_eq!(error.code.as_str(), RpcErrorCode::PortInUse.wire_value());
        let entry = manager
            .registry
            .entries
            .lock()
            .await
            .values()
            .next()
            .cloned();
        if let Some(entry) = entry {
            tokio::time::timeout(Duration::from_secs(1), entry.closed.cancelled())
                .await
                .unwrap();
        }
        manager
            .register(registration("next", ForwardRole::Connect))
            .await
            .unwrap();
        manager.remove("next").await;
    }

    #[tokio::test]
    async fn accepted_prepare_cannot_release_quota_ahead_of_actual_close() {
        let manager = manager(1);
        manager
            .register(registration("accepted", ForwardRole::Connect))
            .await
            .unwrap();
        let entry = record(&manager, "accepted", ForwardRole::Connect).await;
        let (stopping_tx, stopping_rx) = oneshot::channel();
        let (release_tx, release_rx) = oneshot::channel();
        {
            let mut state = entry.state();
            let ForwardState::Open(open) = &mut *state else {
                panic!("accepted record must be open");
            };
            open.task = Some(tokio::spawn(async move {
                let _ = stopping_tx.send(());
                let _ = release_rx.await;
            }));
        }
        let removing = tokio::spawn({
            let manager = manager.clone();
            async move { manager.remove("accepted").await }
        });
        stopping_rx.await.unwrap();
        tokio::task::yield_now().await;
        assert!(!entry.closed.is_cancelled());
        assert!(
            manager
                .register(registration("too-early", ForwardRole::Connect))
                .await
                .is_err()
        );
        release_tx.send(()).unwrap();
        removing.await.unwrap();
        manager
            .register(registration("next", ForwardRole::Connect))
            .await
            .unwrap();
        manager.remove("next").await;
    }

    #[tokio::test]
    async fn fenced_manager_cannot_reattach_a_replacement_connections_forward() {
        let old = manager(1);
        old.register(registration("retained", ForwardRole::Connect))
            .await
            .unwrap();
        old.shutdown.cancel();
        old.release_all().await;
        let replacement = Arc::new(ForwardManager::new(
            old.handle.clone(),
            CancellationToken::new(),
            "replacement-connection".to_string(),
            old.broker_id.clone(),
            old.ownership.clone(),
            old.registry.clone(),
            ForwardRuntimeLimits {
                connect_timeout: Duration::from_secs(1),
                max_active_tcp_streams: 8,
                max_udp_peers: 8,
            },
        ));
        replacement
            .register(registration("retained", ForwardRole::Connect))
            .await
            .unwrap();
        assert!(
            old.register(registration("retained", ForwardRole::Connect))
                .await
                .is_err()
        );
        assert!(
            old.register(registration("late-new", ForwardRole::Connect))
                .await
                .is_err()
        );
        let entry = record(&replacement, "retained", ForwardRole::Connect).await;
        {
            let state = entry.state();
            let ForwardState::Open(open) = &*state else {
                panic!("replacement registration must stay open");
            };
            assert_eq!(open.connection_id, "replacement-connection");
            assert!(!open.cancel.is_cancelled());
        }
        replacement.remove("retained").await;
    }
}

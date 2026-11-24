//! Daemon-side yamux forwarding.

use anyhow::Context as _;
use futures_util::FutureExt;
use remote_exec_proto::generated::messages::message as msg;
use remote_exec_proto::message_codec;
use remote_exec_util::reconnect_log::ReconnectLog;
use std::collections::{HashMap, VecDeque};
use std::future::Future;
use std::net::SocketAddr;
use std::panic::AssertUnwindSafe;
use std::sync::atomic::{AtomicU64, AtomicUsize, Ordering};
use std::sync::{Arc, Mutex as StdMutex};
use std::task::{Context, Poll};

#[cfg(test)]
use remote_exec_mux::read_frame;
use remote_exec_mux::{FrameRead, FrameWrite, MuxHandle, MuxStream, write_message};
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
    protocol_minor: u16,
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
    detached_retention: std::time::Duration,
    jobs: StdMutex<JoinSet<()>>,
    maintenance_changed: Arc<Notify>,
}

impl Drop for ForwardRegistry {
    fn drop(&mut self) {
        self.maintenance_changed.notify_one();
    }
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
    diagnostics: Arc<RelayDiagnostics>,
}

struct RelayDiagnostics {
    forward_id: String,
    role: ForwardRole,
    failures: StdMutex<ReconnectLog>,
}

impl RelayDiagnostics {
    fn new(forward_id: String, role: ForwardRole) -> Self {
        Self {
            forward_id,
            role,
            failures: StdMutex::new(ReconnectLog::new(1)),
        }
    }

    fn connected(&self) {
        let recovery = self
            .failures
            .lock()
            .unwrap_or_else(|p| p.into_inner())
            .connected(0);
        if recovery.recovered {
            tracing::info!(forward_id = %self.forward_id, role = ?self.role,
                suppressed_attempts = recovery.suppressed_attempts, "forward destination recovered");
        }
    }

    fn failed(&self, protocol: &str, error: &anyhow::Error) {
        let domain = error.downcast_ref::<DomainError>();
        let cause = format!("{error:#}");
        if routine_relay_end(error) {
            tracing::debug!(forward_id = %self.forward_id, role = ?self.role, %protocol, %cause,
                system = ?domain.and_then(|error| error.system.as_ref()), "forward relay ended");
            return;
        }
        if self
            .failures
            .lock()
            .unwrap_or_else(|p| p.into_inner())
            .failed(0, cause.clone(), false)
            .visible
        {
            tracing::warn!(forward_id = %self.forward_id, role = ?self.role, %protocol, %cause,
                code = ?domain.map(|error| error.code.as_str()),
                system = ?domain.and_then(|error| error.system.as_ref()), "forward relay failed");
        }
    }
}

fn routine_relay_end(error: &anyhow::Error) -> bool {
    if let Some(domain) = error.downcast_ref::<DomainError>() {
        // A reset during setup means traffic never reached an established relay.
        if matches!(
            RpcErrorCode::from_wire_value(domain.code.as_str()),
            Some(
                RpcErrorCode::PortConnectFailed
                    | RpcErrorCode::PortBindFailed
                    | RpcErrorCode::PortInUse
                    | RpcErrorCode::UnknownEndpoint
                    | RpcErrorCode::InvalidEndpoint
            )
        ) {
            return false;
        }
        return domain.system.as_ref().is_some_and(|system| {
            matches!(
                system.kind.as_str(),
                "connection_reset" | "connection_aborted" | "broken_pipe" | "not_connected"
            )
        });
    }
    if matches!(
        error.downcast_ref::<remote_exec_mux::FrameError>(),
        Some(remote_exec_mux::FrameError::Eof)
    ) {
        return true;
    }
    error
        .chain()
        .filter_map(|cause| cause.downcast_ref::<std::io::Error>())
        .any(|error| {
            matches!(
                error.kind(),
                std::io::ErrorKind::ConnectionReset
                    | std::io::ErrorKind::ConnectionAborted
                    | std::io::ErrorKind::BrokenPipe
                    | std::io::ErrorKind::NotConnected
            )
        })
}

fn observe_forward_task(forward_id: &str, task: &str, result: Result<(), tokio::task::JoinError>) {
    if let Err(error) = result {
        if !error.is_cancelled() {
            tracing::error!(%forward_id, %task, %error, "forward task panicked");
        }
    }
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
    resources: Arc<ForwardResources>,
    cancel: CancellationToken,
    detached_at: Option<std::time::Instant>,
}

impl OpenForward {
    fn is_attached_to(&self, connection_id: &str) -> bool {
        self.connection_id == connection_id
            && self.detached_at.is_none()
            && !self.cancel.is_cancelled()
    }
}

/// One role keeps its listener and every current/retiring worker until they
/// have actually stopped. Awaiting a worker never removes its join ownership.
struct ForwardResources {
    bound_endpoint: Option<String>,
    workers: Mutex<ForwardWorkers>,
}

struct ForwardWorkers {
    listener: Option<RetainedListener>,
    listener_task: Option<JoinHandle<()>>,
    children: JoinSet<()>,
}

impl ForwardWorkers {
    fn listener_stopped(&self) -> bool {
        self.listener.is_some()
            && self
                .listener_task
                .as_ref()
                .is_none_or(JoinHandle::is_finished)
    }

    async fn retire(&mut self, forward_id: &str) {
        if let Some(task) = self.listener_task.as_mut() {
            observe_forward_task(forward_id, "listener", task.await);
        }
        self.listener_task = None;
        while let Some(result) = self.children.join_next().await {
            observe_forward_task(forward_id, "relay", result);
        }
    }

    fn reap_children(&mut self, forward_id: &str) {
        while let Some(result) = self.children.try_join_next() {
            observe_forward_task(forward_id, "relay", result);
        }
    }
}

impl Drop for ForwardWorkers {
    fn drop(&mut self) {
        if let Some(task) = &self.listener_task {
            task.abort();
        }
        // JoinSet aborts its children if the enclosing daemon runtime is dropped.
    }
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
    pub(crate) fn new(detached_retention: std::time::Duration) -> Arc<Self> {
        let registry = Arc::new(Self {
            entries: Mutex::new(HashMap::new()),
            detached_retention,
            jobs: StdMutex::new(JoinSet::new()),
            maintenance_changed: Arc::new(Notify::new()),
        });
        if let Ok(handle) = tokio::runtime::Handle::try_current() {
            let weak = Arc::downgrade(&registry);
            let changed = registry.maintenance_changed.clone();
            handle.spawn(async move {
                loop {
                    let notified = changed.notified();
                    tokio::pin!(notified);
                    notified.as_mut().enable();
                    let Some(registry) = weak.upgrade() else {
                        break;
                    };
                    let deadline = registry.sweep_expired().await;
                    drop(registry);
                    // Poll the JoinSet itself: a notification sent from a job's
                    // final instruction can precede its actual task completion.
                    let completed = std::future::poll_fn(|cx| {
                        let Some(registry) = weak.upgrade() else {
                            return Poll::Ready(None);
                        };
                        let mut jobs = registry.jobs.lock().unwrap_or_else(|p| p.into_inner());
                        if jobs.is_empty() {
                            Poll::Pending
                        } else {
                            jobs.poll_join_next(cx)
                        }
                    });
                    tokio::select! {
                        _ = notified => {},
                        _ = async {
                            match deadline {
                                Some(deadline) => tokio::time::sleep_until(deadline.into()).await,
                                None => std::future::pending::<()>().await,
                            }
                        } => {},
                        result = completed => {
                            if let Some(Err(error)) = result {
                                observe_forward_task("registry", "lifecycle", Err(error));
                            }
                        }
                    }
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
            observe_forward_task("registry", "lifecycle", result);
        }
    }

    fn spawn_job(&self, future: impl Future<Output = ()> + Send + 'static) {
        self.reap_jobs();
        self.jobs
            .lock()
            .unwrap_or_else(|poison| poison.into_inner())
            .spawn(future);
        self.maintenance_changed.notify_one();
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
        self.maintenance_changed.notify_one();
    }

    fn close_open(self: &Arc<Self>, entry: Arc<RetainedForward>, open: OpenForward) {
        open.cancel.cancel();
        let registry = self.clone();
        self.spawn_job(async move {
            {
                let mut workers = open.resources.workers.lock().await;
                workers.retire(&entry.forward_id).await;
                workers.listener.take();
            }
            drop(open);
            registry.finish(&entry).await;
        });
    }

    pub(crate) async fn evict_owner(self: &Arc<Self>, owner_token: &str) {
        let closing = {
            let entries = self.entries.lock().await;
            let mut closing = Vec::new();
            for ((broker, _, _), entry) in entries.iter() {
                if broker != owner_token {
                    continue;
                }
                let mut state = entry.state();
                let connection_id = match &*state {
                    ForwardState::Opening(pending) => pending.connection_id.clone(),
                    ForwardState::Open(open) => open.connection_id.clone(),
                    ForwardState::Closing { connection_id } => connection_id.clone(),
                };
                match std::mem::replace(&mut *state, ForwardState::Closing { connection_id }) {
                    ForwardState::Opening(pending) => pending.cancel.cancel(),
                    ForwardState::Open(open) => self.close_open(entry.clone(), open),
                    ForwardState::Closing { .. } => {}
                }
                entry.changed.notify_waiters();
                closing.push(entry.clone());
            }
            closing
        };
        futures_util::future::join_all(closing.iter().map(|entry| entry.closed.cancelled())).await;
    }

    async fn sweep_expired(self: &Arc<Self>) -> Option<std::time::Instant> {
        let entries = self.entries.lock().await;
        let expired_at = std::time::Instant::now()
            .checked_sub(self.detached_retention)
            .unwrap_or_else(std::time::Instant::now);
        let mut next_deadline: Option<std::time::Instant> = None;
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
            } else if let ForwardState::Open(open) = &*state {
                if let Some(deadline) = open
                    .detached_at
                    .and_then(|at| at.checked_add(self.detached_retention))
                {
                    next_deadline = Some(next_deadline.map_or(deadline, |next| deadline.min(next)));
                }
            }
        }
        next_deadline
    }
}

impl ForwardManager {
    #[allow(
        clippy::too_many_arguments,
        reason = "the connection and its negotiated minor accompany owner and forward limits"
    )]
    pub(crate) fn new(
        handle: Arc<MuxHandle>,
        protocol_minor: u16,
        shutdown: CancellationToken,
        connection_id: String,
        broker_id: String,
        ownership: crate::ownership::Ownership,
        registry: Arc<ForwardRegistry>,
        limits: ForwardRuntimeLimits,
    ) -> Self {
        Self {
            handle,
            protocol_minor,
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
                let resources = match &*entry.state() {
                    ForwardState::Open(open) => Some(open.resources.clone()),
                    _ => None,
                };
                drop(entries);
                if let Some(resources) = resources {
                    // Adoption takes workers before registry/state. Keep this
                    // worker ownership through retirement, but release the
                    // registry/state locks before waiting for those workers.
                    let mut workers = tokio::select! {
                        _ = self.shutdown.cancelled() => return Err(cancelled_registration()),
                        workers = resources.workers.lock() => workers,
                    };
                    let retire = {
                        let entries = self.registry.entries.lock().await;
                        if self.shutdown.is_cancelled() {
                            return Err(cancelled_registration());
                        }
                        let mut state = entry.state();
                        match &mut *state {
                            ForwardState::Open(open)
                                if entries
                                    .get(&key)
                                    .is_some_and(|current| Arc::ptr_eq(current, &entry)) =>
                            {
                                if open.is_attached_to(&self.connection_id)
                                    && !workers.listener_stopped()
                                {
                                    return Ok(resources.bound_endpoint.clone());
                                }
                                open.cancel.cancel();
                                true
                            }
                            _ => false,
                        }
                    };
                    if retire {
                        workers.retire(&entry.forward_id).await;
                        // Remove/sweep can enter Closing while retirement waits.
                        // Revalidate the exact registry entry and Open state
                        // before installing a new attachment under both locks.
                        let entries = self.registry.entries.lock().await;
                        if self.shutdown.is_cancelled() {
                            return Err(cancelled_registration());
                        }
                        let mut state = entry.state();
                        if let ForwardState::Open(open) = &mut *state {
                            if entries
                                .get(&key)
                                .is_some_and(|current| Arc::ptr_eq(current, &entry))
                            {
                                open.connection_id = self.connection_id.clone();
                                open.detached_at = None;
                                self.registry.maintenance_changed.notify_one();
                                open.cancel = self.shutdown.child_token();
                                workers.listener_task = workers.listener.as_ref().map(|listener| {
                                    spawn_listener_task(
                                        self.handle.clone(),
                                        self.protocol_minor,
                                        entry.diagnostics.clone(),
                                        listener,
                                        entry.active_tcp_streams.clone(),
                                        open.cancel.clone(),
                                        self.max_active_tcp_streams,
                                    )
                                });
                                return Ok(resources.bound_endpoint.clone());
                            }
                        }
                    }
                    continue;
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
                diagnostics: Arc::new(RelayDiagnostics::new(
                    registration.forward_id.clone(),
                    registration.role,
                )),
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
                    prepared = AssertUnwindSafe(prepare).catch_unwind() => match prepared {
                        Ok(prepared) => prepared,
                        Err(payload) => Err(DomainError::internal(RpcErrorCode::Internal,
                            format!("forward preparation panicked: {}", remote_exec_util::panic_message(payload.as_ref())))),
                    },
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
                                self.protocol_minor,
                                entry.diagnostics.clone(),
                                listener,
                                entry.active_tcp_streams.clone(),
                                cancel.clone(),
                                self.max_active_tcp_streams,
                            )
                        });
                        *state = ForwardState::Open(OpenForward {
                            connection_id: self.connection_id.clone(),
                            resources: Arc::new(ForwardResources {
                                bound_endpoint: bound_endpoint.clone(),
                                workers: Mutex::new(ForwardWorkers {
                                    listener,
                                    listener_task: task,
                                    children: JoinSet::new(),
                                }),
                            }),
                            cancel,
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
            if self.shutdown.is_cancelled() {
                return;
            }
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
        let retiring = {
            let entries = self.registry.entries.lock().await;
            let now = std::time::Instant::now();
            let mut retiring = Vec::new();
            for entry in entries.values() {
                if entry.broker_id != self.broker_id {
                    continue;
                }
                let mut state = entry.state();
                match &mut *state {
                    ForwardState::Opening(pending)
                        if pending.connection_id == self.connection_id =>
                    {
                        pending.cancel.cancel();
                        *state = ForwardState::Closing {
                            connection_id: self.connection_id.clone(),
                        };
                        entry.changed.notify_waiters();
                    }
                    ForwardState::Open(open) if open.connection_id == self.connection_id => {
                        open.cancel.cancel();
                        open.detached_at = Some(now);
                        retiring.push((entry.clone(), open.resources.clone()));
                    }
                    _ => {}
                }
            }
            retiring
        };
        self.registry.maintenance_changed.notify_one();
        for (entry, resources) in retiring {
            let mut workers = resources.workers.lock().await;
            let detached = matches!(&*entry.state(), ForwardState::Open(open)
                if open.connection_id == self.connection_id && open.detached_at.is_some());
            if detached {
                workers.retire(&entry.forward_id).await;
            }
        }
    }

    pub(crate) async fn handle_dial(&self, stream: MuxStream, dial: ForwardDial) {
        let guard = stream.abort_guard();
        if self.shutdown.is_cancelled() || stream.get_ref().get_ref().is_closed() {
            return;
        }
        let entry = {
            let entries = self.registry.entries.lock().await;
            entries
                .get(&(self.broker_id.clone(), dial.forward_id.clone(), true))
                .cloned()
        };
        let Some(entry) = entry else {
            tracing::warn!(forward_id = %dial.forward_id, "forward dial for an unknown forward");
            return;
        };
        let resources = match &*entry.state() {
            ForwardState::Open(open) => open.resources.clone(),
            _ => return,
        };
        let mut workers = tokio::select! {
            biased;
            _ = self.shutdown.cancelled() => return,
            workers = resources.workers.lock() => workers,
        };
        // Removal/adoption may have begun while this request waited for the
        // resource owner. Commit the child under the same role state lock.
        let state = entry.state();
        let ForwardState::Open(open) = &*state else {
            return;
        };
        if !open.is_attached_to(&self.connection_id) || self.shutdown.is_cancelled() {
            return;
        }
        workers.reap_children(&entry.forward_id);
        let cancel = open.cancel.clone();
        let connect_endpoint = entry.connect_endpoint.clone();
        let protocol = entry.protocol;
        let active = if protocol == ForwardProtocol::Tcp {
            if entry.active_tcp_streams.load(Ordering::Acquire) >= self.max_active_tcp_streams {
                tracing::debug!(forward_id = %dial.forward_id, limit = self.max_active_tcp_streams,
                    "TCP forward dial rejected at the daemon stream limit");
                return;
            }
            entry.active_tcp_streams.fetch_add(1, Ordering::AcqRel);
            Some(ActiveTcpGuard(entry.active_tcp_streams.clone()))
        } else {
            None
        };
        let connect_timeout = self.connect_timeout;
        let max_udp_peers = self.max_udp_peers;
        let diagnostics = entry.diagnostics.clone();
        workers.children.spawn(async move {
            guard.disarm();
            let _active = active;
            let result = match protocol {
                ForwardProtocol::Tcp => {
                    let mut stream = stream;
                    relay_tcp_connect(
                        &mut stream,
                        &connect_endpoint,
                        cancel,
                        connect_timeout,
                        &diagnostics,
                        TcpStream::connect(&connect_endpoint),
                    )
                    .await
                }
                ForwardProtocol::Udp => {
                    relay_udp_connect(
                        stream,
                        &connect_endpoint,
                        max_udp_peers,
                        cancel,
                        connect_timeout,
                        &diagnostics,
                    )
                    .await
                }
            };
            if let Err(error) = result {
                diagnostics.failed(
                    match protocol {
                        ForwardProtocol::Tcp => "TCP",
                        ForwardProtocol::Udp => "UDP",
                    },
                    &error,
                );
            }
        });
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
    minor: u16,
    diagnostics: Arc<RelayDiagnostics>,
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
                    minor,
                    diagnostics,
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
                if let Err(error) =
                    run_udp_listener(handle, minor, diagnostics.clone(), socket, cancel).await
                {
                    diagnostics.failed("UDP", &error);
                }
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
    minor: u16,
    diagnostics: Arc<RelayDiagnostics>,
    listener: Arc<TcpListener>,
    active_streams: Arc<AtomicUsize>,
    cancel: CancellationToken,
    max_active_tcp_streams: usize,
) {
    let forward_id = &diagnostics.forward_id;
    let listen_endpoint = listener
        .local_addr()
        .map(|address| address.to_string())
        .unwrap_or_else(|_| "listener".to_string());
    let stream_sequence = Arc::new(AtomicU64::new(1));
    let mut relays = JoinSet::new();
    loop {
        let accepted = tokio::select! {
            _ = cancel.cancelled() => break,
            result = relays.join_next(), if !relays.is_empty() => {
                if let Some(result) = result { observe_forward_task(forward_id, "TCP relay", result); }
                continue;
            },
            accepted = listener.accept() => accepted,
        };
        let (socket, peer) = match accepted {
            Ok(accepted) => accepted,
            Err(error) => {
                let domain = system_error::accept_error(&listen_endpoint, &error);
                diagnostics.failed("TCP accept", &anyhow::Error::new(domain));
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
        let relay_handle = handle.clone();
        let relay_forward_id = forward_id.clone();
        let relay_stream_sequence = stream_sequence.clone();
        let relay_diagnostics = diagnostics.clone();
        let relay_cancel = cancel.clone();
        relays.spawn(async move {
            let _active = active_guard;
            let mut stream = tokio::select! {
                _ = relay_cancel.cancelled() => return,
                opened = relay_handle.open_stream() => match opened {
                    Ok(stream) => stream.with_protocol_minor(minor),
                    Err(error) => {
                        tracing::debug!(forward_id = %relay_forward_id, %error, "forward stream open failed");
                        return;
                    }
                },
            };
            let guard = stream.abort_guard();
            let sequence = relay_stream_sequence.fetch_add(1, Ordering::Relaxed);
            let accept = ForwardAccept {
                forward_id: relay_forward_id.clone(),
                stream_seq: sequence,
                peer: peer.to_string(),
            };
            let written = tokio::select! {
                _ = relay_cancel.cancelled() => return,
                written = write_message::<msg::ForwardAccept>(&mut stream, &accept) => written,
            };
            if let Err(error) = written {
                tracing::debug!(forward_id = %relay_forward_id, %error, "forward accept preface failed");
                return;
            }
            relay_diagnostics.connected();
            let mut socket = socket;
            let abort = stream.abort_handle();
            let result = tokio::select! {
                _ = relay_cancel.cancelled() => return,
                _ = abort.closed() => return,
                result = tokio::io::copy_bidirectional(&mut stream, &mut socket) => result,
            };
            if result.is_ok() {
                guard.disarm();
            }
            if let Err(error) = result {
                relay_diagnostics.failed(
                    "TCP",
                    &anyhow::Error::new(tcp_relay_error(&peer.to_string(), &error)),
                );
            }
        });
    }
    relays.abort_all();
    while let Some(result) = relays.join_next().await {
        observe_forward_task(forward_id, "TCP relay", result);
    }
}

async fn relay_tcp_connect(
    stream: &mut MuxStream,
    connect_endpoint: &str,
    cancel: CancellationToken,
    connect_timeout: std::time::Duration,
    diagnostics: &RelayDiagnostics,
    connect: impl Future<Output = std::io::Result<TcpStream>>,
) -> anyhow::Result<()> {
    let guard = stream.abort_guard();
    let mut socket = tokio::select! {
        biased;
        _ = cancel.cancelled() => return Ok(()),
        _ = std::future::poll_fn(|cx| stream.get_ref().get_ref().poll_closed(cx)) => return Ok(()),
        socket = tokio::time::timeout(connect_timeout, connect) => {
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
    diagnostics.connected();
    let abort = stream.abort_handle();
    tokio::select! {
        _ = cancel.cancelled() => Ok(()),
        _ = abort.closed() => Ok(()),
        result = tokio::io::copy_bidirectional(stream, &mut socket) => {
            result.map_err(|error| {
                anyhow::Error::new(tcp_relay_error(connect_endpoint, &error))
            })?;
            guard.disarm();
            Ok(())
        }
    }
}

async fn run_udp_listener(
    handle: Arc<MuxHandle>,
    minor: u16,
    diagnostics: Arc<RelayDiagnostics>,
    socket: Arc<UdpSocket>,
    cancel: CancellationToken,
) -> anyhow::Result<()> {
    let forward_id = &diagnostics.forward_id;
    let opened = tokio::select! {
        _ = cancel.cancelled() => return Ok(()),
        opened = handle.open_stream() => opened,
    };
    let mut stream = opened
        .context("opening UDP listener lane")?
        .with_protocol_minor(minor);
    let mut guard = stream.abort_guard();
    let accept = ForwardAccept {
        forward_id: forward_id.clone(),
        stream_seq: 0,
        peer: String::new(),
    };
    let preface = tokio::select! {
        _ = cancel.cancelled() => return Ok(()),
        result = write_message::<msg::ForwardAccept>(&mut stream, &accept) => result,
    };
    preface.context("sending UDP listener preface")?;
    diagnostics.connected();
    stream.set_raw_data_limit(65_536);
    let mut buffer = vec![0u8; 65_536];
    let mut pending_header = None;
    let mut outgoing = None;
    let mut incoming: Option<(SocketAddr, Vec<u8>)> = None;
    let mut peer_fin = false;
    loop {
        if peer_fin && outgoing.is_none() && incoming.is_none() {
            if let Err(error) = guard.finish_terminal_ref(&mut stream).await {
                tracing::debug!(%forward_id, %error, "UDP lane FIN failed after graceful completion");
            }
            return Ok(());
        }
        let event = tokio::select! {
            _ = cancel.cancelled() => break,
            event = std::future::poll_fn(|cx| {
                let progress = remote_exec_mux::duplex::poll_duplex(
                    &mut stream, cx, !peer_fin && incoming.is_none(),
                );
                let sent = match &incoming {
                    Some((peer, body)) => match socket.poll_send_to(cx, body, *peer) {
                        Poll::Ready(result) => Some(result), Poll::Pending => None,
                    },
                    None => None,
                };
                let received = if !peer_fin && outgoing.is_none() {
                    let mut bytes = tokio::io::ReadBuf::new(&mut buffer);
                    match socket.poll_recv_from(cx, &mut bytes) {
                        Poll::Ready(result) => Some(result.map(|peer| (bytes.filled().len(), peer))),
                        Poll::Pending => None,
                    }
                } else { None };
                let progress = match progress { Poll::Ready(value) => Some(value), Poll::Pending => None };
                if progress.is_some() || sent.is_some() || received.is_some() {
                    Poll::Ready((progress, sent, received))
                } else { Poll::Pending }
            }) => event,
        };
        let (progress, sent, received) = event;
        if let Some(result) = sent {
            if let Err(error) = result {
                let domain = system_error::write_error("udp listener", &error);
                if !matches!(
                    error.kind(),
                    std::io::ErrorKind::ConnectionRefused | std::io::ErrorKind::ConnectionReset
                ) {
                    return Err(anyhow::Error::new(domain));
                }
            }
            incoming = None;
        }
        if let Some(progress) = progress {
            if let Some(result) = progress.flushed {
                result.context("flushing UDP listener frame")?;
                advance_datagram(&mut stream, &mut outgoing)
                    .context("queuing UDP listener payload")?;
            }
            if let Some(frame) = progress.frame {
                if matches!(frame, Err(remote_exec_mux::FrameError::Eof))
                    && pending_header.is_none()
                    && !stream.get_ref().get_ref().is_closed()
                {
                    peer_fin = true;
                } else {
                    let (kind, body) = datagram_frame(frame, pending_header.as_ref())?;
                    let datagram = decode_datagram_frame(&mut pending_header, kind, body, minor)?;
                    if let Some((peer, body)) = datagram {
                        let peer = peer
                            .parse::<SocketAddr>()
                            .with_context(|| format!("invalid UDP reply peer `{peer}`"))?;
                        incoming = Some((peer, body));
                    }
                }
            }
        }
        if let Some(received) = received {
            let (length, peer) = match received {
                Ok(value) => value,
                Err(error) => {
                    let domain = system_error::read_error("udp listener", &error);
                    if matches!(
                        error.kind(),
                        std::io::ErrorKind::ConnectionRefused | std::io::ErrorKind::ConnectionReset
                    ) {
                        continue;
                    }
                    return Err(anyhow::Error::new(domain));
                }
            };
            queue_datagram(
                &mut stream,
                &mut outgoing,
                &peer.to_string(),
                &buffer[..length],
            )
            .context("queuing UDP listener datagram")?;
        }
    }
    Ok(())
}

/// One datagram owns its body while the header is pending, then transfers it
/// into the stream. No next socket read is admitted until that body drains.
enum PendingDatagram {
    Header(remote_exec_proto::message_codec::MessageBody),
    Payload,
}

fn queue_datagram(
    stream: &mut MuxStream,
    outgoing: &mut Option<PendingDatagram>,
    peer: &str,
    bytes: &[u8],
) -> Result<(), remote_exec_mux::FrameError> {
    debug_assert!(outgoing.is_none());
    let header = message_codec::encode::<msg::DatagramHeader>(
        &DatagramHeader {
            peer: peer.to_owned(),
            length: bytes.len() as u32,
        },
        stream.protocol_minor(),
    )
    .map_err(|error| {
        remote_exec_mux::FrameError::Io(std::io::Error::new(std::io::ErrorKind::InvalidData, error))
    })?;
    stream.enqueue_encoded(header)?;
    *outgoing = Some(PendingDatagram::Header(
        remote_exec_proto::message_codec::MessageBody::new(bytes::Bytes::copy_from_slice(bytes)),
    ));
    Ok(())
}

fn advance_datagram(
    stream: &mut MuxStream,
    outgoing: &mut Option<PendingDatagram>,
) -> Result<(), remote_exec_mux::FrameError> {
    if let Some(PendingDatagram::Header(mut body)) = outgoing.take() {
        stream.enqueue_owned_frame(MessageKind::RawData, &mut body)?;
        *outgoing = Some(PendingDatagram::Payload);
    }
    Ok(())
}

struct UdpPeer {
    socket: UdpSocket,
    last_used: u64,
    // Declared after the socket so tests observe its completed destruction.
    #[cfg(test)]
    _lifetime: Option<Arc<()>>,
}

/// Poll the bounded peer set in the lane owner itself. No peer reader or writer
/// task can outlive a lane error, cancellation, or LRU eviction.
fn poll_udp_reply(
    peers: &HashMap<String, UdpPeer>,
    peer_order: &mut VecDeque<String>,
    buffer: &mut [u8],
    cx: &mut Context<'_>,
) -> Poll<(String, std::io::Result<usize>)> {
    for _ in 0..peer_order.len() {
        let peer = peer_order.pop_front().expect("nonempty UDP peer order");
        let Some(state) = peers.get(&peer) else {
            continue;
        };
        let mut bytes = tokio::io::ReadBuf::new(buffer);
        match state.socket.poll_recv_from(cx, &mut bytes) {
            Poll::Ready(Ok(_)) => {
                peer_order.push_back(peer.clone());
                return Poll::Ready((peer, Ok(bytes.filled().len())));
            }
            Poll::Ready(Err(error)) => {
                peer_order.push_back(peer.clone());
                return Poll::Ready((peer, Err(error)));
            }
            Poll::Pending => peer_order.push_back(peer),
        }
    }
    Poll::Pending
}

#[cfg(test)]
async fn write_datagram(
    stream: &mut MuxStream,
    peer: &str,
    bytes: &[u8],
) -> Result<(), remote_exec_mux::FrameError> {
    let mut outgoing = None;
    queue_datagram(stream, &mut outgoing, peer, bytes)?;
    while outgoing.is_some() {
        remote_exec_mux::flush_frame(stream).await?;
        advance_datagram(stream, &mut outgoing)?;
    }
    Ok(())
}

#[cfg(test)]
tokio::task_local! {
    // Scoped to one lane test, so fault injection cannot affect concurrent tests.
    static UDP_BIND_FAILURE_AFTER: std::cell::Cell<usize>;
    static UDP_PEER_LIFETIME: Arc<()>;
}

async fn bind_udp_peer(family: &str) -> std::io::Result<UdpSocket> {
    #[cfg(test)]
    if UDP_BIND_FAILURE_AFTER
        .try_with(|remaining| {
            let value = remaining.get();
            remaining.set(value.saturating_sub(1));
            value == 0
        })
        .unwrap_or(false)
    {
        return Err(std::io::Error::other("injected UDP peer bind failure"));
    }
    UdpSocket::bind(family).await
}

async fn relay_udp_connect(
    mut stream: MuxStream,
    connect_endpoint: &str,
    max_udp_peers: usize,
    cancel: CancellationToken,
    connect_timeout: std::time::Duration,
    diagnostics: &RelayDiagnostics,
) -> anyhow::Result<()> {
    let minor = stream.protocol_minor();
    let mut guard = stream.abort_guard();
    let destination = tokio::select! {
        biased;
        _ = cancel.cancelled() => return Ok(()),
        _ = std::future::poll_fn(|cx| stream.get_ref().get_ref().poll_closed(cx)) => return Ok(()),
        destination = tokio::time::timeout(connect_timeout, resolve_endpoint(connect_endpoint)) => {
            destination.map_err(|_| anyhow::Error::new(system_error::connect_error(
                connect_endpoint, &std::io::Error::new(std::io::ErrorKind::TimedOut, "resolve timed out"),
            )))??
        }
    };
    diagnostics.connected();
    let mut peers: HashMap<String, UdpPeer> = HashMap::new();
    let mut peer_order = VecDeque::new();
    let mut sequence = 0u64;
    stream.set_raw_data_limit(65_536);
    let mut buffer = vec![0u8; 65_536];
    let mut pending_header = None;
    let mut outgoing = None;
    let mut incoming: Option<(String, Vec<u8>)> = None;
    let mut peer_fin = false;
    loop {
        if peer_fin && outgoing.is_none() && incoming.is_none() {
            if let Err(error) = guard.finish_terminal_ref(&mut stream).await {
                tracing::debug!(forward_id = %diagnostics.forward_id, %error, "UDP lane FIN failed after graceful completion");
            }
            return Ok(());
        }
        let (progress, sent, received) = tokio::select! {
            _ = cancel.cancelled() => break,
            event = std::future::poll_fn(|cx| {
                let progress = remote_exec_mux::duplex::poll_duplex(
                    &mut stream, cx, !peer_fin && incoming.is_none(),
                );
                let sent = match &incoming {
                    Some((peer, body)) => match peers.get(peer).expect("pending UDP peer").socket.poll_send_to(cx, body, destination) {
                        Poll::Ready(result) => Some(result), Poll::Pending => None,
                    },
                    None => None,
                };
                let received = if !peer_fin && outgoing.is_none() {
                    match poll_udp_reply(&peers, &mut peer_order, &mut buffer, cx) {
                        Poll::Ready(value) => Some(value), Poll::Pending => None,
                    }
                } else { None };
                let progress = match progress { Poll::Ready(value) => Some(value), Poll::Pending => None };
                if progress.is_some() || sent.is_some() || received.is_some() {
                    Poll::Ready((progress, sent, received))
                } else { Poll::Pending }
            }) => event,
        };
        sequence = sequence.saturating_add(1);
        if let Some(result) = sent {
            let (peer, _) = incoming.take().unwrap();
            if let Err(error) = result {
                let domain = system_error::write_error(&destination.to_string(), &error);
                if matches!(
                    error.kind(),
                    std::io::ErrorKind::ConnectionRefused | std::io::ErrorKind::ConnectionReset
                ) {
                    tracing::debug!(forward_id = %diagnostics.forward_id, system = ?domain.system, message = %domain.message, "UDP forward peer send failed");
                } else {
                    diagnostics.failed("UDP peer send", &anyhow::Error::new(domain));
                }
                peers.remove(&peer);
                peer_order.retain(|candidate| candidate != &peer);
            }
        }
        if let Some(progress) = progress {
            if let Some(result) = progress.flushed {
                result?;
                advance_datagram(&mut stream, &mut outgoing)?;
            }
            if let Some(frame) = progress.frame {
                if matches!(frame, Err(remote_exec_mux::FrameError::Eof))
                    && pending_header.is_none()
                    && !stream.get_ref().get_ref().is_closed()
                {
                    peer_fin = true;
                } else {
                    let (kind, body) = datagram_frame(frame, pending_header.as_ref())?;
                    let datagram = decode_datagram_frame(&mut pending_header, kind, body, minor)?;
                    if let Some((peer, body)) = datagram {
                        if !peers.contains_key(&peer) {
                            if peers.len() >= max_udp_peers {
                                let oldest = peers
                                    .iter()
                                    .min_by_key(|(_, state)| state.last_used)
                                    .map(|(peer, _)| peer.clone());
                                if let Some(oldest) = oldest {
                                    peers.remove(&oldest);
                                    peer_order.retain(|candidate| candidate != &oldest);
                                }
                            }
                            let family = if destination.is_ipv6() {
                                "[::]:0"
                            } else {
                                "0.0.0.0:0"
                            };
                            let socket = tokio::select! {
                                biased;
                                _ = cancel.cancelled() => break,
                                socket = bind_udp_peer(family) => socket.map_err(|error| anyhow::Error::new(system_error::bind_error(family, &error)))?,
                            };
                            peers.insert(
                                peer.clone(),
                                UdpPeer {
                                    socket,
                                    last_used: sequence,
                                    #[cfg(test)]
                                    _lifetime: UDP_PEER_LIFETIME.try_with(Arc::clone).ok(),
                                },
                            );
                            peer_order.push_back(peer.clone());
                        }
                        peers.get_mut(&peer).unwrap().last_used = sequence;
                        incoming = Some((peer, body));
                    }
                }
            }
        }
        if let Some((peer, received)) = received {
            let length = match received {
                Ok(length) => length,
                Err(error) => {
                    let domain = system_error::read_error(&peer, &error);
                    if matches!(
                        error.kind(),
                        std::io::ErrorKind::ConnectionRefused | std::io::ErrorKind::ConnectionReset
                    ) {
                        tracing::debug!(forward_id = %diagnostics.forward_id, system = ?domain.system, message = %domain.message, "UDP forward peer read failed");
                    } else {
                        diagnostics.failed("UDP peer receive", &anyhow::Error::new(domain));
                    }
                    peers.remove(&peer);
                    peer_order.retain(|candidate| candidate != &peer);
                    if incoming
                        .as_ref()
                        .is_some_and(|(pending, _)| pending == &peer)
                    {
                        incoming = None;
                    }
                    continue;
                }
            };
            if let Some(state) = peers.get_mut(&peer) {
                state.last_used = sequence;
            }
            queue_datagram(&mut stream, &mut outgoing, &peer, &buffer[..length])?;
        }
    }
    Ok(())
}

/// Headers and payloads form one datagram; a new header cannot replace an
/// unfinished datagram, and incomplete payloads never reach a UDP socket.
fn datagram_frame(
    frame: Result<(MessageKind, Vec<u8>), remote_exec_mux::FrameError>,
    pending: Option<&DatagramHeader>,
) -> anyhow::Result<(MessageKind, Vec<u8>)> {
    if matches!(frame, Err(remote_exec_mux::FrameError::Eof)) && pending.is_some() {
        anyhow::bail!("UDP datagram ended before its declared payload");
    }
    frame.context("reading UDP datagram frame")
}

fn decode_datagram_frame(
    pending: &mut Option<DatagramHeader>,
    kind: MessageKind,
    body: Vec<u8>,
    minor: u16,
) -> anyhow::Result<Option<(String, Vec<u8>)>> {
    match kind {
        MessageKind::DatagramHeader => {
            anyhow::ensure!(
                pending.is_none(),
                "UDP datagram header replaced an unfinished datagram"
            );
            let header = message_codec::decode::<msg::DatagramHeader>(&body, minor)
                .context("decoding UDP datagram header")?;
            anyhow::ensure!(
                header.length <= 65_536,
                "UDP datagram length {} exceeds 65536",
                header.length
            );
            *pending = Some(header);
            Ok(None)
        }
        MessageKind::RawData => {
            let header = pending
                .take()
                .ok_or_else(|| anyhow::anyhow!("UDP payload has no datagram header"))?;
            anyhow::ensure!(
                header.length as usize == body.len(),
                "UDP datagram payload length {} differs from declared {}",
                body.len(),
                header.length
            );
            Ok(Some((header.peer, body)))
        }
        _ => anyhow::bail!("unexpected UDP datagram message {kind:?}"),
    }
}

fn tcp_relay_error(endpoint: &str, error: &std::io::Error) -> DomainError {
    // copy_bidirectional does not expose which read/write/shutdown failed.
    // Retain the stable code, but do not invent a direction in the diagnosis.
    let mut domain = system_error::read_error(endpoint, error);
    domain.message = format!("TCP relay with `{endpoint}` failed: {error}");
    domain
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
    use tokio::io::{AsyncReadExt, AsyncWriteExt};
    use tokio::sync::oneshot;

    #[test]
    fn setup_reset_remains_visible_while_connected_reset_is_routine() {
        let reset = std::io::Error::from(std::io::ErrorKind::ConnectionReset);
        for setup in [
            system_error::connect_error("127.0.0.1:1", &reset),
            system_error::bind_error("127.0.0.1:1", &reset),
            system_error::resolve_error("endpoint:1", &reset),
        ] {
            assert!(!routine_relay_end(&setup.into()));
        }
        assert!(routine_relay_end(
            &system_error::read_error("127.0.0.1:1", &reset).into()
        ));
    }

    fn manager(limit: usize) -> Arc<ForwardManager> {
        let ownership = Ownership::new(OwnershipLimits {
            max_forward_streams_per_broker: limit,
            ..OwnershipLimits::default()
        });
        let (socket, _peer) = tokio::io::duplex(1024);
        let (handle, _inbound, _state) =
            remote_exec_mux::start_server(Box::new(socket), Default::default());
        manager_with_handle(ownership, Arc::new(handle))
    }

    fn manager_with_handle(ownership: Ownership, handle: Arc<MuxHandle>) -> Arc<ForwardManager> {
        let registry = ForwardRegistry::new(Duration::from_secs(10));
        Arc::new(ForwardManager::new(
            handle,
            0,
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

    #[tokio::test]
    async fn tcp_reset_releases_the_connected_socket_and_relay_task() {
        let (client_io, server_io) = tokio::io::duplex(64 * 1024);
        let (client, _, _) = remote_exec_mux::start_client(Box::new(client_io), Default::default());
        let (server, mut inbound, _) =
            remote_exec_mux::start_server(Box::new(server_io), Default::default());
        let mut outgoing = client.open_stream().await.unwrap();
        outgoing.write_all(b"x").await.unwrap();
        let mut accepted = inbound.recv().await.unwrap();

        let destination = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let endpoint = destination.local_addr().unwrap().to_string();
        let diagnostics = RelayDiagnostics::new("tcp-reset-test".into(), ForwardRole::Connect);
        let relay = tokio::spawn(async move {
            relay_tcp_connect(
                &mut accepted,
                &endpoint,
                CancellationToken::new(),
                Duration::from_secs(1),
                &diagnostics,
                TcpStream::connect(&endpoint),
            )
            .await
        });
        let (mut socket, _) = tokio::time::timeout(Duration::from_secs(2), destination.accept())
            .await
            .expect("the relay must connect to its destination")
            .unwrap();
        let mut byte = [0; 1];
        tokio::time::timeout(Duration::from_secs(2), socket.read_exact(&mut byte))
            .await
            .expect("the relay should forward stream data")
            .unwrap();
        assert_eq!(byte, [b'x']);

        outgoing.abort_handle().abort();
        assert_eq!(
            tokio::time::timeout(Duration::from_secs(2), socket.read(&mut byte))
                .await
                .expect("reset must close the connected socket")
                .unwrap(),
            0
        );
        tokio::time::timeout(Duration::from_secs(2), relay)
            .await
            .expect("reset must release the forwarding relay")
            .unwrap()
            .unwrap();

        client.ping(Duration::from_secs(2)).await.unwrap();
        client.close();
        server.close();
        tokio::join!(client.wait_closed(), server.wait_closed());
    }

    #[tokio::test]
    async fn tcp_listener_keeps_accepting_while_stream_admission_waits_for_ack() {
        const UNACKNOWLEDGED_STREAMS: usize = 256;

        let (client_io, server_io) = tokio::io::duplex(64 * 1024);
        let (client, mut inbound, _) =
            remote_exec_mux::start_client(Box::new(client_io), Default::default());
        let (server, _, _) = remote_exec_mux::start_server(Box::new(server_io), Default::default());
        let server = Arc::new(server);
        let listener = Arc::new(TcpListener::bind("127.0.0.1:0").await.unwrap());
        let endpoint = listener.local_addr().unwrap();
        let active_streams = Arc::new(AtomicUsize::new(0));
        let cancel = CancellationToken::new();
        let task = tokio::spawn(run_tcp_listener(
            server.clone(),
            0,
            Arc::new(RelayDiagnostics::new(
                "tcp-admission-test".into(),
                ForwardRole::Listen,
            )),
            listener,
            active_streams.clone(),
            cancel.clone(),
            300,
        ));

        let mut sockets = Vec::new();
        let mut unconsumed_streams = Vec::with_capacity(UNACKNOWLEDGED_STREAMS);
        for _ in 0..UNACKNOWLEDGED_STREAMS {
            sockets.push(TcpStream::connect(endpoint).await.unwrap());
            unconsumed_streams.push(
                tokio::time::timeout(Duration::from_secs(2), inbound.recv())
                    .await
                    .expect("each accepted connection should open a mux stream")
                    .unwrap(),
            );
        }

        // Holding the inbound streams unread withholds their yamux ACKs. The
        // next accepted connection therefore waits for stream admission.
        sockets.push(TcpStream::connect(endpoint).await.unwrap());
        tokio::time::timeout(Duration::from_secs(2), async {
            while active_streams.load(Ordering::Acquire) < UNACKNOWLEDGED_STREAMS + 1 {
                tokio::task::yield_now().await;
            }
        })
        .await
        .expect("the listener should account for its pending admission");

        sockets.push(TcpStream::connect(endpoint).await.unwrap());
        tokio::time::timeout(Duration::from_secs(2), async {
            while active_streams.load(Ordering::Acquire) < UNACKNOWLEDGED_STREAMS + 2 {
                tokio::task::yield_now().await;
            }
        })
        .await
        .expect("a pending stream open must not block the listener from accepting another socket");

        cancel.cancel();
        tokio::time::timeout(Duration::from_secs(2), task)
            .await
            .expect("cancellation must join listener and relay tasks")
            .unwrap();
        drop(unconsumed_streams);
        drop(sockets);
        client.close();
        server.close();
        tokio::join!(client.wait_closed(), server.wait_closed());
    }

    #[tokio::test]
    async fn udp_reply_polling_round_robins_ready_peers() {
        let first = UdpSocket::bind("127.0.0.1:0").await.unwrap();
        let second = UdpSocket::bind("127.0.0.1:0").await.unwrap();
        let sender = UdpSocket::bind("127.0.0.1:0").await.unwrap();
        sender
            .send_to(b"first", first.local_addr().unwrap())
            .await
            .unwrap();
        sender
            .send_to(b"second", second.local_addr().unwrap())
            .await
            .unwrap();

        let peers = HashMap::from([
            (
                "first".to_string(),
                UdpPeer {
                    socket: first,
                    last_used: 0,
                    _lifetime: None,
                },
            ),
            (
                "second".to_string(),
                UdpPeer {
                    socket: second,
                    last_used: 0,
                    _lifetime: None,
                },
            ),
        ]);
        let mut order = VecDeque::from(["first".to_string(), "second".to_string()]);
        let mut buffer = [0; 16];

        let (peer, result) =
            std::future::poll_fn(|cx| poll_udp_reply(&peers, &mut order, &mut buffer, cx)).await;
        assert_eq!(peer, "first");
        assert_eq!(result.unwrap(), 5);

        let (peer, result) =
            std::future::poll_fn(|cx| poll_udp_reply(&peers, &mut order, &mut buffer, cx)).await;
        assert_eq!(peer, "second");
        assert_eq!(result.unwrap(), 6);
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

    fn resources(entry: &RetainedForward) -> Arc<ForwardResources> {
        match &*entry.state() {
            ForwardState::Open(open) => open.resources.clone(),
            _ => panic!("accepted forward must be open"),
        }
    }

    // Observe the exact owned socket: an ephemeral endpoint can be claimed by
    // another test as soon as our listener is released.
    async fn tcp_listener(entry: &RetainedForward) -> std::sync::Weak<TcpListener> {
        let resources = resources(entry);
        let workers = resources.workers.lock().await;
        let Some(RetainedListener::Tcp(listener)) = &workers.listener else {
            panic!("accepted TCP forward must own its listener");
        };
        Arc::downgrade(listener)
    }

    #[tokio::test]
    async fn detached_expiry_wakes_an_idle_registry_at_its_deadline() {
        let mut manager = manager(1);
        Arc::get_mut(&mut manager).unwrap().registry =
            ForwardRegistry::new(Duration::from_millis(20));
        let endpoint = manager
            .register(registration("deadline", ForwardRole::Listen))
            .await
            .unwrap()
            .unwrap();
        let entry = record(&manager, "deadline", ForwardRole::Listen).await;
        let listener = tcp_listener(&entry).await;
        assert_eq!(
            listener
                .upgrade()
                .unwrap()
                .local_addr()
                .unwrap()
                .to_string(),
            endpoint
        );
        manager.release_all().await;
        tokio::time::timeout(Duration::from_millis(500), entry.closed.cancelled())
            .await
            .expect("detached expiry must not wait for a periodic sweep");
        assert!(
            listener.upgrade().is_none(),
            "closed must release the physical listener"
        );
        assert!(
            manager
                .register(registration("replacement", ForwardRole::Connect))
                .await
                .is_ok()
        );
        manager.remove("replacement").await;
    }

    #[tokio::test]
    async fn default_retention_keeps_a_detached_listener_past_ten_seconds_for_takeover() {
        let mut manager = manager(1);
        Arc::get_mut(&mut manager).unwrap().registry =
            crate::mux::registry::MuxRegistry::default().forwards();
        let request = registration("retained", ForwardRole::Listen);
        let endpoint = manager.register(request.clone()).await.unwrap().unwrap();
        let entry = record(&manager, "retained", ForwardRole::Listen).await;
        let listener = tcp_listener(&entry).await;
        manager.release_all().await;
        if let ForwardState::Open(open) = &mut *entry.state() {
            open.detached_at = Some(std::time::Instant::now() - Duration::from_secs(11));
        } else {
            panic!("accepted listener must remain retained after detach");
        }
        manager.registry.sweep_expired().await;
        assert!(!entry.closed.is_cancelled());
        assert!(
            listener.upgrade().is_some(),
            "detached retention must keep the physical listener"
        );
        // A new connection takes the same socket without allocating a slot.
        let replacement = Arc::new(ForwardManager::new(
            manager.handle.clone(),
            0,
            CancellationToken::new(),
            "replacement".into(),
            manager.broker_id.clone(),
            manager.ownership.clone(),
            manager.registry.clone(),
            ForwardRuntimeLimits {
                connect_timeout: Duration::from_secs(1),
                max_active_tcp_streams: 8,
                max_udp_peers: 8,
            },
        ));
        assert_eq!(replacement.register(request).await.unwrap(), Some(endpoint));
        assert!(
            listener.ptr_eq(&tcp_listener(&entry).await),
            "takeover must preserve the same listener"
        );
        replacement.remove("retained").await;
        assert!(entry.closed.is_cancelled());
        assert!(listener.upgrade().is_none());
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
    async fn transport_loss_discards_an_opening_forward_and_releases_its_slot() {
        check_opening_forward_cleanup(false).await;
    }

    #[tokio::test]
    async fn shutdown_cancels_preparation_before_a_replacement_registers_the_forward() {
        check_opening_forward_cleanup(true).await;
    }

    async fn check_opening_forward_cleanup(shutdown_first: bool) {
        let old = manager(1);
        let listener = Arc::new(TcpListener::bind("127.0.0.1:0").await.unwrap());
        let weak_listener = Arc::downgrade(&listener);
        let (started_tx, started_rx) = oneshot::channel();
        let (release_tx, release_rx) = oneshot::channel();
        let opening = tokio::spawn({
            let old = old.clone();
            async move {
                old.register_with(registration("opening", ForwardRole::Listen), async move {
                    started_tx.send(()).unwrap();
                    release_rx.await.unwrap();
                    Ok((None, Some(RetainedListener::Tcp(listener))))
                })
                .await
            }
        });
        tokio::time::timeout(Duration::from_secs(3), async {
            started_rx.await.unwrap();
            let entry = record(&old, "opening", ForwardRole::Listen).await;
            if shutdown_first {
                old.shutdown.cancel();
            }
            old.release_all().await;
            let error = opening.await.unwrap().unwrap_err();
            assert_eq!(
                error.code.as_str(),
                RpcErrorCode::RequestTimeout.wire_value()
            );
            assert!(error.message.contains("registration was cancelled"));
            entry.closed.cancelled().await;
            assert!(weak_listener.upgrade().is_none());
            assert!(release_tx.send(()).is_err());
            assert!(old.registry.entries.lock().await.is_empty());
            old.shutdown.cancel();

            let replacement = ForwardManager::new(
                old.handle.clone(),
                0,
                CancellationToken::new(),
                "replacement-connection".into(),
                old.broker_id.clone(),
                old.ownership.clone(),
                old.registry.clone(),
                ForwardRuntimeLimits {
                    connect_timeout: Duration::from_secs(1),
                    max_active_tcp_streams: 8,
                    max_udp_peers: 8,
                },
            );
            let replacement = Arc::new(replacement);
            let bound = replacement
                .register(registration("opening", ForwardRole::Listen))
                .await
                .unwrap();
            assert!(bound.is_some());
            replacement.remove("opening").await;
        })
        .await
        .expect("connection cleanup must discard the pending owner before re-registration");
    }

    #[tokio::test]
    async fn stalled_tcp_connect_preserves_the_typed_forward_error() {
        let (client_io, server_io) = tokio::io::duplex(64 * 1024);
        let (client, _, _) = remote_exec_mux::start_client(Box::new(client_io), Default::default());
        let (_server, mut inbound, _) =
            remote_exec_mux::start_server(Box::new(server_io), Default::default());
        let mut peer = client.open_stream().await.unwrap();
        remote_exec_mux::write_frame(&mut peer, MessageKind::RawData, b"start")
            .await
            .unwrap();
        let mut lane = inbound.recv().await.unwrap();
        let endpoint = "127.0.0.1:12345";
        let diagnostics = RelayDiagnostics::new("connect-timeout".into(), ForwardRole::Connect);
        let error = relay_tcp_connect(
            &mut lane,
            endpoint,
            CancellationToken::new(),
            Duration::ZERO,
            &diagnostics,
            std::future::pending(),
        )
        .await
        .unwrap_err();
        assert!(!routine_relay_end(&error));
        let error = error.downcast::<DomainError>().unwrap();
        assert_eq!(
            error.code.as_str(),
            RpcErrorCode::PortConnectFailed.wire_value()
        );
        let system = error.system.unwrap();
        assert_eq!(system.kind, "timed_out");
        assert_eq!(system.endpoint.as_deref(), Some(endpoint));
        assert!(system.os_code.is_none());
        tokio::time::timeout(Duration::from_secs(3), peer.abort_handle().closed())
            .await
            .unwrap();
        client.ping(Duration::from_secs(3)).await.unwrap();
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
    async fn preparation_panic_delivers_failure_and_releases_its_owned_slot() {
        let manager = manager(1);
        let error = tokio::time::timeout(
            Duration::from_secs(1),
            manager.register_with(registration("panicked", ForwardRole::Listen), async {
                panic!("accepted forward preparation panic");
            }),
        )
        .await
        .expect("accepted preparation must complete after panic")
        .unwrap_err();
        assert_eq!(error.code.as_str(), RpcErrorCode::Internal.wire_value());
        assert!(error.message.contains("accepted forward preparation panic"));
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
            .register(registration("recovered", ForwardRole::Connect))
            .await
            .unwrap();
        manager.remove("recovered").await;
    }

    #[tokio::test]
    async fn malformed_udp_lanes_report_the_cause_without_closing_the_connection() {
        for listener in [false, true] {
            for case in 0..5 {
                let (client_io, server_io) = tokio::io::duplex(64 * 1024);
                let (client, mut accepted_at_client, _) =
                    remote_exec_mux::start_client(Box::new(client_io), Default::default());
                let (server, mut accepted_at_server, _) =
                    remote_exec_mux::start_server(Box::new(server_io), Default::default());
                let socket = Arc::new(UdpSocket::bind("127.0.0.1:0").await.unwrap());
                let endpoint = socket.local_addr().unwrap().to_string();
                let diagnostics = Arc::new(RelayDiagnostics::new(
                    "malformed".into(),
                    if listener {
                        ForwardRole::Listen
                    } else {
                        ForwardRole::Connect
                    },
                ));
                let mut task = None;
                let mut lane = if listener {
                    task = Some(tokio::spawn(run_udp_listener(
                        Arc::new(server.clone()),
                        0,
                        diagnostics.clone(),
                        socket,
                        CancellationToken::new(),
                    )));
                    let mut lane = accepted_at_client.recv().await.unwrap();
                    assert_eq!(
                        read_frame(&mut lane).await.unwrap().0,
                        MessageKind::ForwardAccept
                    );
                    lane
                } else {
                    client.open_stream().await.unwrap()
                };
                let header = DatagramHeader {
                    peer: "127.0.0.1:9".into(),
                    length: 3,
                };
                let expected = match case {
                    0 => {
                        remote_exec_mux::write_frame(&mut lane, MessageKind::RawData, b"bad")
                            .await
                            .unwrap();
                        "no datagram header"
                    }
                    1 => {
                        remote_exec_mux::write_frame(
                            &mut lane,
                            MessageKind::DatagramHeader,
                            &[0xff],
                        )
                        .await
                        .unwrap();
                        "decoding UDP datagram header"
                    }
                    2 => {
                        write_message::<msg::DatagramHeader>(&mut lane, &header)
                            .await
                            .unwrap();
                        remote_exec_mux::write_frame(&mut lane, MessageKind::RawData, b"xx")
                            .await
                            .unwrap();
                        "differs from declared"
                    }
                    3 => {
                        write_message::<msg::DatagramHeader>(&mut lane, &header)
                            .await
                            .unwrap();
                        tokio::io::AsyncWriteExt::shutdown(&mut lane).await.unwrap();
                        "ended before its declared payload"
                    }
                    _ => {
                        write_message::<msg::DatagramHeader>(&mut lane, &header)
                            .await
                            .unwrap();
                        write_message::<msg::DatagramHeader>(&mut lane, &header)
                            .await
                            .unwrap();
                        "unfinished datagram"
                    }
                };
                let task = match task {
                    Some(task) => task,
                    None => {
                        let stream = accepted_at_server.recv().await.unwrap();
                        tokio::spawn(async move {
                            relay_udp_connect(
                                stream,
                                &endpoint,
                                4,
                                CancellationToken::new(),
                                Duration::from_secs(1),
                                &diagnostics,
                            )
                            .await
                        })
                    }
                };
                let error = tokio::time::timeout(Duration::from_secs(1), task)
                    .await
                    .unwrap()
                    .unwrap()
                    .unwrap_err();
                assert!(format!("{error:#}").contains(expected), "{error:#}");
                assert!(!client.is_closed() && !server.is_closed());
                // The same target connection can still carry another stream.
                let mut healthy = client.open_stream().await.unwrap();
                remote_exec_mux::write_frame(&mut healthy, MessageKind::RawData, b"healthy")
                    .await
                    .unwrap();
                let mut received = accepted_at_server.recv().await.unwrap();
                assert_eq!(read_frame(&mut received).await.unwrap().1, b"healthy");
                client.close();
                server.close();
                tokio::join!(client.wait_closed(), server.wait_closed());
            }
        }
    }

    #[tokio::test]
    async fn complete_udp_fin_is_normal_and_sends_fin_in_reply() {
        for listener in [false, true] {
            let (client_io, server_io) = tokio::io::duplex(64 * 1024);
            let (client, mut at_client, _) =
                remote_exec_mux::start_client(Box::new(client_io), Default::default());
            let (server, mut at_server, _) =
                remote_exec_mux::start_server(Box::new(server_io), Default::default());
            let socket = Arc::new(UdpSocket::bind("127.0.0.1:0").await.unwrap());
            let endpoint = socket.local_addr().unwrap().to_string();
            let diagnostics = Arc::new(RelayDiagnostics::new(
                "graceful".into(),
                if listener {
                    ForwardRole::Listen
                } else {
                    ForwardRole::Connect
                },
            ));
            let (mut lane, task) = if listener {
                let task = tokio::spawn(run_udp_listener(
                    Arc::new(server.clone()),
                    0,
                    diagnostics,
                    socket,
                    CancellationToken::new(),
                ));
                let mut lane = at_client.recv().await.unwrap();
                assert_eq!(
                    read_frame(&mut lane).await.unwrap().0,
                    MessageKind::ForwardAccept
                );
                (lane, Some(task))
            } else {
                (client.open_stream().await.unwrap(), None)
            };
            if !listener {
                // Yamux publishes a lazy stream when its first frame is sent;
                // a complete empty datagram also exercises the payload boundary.
                write_datagram(&mut lane, "peer", b"").await.unwrap();
            }
            tokio::io::AsyncWriteExt::shutdown(&mut lane).await.unwrap();
            let task = match task {
                Some(task) => task,
                None => {
                    let stream = tokio::time::timeout(Duration::from_secs(1), at_server.recv())
                        .await
                        .unwrap()
                        .unwrap();
                    tokio::spawn(async move {
                        relay_udp_connect(
                            stream,
                            &endpoint,
                            4,
                            CancellationToken::new(),
                            Duration::from_secs(1),
                            &RelayDiagnostics::new("graceful".into(), ForwardRole::Connect),
                        )
                        .await
                    })
                }
            };
            tokio::time::timeout(Duration::from_secs(1), task)
                .await
                .unwrap()
                .unwrap()
                .unwrap();
            assert!(matches!(
                tokio::time::timeout(Duration::from_secs(1), read_frame(&mut lane))
                    .await
                    .unwrap(),
                Err(remote_exec_mux::FrameError::Eof)
            ));
            client.close();
            server.close();
            tokio::join!(client.wait_closed(), server.wait_closed());
        }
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
        let resources = resources(&entry);
        resources.workers.lock().await.listener_task = Some(tokio::spawn(async move {
            let _ = stopping_tx.send(());
            let _ = release_rx.await;
        }));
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
            0,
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

    #[tokio::test]
    async fn udp_remove_cancels_blocked_stream_admission_and_releases_the_socket() {
        let (socket, _peer) = tokio::io::duplex(64 * 1024);
        let (handle, _inbound, _) =
            remote_exec_mux::start_server(Box::new(socket), Default::default());
        let handle = Arc::new(handle);
        let mut backlog = Vec::new();
        for _ in 0..256 {
            backlog.push(handle.open_stream().await.unwrap());
        }
        assert!(
            tokio::time::timeout(Duration::from_millis(20), handle.open_stream())
                .await
                .is_err()
        );
        let ownership = Ownership::new(OwnershipLimits {
            max_forward_streams_per_broker: 1,
            ..Default::default()
        });
        let manager = manager_with_handle(ownership.clone(), handle.clone());
        let bound = manager
            .register(ForwardRegister {
                protocol: ForwardProtocol::Udp,
                ..registration("blocked", ForwardRole::Listen)
            })
            .await
            .unwrap()
            .unwrap();
        let entry = record(&manager, "blocked", ForwardRole::Listen).await;
        let resources = resources(&entry);
        let socket = {
            let workers = resources.workers.lock().await;
            let Some(RetainedListener::Udp(socket)) = &workers.listener else {
                panic!("accepted UDP forward must own its socket");
            };
            assert_eq!(socket.local_addr().unwrap().to_string(), bound);
            Arc::downgrade(socket)
        };
        tokio::time::timeout(Duration::from_secs(1), manager.remove("blocked"))
            .await
            .unwrap();
        assert!(entry.closed.is_cancelled());
        assert!(
            socket.upgrade().is_none(),
            "remove must release the physical UDP socket"
        );
        ownership.reserve_forward("broker-test").unwrap();
        ownership.release_forward("broker-test");
        handle.close();
    }

    #[tokio::test]
    async fn detached_remove_keeps_retiring_children_and_quota_until_they_finish() {
        let manager = manager(1);
        manager
            .register(registration("retiring", ForwardRole::Listen))
            .await
            .unwrap()
            .unwrap();
        let entry = record(&manager, "retiring", ForwardRole::Listen).await;
        let listener = tcp_listener(&entry).await;
        let resources = resources(&entry);
        let (started_tx, started_rx) = oneshot::channel();
        let (release_tx, release_rx) = oneshot::channel();
        resources.workers.lock().await.children.spawn(async move {
            let _ = started_tx.send(());
            let _ = release_rx.await;
        });
        started_rx.await.unwrap();
        let detaching = tokio::spawn({
            let manager = manager.clone();
            async move { manager.release_all().await }
        });
        tokio::time::timeout(Duration::from_secs(1), async {
            loop {
                if matches!(&*entry.state(), ForwardState::Open(open) if open.detached_at.is_some())
                {
                    break;
                }
                tokio::task::yield_now().await;
            }
        })
        .await
        .unwrap();
        let removing = tokio::spawn({
            let manager = manager.clone();
            async move { manager.remove("retiring").await }
        });
        tokio::task::yield_now().await;
        assert!(!entry.closed.is_cancelled());
        assert!(manager.ownership.reserve_forward("broker-test").is_err());
        assert!(
            listener.upgrade().is_some(),
            "retiring children must retain the listener"
        );
        release_tx.send(()).unwrap();
        tokio::time::timeout(Duration::from_secs(1), detaching)
            .await
            .unwrap()
            .unwrap();
        tokio::time::timeout(Duration::from_secs(1), removing)
            .await
            .unwrap()
            .unwrap();
        assert!(entry.closed.is_cancelled());
        assert!(
            listener.upgrade().is_none(),
            "remove must release the physical listener"
        );
        manager.ownership.reserve_forward("broker-test").unwrap();
        manager.ownership.release_forward("broker-test");
    }

    #[tokio::test]
    async fn udp_peer_bind_failure_closes_the_lane_and_every_existing_peer() {
        let (client_io, server_io) = tokio::io::duplex(64 * 1024);
        let (client, _client_inbound, _) =
            remote_exec_mux::start_client(Box::new(client_io), Default::default());
        let (server, mut inbound, _) =
            remote_exec_mux::start_server(Box::new(server_io), Default::default());
        let destination = UdpSocket::bind("127.0.0.1:0").await.unwrap();
        let endpoint = destination.local_addr().unwrap().to_string();
        let mut lane = client.open_stream().await.unwrap();
        write_datagram(&mut lane, "first", b"one").await.unwrap();
        let stream = inbound.recv().await.unwrap();
        let lifetime = Arc::new(());
        let peer_lifetime = Arc::downgrade(&lifetime);
        let relay = tokio::spawn(UDP_PEER_LIFETIME.scope(
            lifetime,
            UDP_BIND_FAILURE_AFTER.scope(std::cell::Cell::new(1), async move {
                relay_udp_connect(
                    stream,
                    &endpoint,
                    2,
                    CancellationToken::new(),
                    Duration::from_secs(1),
                    &RelayDiagnostics::new("udp-test".into(), ForwardRole::Connect),
                )
                .await
            }),
        ));
        let mut bytes = [0u8; 32];
        let (length, _) =
            tokio::time::timeout(Duration::from_secs(1), destination.recv_from(&mut bytes))
                .await
                .unwrap()
                .unwrap();
        assert_eq!(&bytes[..length], b"one");
        assert_eq!(
            peer_lifetime.strong_count(),
            2,
            "the task-local scope and the existing peer each own a lifetime witness"
        );
        write_datagram(&mut lane, "second", b"two").await.unwrap();
        assert!(
            tokio::time::timeout(Duration::from_secs(1), relay)
                .await
                .unwrap()
                .unwrap()
                .is_err()
        );
        assert!(
            tokio::time::timeout(Duration::from_secs(1), read_frame(&mut lane))
                .await
                .unwrap()
                .is_err()
        );
        assert!(
            peer_lifetime.upgrade().is_none(),
            "failed lane must drop its existing peer socket"
        );
        client.close();
        server.close();
    }
    async fn exhaust_udp_receive_credit(
        sender: &UdpSocket,
        destination: SocketAddr,
        receiver: &MuxHandle,
        before: u64,
    ) {
        for _ in 0..5 {
            sender.send_to(&vec![7; 60_000], destination).await.unwrap();
            tokio::time::sleep(Duration::from_millis(5)).await;
        }
        let ready = remote_exec_test_support::test_helpers::poll_until_ready(
            Duration::from_secs(2),
            Duration::from_millis(5),
            || async { receiver.read_bytes() >= before + 256 * 1024 },
            || receiver.is_closed(),
        )
        .await;
        assert_eq!(
            ready,
            remote_exec_test_support::test_helpers::ReadinessWaitOutcome::Ready
        );
    }

    #[tokio::test]
    async fn udp_connect_keeps_reading_requests_while_replies_have_no_credit() {
        let (client_io, server_io) = tokio::io::duplex(64 * 1024);
        let mut config = yamux::Config::default();
        config.set_max_connection_receive_window(Some(512 * 256 * 1024));
        let (client, _, _) = remote_exec_mux::start_client(Box::new(client_io), config.clone());
        let (server, mut inbound, _) = remote_exec_mux::start_server(Box::new(server_io), config);
        let destination = UdpSocket::bind("127.0.0.1:0").await.unwrap();
        let endpoint = destination.local_addr().unwrap().to_string();
        let mut lane = client.open_stream().await.unwrap();
        write_datagram(&mut lane, "peer", b"start").await.unwrap();
        let stream = inbound.recv().await.unwrap();
        let cancel = CancellationToken::new();
        let task_cancel = cancel.clone();
        let relay = tokio::spawn(async move {
            relay_udp_connect(
                stream,
                &endpoint,
                4,
                task_cancel,
                Duration::from_secs(1),
                &RelayDiagnostics::new("udp-pressure".into(), ForwardRole::Connect),
            )
            .await
        });
        let mut bytes = [0u8; 64];
        let (_, peer) =
            tokio::time::timeout(Duration::from_secs(2), destination.recv_from(&mut bytes))
                .await
                .unwrap()
                .unwrap();
        let before = client.read_bytes();
        exhaust_udp_receive_credit(&destination, peer, &client, before).await;
        write_datagram(&mut lane, "peer", b"request while reply blocked")
            .await
            .unwrap();
        let (length, _) =
            tokio::time::timeout(Duration::from_secs(2), destination.recv_from(&mut bytes))
                .await
                .expect("outgoing credit must not stop incoming UDP requests")
                .unwrap();
        assert_eq!(&bytes[..length], b"request while reply blocked");
        cancel.cancel();
        tokio::time::timeout(Duration::from_secs(2), relay)
            .await
            .unwrap()
            .unwrap()
            .unwrap();
        client.close();
        server.close();
        tokio::join!(client.wait_closed(), server.wait_closed());
    }

    #[tokio::test]
    async fn udp_listener_keeps_delivering_replies_while_packets_have_no_credit() {
        let (client_io, server_io) = tokio::io::duplex(64 * 1024);
        let mut config = yamux::Config::default();
        config.set_max_connection_receive_window(Some(512 * 256 * 1024));
        let (client, mut inbound, _) =
            remote_exec_mux::start_client(Box::new(client_io), config.clone());
        let (server, _, _) = remote_exec_mux::start_server(Box::new(server_io), config);
        let socket = Arc::new(UdpSocket::bind("127.0.0.1:0").await.unwrap());
        let address = socket.local_addr().unwrap();
        let cancel = CancellationToken::new();
        let relay = tokio::spawn(run_udp_listener(
            Arc::new(server.clone()),
            0,
            Arc::new(RelayDiagnostics::new(
                "udp-pressure".into(),
                ForwardRole::Listen,
            )),
            socket,
            cancel.clone(),
        ));
        let mut lane = inbound.recv().await.unwrap();
        assert_eq!(
            read_frame(&mut lane).await.unwrap().0,
            MessageKind::ForwardAccept
        );
        let native = UdpSocket::bind("127.0.0.1:0").await.unwrap();
        let before = client.read_bytes();
        exhaust_udp_receive_credit(&native, address, &client, before).await;
        write_datagram(
            &mut lane,
            &native.local_addr().unwrap().to_string(),
            b"reply while packet blocked",
        )
        .await
        .unwrap();
        let mut bytes = [0u8; 64];
        let (length, _) =
            tokio::time::timeout(Duration::from_secs(2), native.recv_from(&mut bytes))
                .await
                .expect("outgoing credit must not stop incoming UDP replies")
                .unwrap();
        assert_eq!(&bytes[..length], b"reply while packet blocked");
        cancel.cancel();
        tokio::time::timeout(Duration::from_secs(2), relay)
            .await
            .unwrap()
            .unwrap()
            .unwrap();
        client.close();
        server.close();
        tokio::join!(client.wait_closed(), server.wait_closed());
    }
}

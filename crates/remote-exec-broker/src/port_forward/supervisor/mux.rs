//! Yamux forwarding setup for targets that have a mux link.

use std::sync::Arc;
use std::time::Duration;

use remote_exec_mux::write_json;
use remote_exec_proto::error::Error as DomainError;
use remote_exec_proto::generated::contract::MessageKind;
use remote_exec_proto::port_forward::{
    ForwardId, PortForwardProtoError, ensure_nonzero_connect_endpoint, normalize_endpoint,
};
use remote_exec_proto::public::{
    ForwardPortLimitSummary, ForwardPortProtocol as PublicForwardPortProtocol, ForwardPortSideRole,
    ForwardPortSpec,
};
use remote_exec_proto::rpc::RpcErrorCode;
use remote_exec_proto::wire_contract::{
    ForwardDial, ForwardProtocol, ForwardRegister, ForwardRole,
};
use tokio::sync::mpsc;
use tokio_util::sync::CancellationToken;

use super::super::side::SideHandle;
use super::super::store::{OpenForwardReservation, PortForwardRecord, PortForwardStore};
use super::OpenedForward;

const RECONNECT_POLL: Duration = Duration::from_millis(200);
const RECONNECT_RETRY: Duration = Duration::from_millis(500);

struct MuxForwardRegistration {
    forward_id: ForwardId,
    public_protocol: PublicForwardPortProtocol,
    protocol: ForwardProtocol,
    listen_endpoint: String,
    connect_endpoint: String,
    max_streams: u32,
}

fn invalid_endpoint_error(error: PortForwardProtoError) -> anyhow::Error {
    anyhow::Error::new(DomainError::new(
        RpcErrorCode::InvalidEndpoint,
        error.to_string(),
    ))
}

pub(super) async fn open_mux_forward(
    reservation: OpenForwardReservation,
    limits: ForwardPortLimitSummary,
    listen_side: SideHandle,
    connect_side: SideHandle,
    spec: &ForwardPortSpec,
    store: PortForwardStore,
) -> anyhow::Result<Option<OpenedForward>> {
    let Some(listen_link) = listen_side.daemon_link() else {
        return Ok(None);
    };
    let Some(connect_link) = connect_side.daemon_link() else {
        return Ok(None);
    };
    let mut listen_endpoint =
        normalize_endpoint(&spec.listen_endpoint).map_err(invalid_endpoint_error)?;
    let connect_endpoint =
        ensure_nonzero_connect_endpoint(&spec.connect_endpoint).map_err(invalid_endpoint_error)?;
    let forward_id = reservation.forward_id().clone();
    let protocol = spec.protocol;
    let wire_protocol = match protocol {
        PublicForwardPortProtocol::Tcp => ForwardProtocol::Tcp,
        PublicForwardPortProtocol::Udp => ForwardProtocol::Udp,
    };
    let max_streams = u32::try_from(limits.max_active_tcp_streams).unwrap_or(u32::MAX);

    let (inbound_tx, inbound_rx) = mpsc::channel(64);
    listen_link
        .add_forward_route(forward_id.as_str().to_string(), inbound_tx.clone())
        .await;

    let listen_registration = ForwardRegister {
        forward_id: forward_id.as_str().to_string(),
        role: ForwardRole::Listen,
        protocol: wire_protocol,
        listen_endpoint: listen_endpoint.clone(),
        connect_endpoint: connect_endpoint.clone(),
    };
    match listen_link.register_forward(&listen_registration).await {
        Ok(bound) => {
            if let Some(bound) = bound {
                listen_endpoint = bound;
            }
        }
        Err(error) => {
            listen_link.remove_forward_route(forward_id.as_str()).await;
            return Err(error.into_anyhow());
        }
    }

    let connect_registration = ForwardRegister {
        forward_id: forward_id.as_str().to_string(),
        role: ForwardRole::Connect,
        protocol: wire_protocol,
        listen_endpoint: listen_endpoint.clone(),
        connect_endpoint: connect_endpoint.clone(),
    };
    if let Err(error) = connect_link.register_forward(&connect_registration).await {
        let _ = listen_link.remove_forward(forward_id.as_str()).await;
        listen_link.remove_forward_route(forward_id.as_str()).await;
        return Err(error.into_anyhow());
    }

    let registration = MuxForwardRegistration {
        forward_id: forward_id.clone(),
        public_protocol: protocol,
        protocol: wire_protocol,
        listen_endpoint: listen_endpoint.clone(),
        connect_endpoint: connect_endpoint.clone(),
        max_streams,
    };
    let cancel = CancellationToken::new();
    let task = tokio::spawn(run_mux_forward(
        listen_side.clone(),
        connect_side.clone(),
        registration,
        inbound_tx,
        inbound_rx,
        cancel.clone(),
        store,
        limits.max_reconnecting_forwards,
    ));

    let entry = remote_exec_proto::public::ForwardPortEntry::new_open(
        forward_id,
        listen_side.name().to_string(),
        listen_endpoint,
        connect_side.name().to_string(),
        connect_endpoint,
        protocol,
        limits,
    );
    let record = PortForwardRecord::new(entry, cancel, listen_side.owner(), connect_side.owner());
    record.set_task(task).await;
    Ok(Some(OpenedForward::from_mux(record, reservation)))
}

#[allow(clippy::too_many_arguments, reason = "forward task state is explicit")]
async fn run_mux_forward(
    listen_side: SideHandle,
    connect_side: SideHandle,
    registration: MuxForwardRegistration,
    inbound_tx: mpsc::Sender<crate::daemon_link::InboundForward>,
    mut inbound: mpsc::Receiver<crate::daemon_link::InboundForward>,
    cancel: CancellationToken,
    store: PortForwardStore,
    max_reconnecting: usize,
) {
    let forward_id = registration.forward_id.as_str().to_string();
    if !wait_for_forward_entry(&store, &forward_id, &cancel).await {
        cleanup_forward(&forward_id, &listen_side, &connect_side).await;
        return;
    }
    for (side, role, detail) in [
        (
            &listen_side,
            ForwardPortSideRole::Listen,
            "listen link unavailable",
        ),
        (
            &connect_side,
            ForwardPortSideRole::Connect,
            "connect link unavailable",
        ),
    ] {
        if side.daemon_link().is_none_or(|link| link.is_closed()) {
            if let Err(error) = store
                .mark_reconnecting(
                    forward_id.as_str(),
                    role,
                    detail.to_string(),
                    max_reconnecting,
                )
                .await
            {
                tracing::debug!(forward_id = %forward_id, %error, "mux forward reconnect budget");
            }
        }
    }
    loop {
        let Some(listen_link) = wait_for_link(&listen_side, &cancel, &mut inbound).await else {
            cleanup_forward(&forward_id, &listen_side, &connect_side).await;
            break;
        };
        let Some(connect_link) = wait_for_link(&connect_side, &cancel, &mut inbound).await else {
            cleanup_forward(&forward_id, &listen_side, &connect_side).await;
            break;
        };

        listen_link
            .add_forward_route(forward_id.clone(), inbound_tx.clone())
            .await;
        // Re-register both sides on every reconnect pass. Re-registration is
        // idempotent for an unchanged registration, so a healthy listener is
        // not rebound, while a lost side is restored on its new link.
        if let Err(error) = register_pair(&listen_link, &connect_link, &registration).await {
            tracing::debug!(
                forward_id = %forward_id,
                %error,
                "mux forward re-registration failed; retrying"
            );
            tokio::select! {
                _ = cancel.cancelled() => {
                    listen_link.remove_forward_route(forward_id.as_str()).await;
                    let _ = listen_link.remove_forward(forward_id.as_str()).await;
                    let _ = connect_link.remove_forward(forward_id.as_str()).await;
                    break;
                }
                _ = tokio::time::sleep(RECONNECT_RETRY) => {}
            }
            continue;
        }
        store
            .mark_ready(forward_id.as_str(), ForwardPortSideRole::Listen)
            .await;
        store
            .mark_ready(forward_id.as_str(), ForwardPortSideRole::Connect)
            .await;

        let ended = run_relay(
            listen_link.clone(),
            connect_link.clone(),
            forward_id.clone(),
            u64::from(registration.max_streams),
            registration.public_protocol,
            &mut inbound,
            cancel.clone(),
            store.clone(),
        )
        .await;

        if cancel.is_cancelled() || ended == RelayEnd::Cancelled {
            listen_link.remove_forward_route(forward_id.as_str()).await;
            let _ = listen_link.remove_forward(forward_id.as_str()).await;
            let _ = connect_link.remove_forward(forward_id.as_str()).await;
            break;
        }

        let listen_lost = listen_link.is_closed();
        let connect_lost = connect_link.is_closed();
        if listen_lost {
            listen_link.remove_forward_route(forward_id.as_str()).await;
        }
        if listen_lost {
            if let Err(error) = store
                .mark_reconnecting(
                    forward_id.as_str(),
                    ForwardPortSideRole::Listen,
                    "listen link lost".to_string(),
                    max_reconnecting,
                )
                .await
            {
                fail_reconnect(
                    &store,
                    &forward_id,
                    &listen_link,
                    &connect_link,
                    error,
                    listen_lost,
                    connect_lost,
                )
                .await;
                break;
            }
        }
        if connect_lost {
            if let Err(error) = store
                .mark_reconnecting(
                    forward_id.as_str(),
                    ForwardPortSideRole::Connect,
                    "connect link lost".to_string(),
                    max_reconnecting,
                )
                .await
            {
                fail_reconnect(
                    &store,
                    &forward_id,
                    &listen_link,
                    &connect_link,
                    error,
                    listen_lost,
                    connect_lost,
                )
                .await;
                break;
            }
        }
        if !listen_lost && !connect_lost {
            // The relay ended without a closed link. Reconcile both sides on
            // the next pass rather than leaving the forward looking ready.
            let mut budget_error = None;
            for role in [ForwardPortSideRole::Listen, ForwardPortSideRole::Connect] {
                if let Err(error) = store
                    .mark_reconnecting(
                        forward_id.as_str(),
                        role,
                        "mux relay ended".to_string(),
                        max_reconnecting,
                    )
                    .await
                {
                    budget_error = Some(error);
                    break;
                }
            }
            if let Some(error) = budget_error {
                fail_reconnect(
                    &store,
                    &forward_id,
                    &listen_link,
                    &connect_link,
                    error,
                    listen_lost,
                    connect_lost,
                )
                .await;
                break;
            }
        }
        tracing::info!(forward_id = %forward_id, "mux forward waiting for a new link");
    }
}

#[allow(clippy::too_many_arguments, reason = "reconnect cleanup is explicit")]
async fn fail_reconnect(
    store: &PortForwardStore,
    forward_id: &str,
    listen_link: &Arc<crate::daemon_link::DaemonLink>,
    connect_link: &Arc<crate::daemon_link::DaemonLink>,
    error: anyhow::Error,
    listen_lost: bool,
    connect_lost: bool,
) {
    if !listen_lost {
        let _ = listen_link.remove_forward(forward_id).await;
    }
    if !connect_lost {
        let _ = connect_link.remove_forward(forward_id).await;
    }
    listen_link.remove_forward_route(forward_id).await;
    store
        .mark_failed(forward_id, format!("reconnect failed: {error}"))
        .await;
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum RelayEnd {
    Cancelled,
    LinkLost,
}

async fn register_pair(
    listen_link: &Arc<crate::daemon_link::DaemonLink>,
    connect_link: &Arc<crate::daemon_link::DaemonLink>,
    registration: &MuxForwardRegistration,
) -> anyhow::Result<()> {
    let listen_registration = ForwardRegister {
        forward_id: registration.forward_id.as_str().to_string(),
        role: ForwardRole::Listen,
        protocol: registration.protocol,
        listen_endpoint: registration.listen_endpoint.clone(),
        connect_endpoint: registration.connect_endpoint.clone(),
    };
    listen_link
        .register_forward(&listen_registration)
        .await
        .map_err(|error| error.into_anyhow())?;
    let connect_registration = ForwardRegister {
        forward_id: registration.forward_id.as_str().to_string(),
        role: ForwardRole::Connect,
        protocol: registration.protocol,
        listen_endpoint: registration.listen_endpoint.clone(),
        connect_endpoint: registration.connect_endpoint.clone(),
    };
    if let Err(error) = connect_link.register_forward(&connect_registration).await {
        let _ = listen_link
            .remove_forward(registration.forward_id.as_str())
            .await;
        return Err(error.into_anyhow());
    }
    Ok(())
}

async fn wait_for_link(
    side: &SideHandle,
    cancel: &CancellationToken,
    inbound: &mut mpsc::Receiver<crate::daemon_link::InboundForward>,
) -> Option<Arc<crate::daemon_link::DaemonLink>> {
    loop {
        if let Some(link) = side.daemon_link().filter(|link| !link.is_closed()) {
            return Some(link);
        }
        tokio::select! {
            _ = cancel.cancelled() => return None,
            _ = inbound.recv() => {
                // Drop accepts that arrive while this forward is waiting for
                // its missing link instead of blocking the shared dispatcher.
            }
            _ = tokio::time::sleep(RECONNECT_POLL) => {}
        }
    }
}

async fn wait_for_forward_entry(
    store: &PortForwardStore,
    forward_id: &str,
    cancel: &CancellationToken,
) -> bool {
    for _ in 0..200 {
        if store.exists(forward_id).await {
            return true;
        }
        tokio::select! {
            _ = cancel.cancelled() => return false,
            _ = tokio::time::sleep(std::time::Duration::from_millis(5)) => {}
        }
    }
    false
}

async fn cleanup_forward(forward_id: &str, listen_side: &SideHandle, connect_side: &SideHandle) {
    if let Some(link) = listen_side.daemon_link().filter(|link| !link.is_closed()) {
        link.remove_forward_route(forward_id).await;
        let _ = link.remove_forward(forward_id).await;
    }
    if let Some(link) = connect_side.daemon_link().filter(|link| !link.is_closed()) {
        let _ = link.remove_forward(forward_id).await;
    }
}

struct ActiveStreamGuard {
    store: PortForwardStore,
    forward_id: String,
}

impl Drop for ActiveStreamGuard {
    fn drop(&mut self) {
        let store = self.store.clone();
        let forward_id = self.forward_id.clone();
        tokio::spawn(async move {
            store.release_active_tcp_stream(forward_id.as_str()).await;
        });
    }
}

#[allow(clippy::too_many_arguments, reason = "relay state is explicit")]
async fn run_relay(
    listen_link: Arc<crate::daemon_link::DaemonLink>,
    connect_link: Arc<crate::daemon_link::DaemonLink>,
    forward_id: String,
    max_streams: u64,
    protocol: PublicForwardPortProtocol,
    inbound: &mut mpsc::Receiver<crate::daemon_link::InboundForward>,
    cancel: CancellationToken,
    store: PortForwardStore,
) -> RelayEnd {
    let mut link_state = listen_link.state();
    let mut connect_state = connect_link.state();
    match protocol {
        PublicForwardPortProtocol::Tcp => loop {
            let inbound = tokio::select! {
                _ = cancel.cancelled() => return RelayEnd::Cancelled,
                changed = link_state.changed() => {
                    if changed.is_err()
                        || matches!(&*link_state.borrow(), remote_exec_mux::MuxState::Closed(_))
                    {
                        return RelayEnd::LinkLost;
                    }
                    continue;
                }
                changed = connect_state.changed() => {
                    if changed.is_err()
                        || matches!(&*connect_state.borrow(), remote_exec_mux::MuxState::Closed(_))
                    {
                        return RelayEnd::LinkLost;
                    }
                    continue;
                }
                inbound = inbound.recv() => inbound,
            };
            let Some(inbound) = inbound else {
                return RelayEnd::LinkLost;
            };
            if !store
                .try_reserve_active_tcp_stream(forward_id.as_str(), max_streams)
                .await
            {
                store
                    .record_dropped_tcp_streams(forward_id.as_str(), 1)
                    .await;
                continue;
            }
            let connect_link = connect_link.clone();
            let dial_forward_id = inbound.accept.forward_id.clone();
            let relay_cancel = cancel.clone();
            let active_forward_id = forward_id.clone();
            let active_store = store.clone();
            tokio::spawn(async move {
                let _active = ActiveStreamGuard {
                    store: active_store,
                    forward_id: active_forward_id,
                };
                let mut dialed = match connect_link.open_stream().await {
                    Ok(stream) => stream,
                    Err(error) => {
                        tracing::debug!(%error, "mux forward dial stream open failed");
                        return;
                    }
                };
                if let Err(error) = write_json(
                    &mut dialed,
                    MessageKind::ForwardDial,
                    &ForwardDial {
                        forward_id: dial_forward_id,
                        stream_seq: inbound.accept.stream_seq,
                        peer: inbound.accept.peer,
                    },
                )
                .await
                {
                    tracing::debug!(%error, "mux forward dial preface failed");
                    return;
                }
                let mut stream = inbound.stream;
                tokio::select! {
                    _ = relay_cancel.cancelled() => {}
                    result = tokio::io::copy_bidirectional(&mut stream, &mut dialed) => {
                        if let Err(error) = result {
                            tracing::debug!(%error, "mux TCP forward ended");
                        }
                    }
                }
            });
        },
        PublicForwardPortProtocol::Udp => loop {
            let inbound = tokio::select! {
                _ = cancel.cancelled() => return RelayEnd::Cancelled,
                changed = link_state.changed() => {
                    if changed.is_err()
                        || matches!(&*link_state.borrow(), remote_exec_mux::MuxState::Closed(_))
                    {
                        return RelayEnd::LinkLost;
                    }
                    continue;
                }
                changed = connect_state.changed() => {
                    if changed.is_err()
                        || matches!(&*connect_state.borrow(), remote_exec_mux::MuxState::Closed(_))
                    {
                        return RelayEnd::LinkLost;
                    }
                    continue;
                }
                inbound = inbound.recv() => inbound,
            };
            let Some(inbound) = inbound else {
                return RelayEnd::LinkLost;
            };
            let mut dialed = match connect_link.open_stream().await {
                Ok(stream) => stream,
                Err(error) => {
                    tracing::debug!(%error, "mux UDP forward dial stream open failed");
                    return RelayEnd::LinkLost;
                }
            };
            if let Err(error) = write_json(
                &mut dialed,
                MessageKind::ForwardDial,
                &ForwardDial {
                    forward_id: inbound.accept.forward_id.clone(),
                    stream_seq: 0,
                    peer: String::new(),
                },
            )
            .await
            {
                tracing::debug!(%error, "mux UDP forward dial preface failed");
                return RelayEnd::LinkLost;
            }
            let mut stream = inbound.stream;
            let result = tokio::select! {
                _ = cancel.cancelled() => return RelayEnd::Cancelled,
                changed = link_state.changed() => {
                    if changed.is_err()
                        || matches!(&*link_state.borrow(), remote_exec_mux::MuxState::Closed(_))
                    {
                        return RelayEnd::LinkLost;
                    }
                    continue;
                }
                changed = connect_state.changed() => {
                    if changed.is_err()
                        || matches!(&*connect_state.borrow(), remote_exec_mux::MuxState::Closed(_))
                    {
                        return RelayEnd::LinkLost;
                    }
                    continue;
                }
                result = tokio::io::copy_bidirectional(&mut stream, &mut dialed) => result,
            };
            if let Err(error) = result {
                tracing::debug!(%error, "mux UDP forward ended");
            }
            return RelayEnd::LinkLost;
        },
    }
}

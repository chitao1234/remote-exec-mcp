//! One forward owner runs setup, relay/recovery, and final cleanup.
use std::panic::AssertUnwindSafe;
use std::sync::Arc;
use std::time::Duration;

use futures_util::FutureExt;
use remote_exec_mux::write_message;
use remote_exec_proto::error::Error as DomainError;
use remote_exec_proto::generated::messages::message as msg;
use remote_exec_proto::port_forward::{
    ForwardId, PortForwardProtoError, ensure_nonzero_connect_endpoint, normalize_endpoint,
};
use remote_exec_proto::public::{
    ForwardCleanupResult, ForwardPortProtocol as PublicForwardPortProtocol, ForwardPortSpec,
    ForwardUnconfirmed,
};
use remote_exec_proto::rpc::RpcErrorCode;
use remote_exec_proto::wire_contract::{
    ForwardDial, ForwardProtocol, ForwardRegister, ForwardRole,
};
use tokio::sync::{mpsc, oneshot};
use tokio_util::sync::CancellationToken;

use super::super::BrokerPortForwardLimits;
use super::super::side::SideHandle;
use super::super::store::{FinishReason, OpenForwardReservation, PortForwardStore, RelayBinding};

use crate::target::InstanceConnection;

const RECONNECT_RETRY: Duration = Duration::from_millis(500);

/// A UDP pair is usable only once both actual data streams exist. It is moved
/// directly from preparation into the relay, never recreated after Ready.
struct PreparedUdp {
    accepted_abort: remote_exec_mux::StreamAbortGuard,
    accepted: remote_exec_mux::MuxStream,
    dialed: crate::daemon_link::TrackedMuxStream,
}

struct MuxForwardRegistration {
    forward_id: ForwardId,
    public_protocol: PublicForwardPortProtocol,
    protocol: ForwardProtocol,
    listen_endpoint: String,
    connect_endpoint: String,
    max_streams: u64,
}

/// These receipts outlive the caught work future. An interrupted setup still
/// leaves the same owner enough material to remove its possible side effects.
#[derive(Default)]
struct RegistrationReceipts {
    listen: Option<Arc<crate::daemon_link::DaemonLink>>,
    connect: Option<Arc<crate::daemon_link::DaemonLink>>,
}

pub(crate) fn normalize_spec(spec: &ForwardPortSpec) -> anyhow::Result<ForwardPortSpec> {
    let invalid = |error: PortForwardProtoError| {
        anyhow::Error::new(DomainError::new(
            RpcErrorCode::InvalidEndpoint,
            error.to_string(),
        ))
    };
    Ok(ForwardPortSpec {
        listen_endpoint: normalize_endpoint(&spec.listen_endpoint).map_err(invalid)?,
        connect_endpoint: ensure_nonzero_connect_endpoint(&spec.connect_endpoint)
            .map_err(invalid)?,
        protocol: spec.protocol,
    })
}

pub(super) async fn open_mux_forward(
    reservation: OpenForwardReservation,
    limits: BrokerPortForwardLimits,
    listen_side: SideHandle,
    connect_side: SideHandle,
    spec: &ForwardPortSpec,
    store: PortForwardStore,
) -> anyhow::Result<()> {
    let listen_link = listen_side
        .daemon_link()
        .ok_or_else(|| unavailable(&listen_side, "listen link unavailable"))?;
    let connect_link = if listen_side.same_owner(&connect_side) {
        listen_link.clone()
    } else {
        connect_side
            .daemon_link()
            .ok_or_else(|| unavailable(&connect_side, "connect link unavailable"))?
    };
    let (forward_id, cancel) = reservation.start()?;
    let (prepared_tx, prepared_rx) = oneshot::channel();
    let mut registration = MuxForwardRegistration {
        forward_id: forward_id.clone(),
        public_protocol: spec.protocol,
        protocol: match spec.protocol {
            PublicForwardPortProtocol::Tcp => ForwardProtocol::Tcp,
            PublicForwardPortProtocol::Udp => ForwardProtocol::Udp,
        },
        listen_endpoint: spec.listen_endpoint.clone(),
        connect_endpoint: spec.connect_endpoint.clone(),
        max_streams: limits.max_active_tcp_streams_per_forward,
    };
    tokio::spawn(async move {
        let mut receipts = RegistrationReceipts::default();
        let (inbound_tx, mut inbound) = mpsc::channel(64);
        // Kept outside caught work: even unwinding a pump cannot detach children.
        let mut children = tokio::task::JoinSet::new();
        let work = async {
            let setup = prepare_pair(
                &listen_link,
                &connect_link,
                &listen_side,
                &connect_side,
                &mut registration,
                &mut receipts,
                &inbound_tx,
                &mut inbound,
                &cancel,
            )
            .await;
            let mut udp = match setup {
                Ok(udp) => {
                    if !store.activate(
                        &forward_id,
                        registration.listen_endpoint.clone(),
                        RelayBinding {
                            listen: listen_link.clone(),
                            connect: connect_link.clone(),
                        },
                    ) {
                        let _ = prepared_tx.send(Err(DomainError::new(
                            RpcErrorCode::ForwardUnavailable,
                            "forward setup was cancelled",
                        )));
                        return Ok(());
                    }
                    if prepared_tx.send(Ok(())).is_err() {
                        store.begin_close(&forward_id, FinishReason::AbandonedOpening);
                    }
                    udp
                }
                Err(error) => {
                    let error = domain_error(&error);
                    store.begin_close(&forward_id, FinishReason::Failed(error.clone()));
                    let _ = prepared_tx.send(Err(error));
                    return Ok(());
                }
            };
            let mut pair = RelayBinding {
                listen: listen_link,
                connect: connect_link,
            };
            loop {
                // The initial pair runs directly; there is no second register or
                // publication gate between a prepared listener and its data.
                let ended = run_relay(
                    pair.listen.clone(),
                    pair.connect.clone(),
                    forward_id.as_str().to_owned(),
                    registration.max_streams,
                    registration.public_protocol,
                    &mut inbound,
                    cancel.clone(),
                    store.clone(),
                    &mut children,
                    udp.take(),
                )
                .await;
                if ended == RelayEnd::Cancelled || cancel.is_cancelled() {
                    return Ok(());
                }
                store.reconnecting(
                    &forward_id,
                    DomainError::new(
                        RpcErrorCode::ForwardUnavailable,
                        "forward relay ended; waiting for a usable connection",
                    ),
                );
                loop {
                    let Some(RelayBinding { listen, connect }) =
                        wait_for_links(&listen_side, &connect_side, &cancel).await?
                    else {
                        return Ok(());
                    };
                    match prepare_pair(
                        &listen,
                        &connect,
                        &listen_side,
                        &connect_side,
                        &mut registration,
                        &mut receipts,
                        &inbound_tx,
                        &mut inbound,
                        &cancel,
                    )
                    .await
                    {
                        Ok(prepared_udp) => {
                            udp = prepared_udp;
                            pair = RelayBinding { listen, connect };
                            if !store.activate(
                                &forward_id,
                                registration.listen_endpoint.clone(),
                                pair.clone(),
                            ) {
                                return Ok(());
                            }
                            break;
                        }
                        Err(error) => {
                            if cancel.is_cancelled() {
                                return Ok(());
                            }
                            store.reconnecting(&forward_id, domain_error(&error));
                            tracing::error!(%forward_id, error = %format_args!("{error:#}"), "forward registration failed; retrying");
                            let mut listen_changes = listen_side.watch();
                            let mut connect_changes = connect_side.watch();
                            tokio::select! {
                                _ = cancel.cancelled() => return Ok(()),
                                _ = listen_changes.changed() => {},
                                _ = connect_changes.changed() => {},
                                _ = tokio::time::sleep(RECONNECT_RETRY) => {},
                            }
                        }
                    }
                }
            }
        };
        let result: anyhow::Result<()> = match AssertUnwindSafe(work).catch_unwind().await {
            Ok(result) => result,
            Err(payload) => Err(DomainError::new(
                RpcErrorCode::Internal,
                format!(
                    "forward owner panicked: {}",
                    remote_exec_util::panic_message(payload.as_ref())
                ),
            )
            .into()),
        };
        match result {
            Ok(()) => store.begin_close(&forward_id, FinishReason::RequestedClose),
            Err(error) => {
                tracing::error!(%forward_id, error = %format_args!("{error:#}"), "forward owner failed");
                store.begin_close(&forward_id, FinishReason::Failed(domain_error(&error)));
            }
        }
        children.abort_all();
        while let Some(result) = children.join_next().await {
            if let Err(error) = result {
                if !error.is_cancelled() {
                    tracing::error!(%forward_id, error = %format_args!("{error:#}"), "forward child panicked during shutdown");
                }
            }
        }
        drop(inbound);
        drop(inbound_tx);
        // Release actual local relay resources before giving up the live slot.
        // Target owners use the same deadline for remote cleanup.
        let cleanup_error = cleanup_forward(
            &forward_id,
            &listen_side,
            &connect_side,
            receipts,
            store.close_deadline(&forward_id),
            &registration,
        )
        .await;
        store.finished(&forward_id, cleanup_error);
    });
    prepared_rx.await.map_err(|_| {
        DomainError::new(
            RpcErrorCode::Internal,
            "forward setup owner ended before returning a result",
        )
    })??;
    Ok(())
}

fn domain_error(error: &anyhow::Error) -> DomainError {
    error
        .downcast_ref::<DomainError>()
        .cloned()
        .unwrap_or_else(|| DomainError::new(RpcErrorCode::ForwardUnavailable, format!("{error:#}")))
}

fn unavailable(side: &SideHandle, message: &str) -> DomainError {
    DomainError::new(RpcErrorCode::ForwardUnavailable, message).with_target(side.name())
}

#[allow(
    clippy::too_many_arguments,
    reason = "preparation owns its concrete resources"
)]
async fn prepare_pair(
    listen: &Arc<crate::daemon_link::DaemonLink>,
    connect: &Arc<crate::daemon_link::DaemonLink>,
    listen_side: &SideHandle,
    connect_side: &SideHandle,
    registration: &mut MuxForwardRegistration,
    receipts: &mut RegistrationReceipts,
    inbound_tx: &mpsc::Sender<crate::daemon_link::InboundForward>,
    inbound: &mut mpsc::Receiver<crate::daemon_link::InboundForward>,
    cancel: &CancellationToken,
) -> anyhow::Result<Option<PreparedUdp>> {
    let timeout = listen_side
        .setup_timeout()
        .min(connect_side.setup_timeout());
    let setup = async {
        register_pair(
            listen,
            connect,
            listen_side,
            connect_side,
            registration,
            receipts,
            inbound_tx,
            cancel,
        )
        .await?;
        if registration.public_protocol == PublicForwardPortProtocol::Tcp {
            return Ok(None);
        }
        let mut listen_state = listen.state();
        let mut connect_state = connect.state();
        let accepted = loop {
            if listen.is_closed() || connect.is_closed() {
                return Err(DomainError::new(
                    RpcErrorCode::ForwardUnavailable,
                    "UDP connection ended during lane preparation",
                )
                .into());
            }
            tokio::select! {
                inbound = inbound.recv() => break inbound.ok_or_else(|| DomainError::new(RpcErrorCode::ForwardUnavailable, "UDP listener ended before opening its data lane"))?,
                changed = listen_state.changed() => { changed?; },
                changed = connect_state.changed() => { changed?; },
            }
        };
        let mut dialed = connect.open_stream().await?;
        let dial = ForwardDial {
            forward_id: registration.forward_id.as_str().to_owned(),
            stream_seq: 0,
            peer: String::new(),
        };
        write_message::<msg::ForwardDial>(&mut dialed, &dial).await?;
        Ok(Some(PreparedUdp {
            accepted: accepted.stream,
            dialed,
            accepted_abort: accepted.abort,
        }))
    };
    tokio::select! {
        biased;
        _ = cancel.cancelled() => Err(DomainError::new(RpcErrorCode::ForwardUnavailable, "forward preparation was cancelled").into()),
        result = tokio::time::timeout(timeout, setup) => result.map_err(|_| DomainError::new(RpcErrorCode::RequestTimeout, "forward data lane preparation timed out"))?,
    }
}

#[allow(
    clippy::too_many_arguments,
    reason = "registration resources are owned explicitly"
)]
async fn register_pair(
    listen: &Arc<crate::daemon_link::DaemonLink>,
    connect: &Arc<crate::daemon_link::DaemonLink>,
    listen_side: &SideHandle,
    connect_side: &SideHandle,
    registration: &mut MuxForwardRegistration,
    receipts: &mut RegistrationReceipts,
    inbound: &mpsc::Sender<crate::daemon_link::InboundForward>,
    cancel: &CancellationToken,
) -> anyhow::Result<()> {
    anyhow::ensure!(!cancel.is_cancelled(), "forward setup was cancelled");
    let request = |role| ForwardRegister {
        forward_id: registration.forward_id.as_str().to_owned(),
        role,
        protocol: registration.protocol,
        listen_endpoint: registration.listen_endpoint.clone(),
        connect_endpoint: registration.connect_endpoint.clone(),
    };
    connect_side.validate_link(connect)?;
    receipts.connect = Some(connect.clone());
    connect
        .register_forward(&request(ForwardRole::Connect))
        .await
        .map_err(|error| error.into_anyhow())?;
    anyhow::ensure!(!cancel.is_cancelled(), "forward setup was cancelled");
    listen_side.validate_link(listen)?;
    if let Some(old) = &receipts.listen {
        if !Arc::ptr_eq(old, listen) {
            old.remove_forward_route(registration.forward_id.as_str())
                .await;
        }
    }
    receipts.listen = Some(listen.clone());
    listen
        .add_forward_route(registration.forward_id.as_str().to_owned(), inbound.clone())
        .await;
    if let Some(endpoint) = listen
        .register_forward(&request(ForwardRole::Listen))
        .await
        .map_err(|error| error.into_anyhow())?
    {
        registration.listen_endpoint = endpoint;
    }
    anyhow::ensure!(!cancel.is_cancelled(), "forward setup was cancelled");
    Ok(())
}

async fn wait_for_links(
    listen: &SideHandle,
    connect: &SideHandle,
    cancel: &CancellationToken,
) -> anyhow::Result<Option<RelayBinding>> {
    fn ready(side: &SideHandle) -> anyhow::Result<Option<Arc<crate::daemon_link::DaemonLink>>> {
        match side.instance_connection() {
            InstanceConnection::Connected(link, _) => Ok(Some(link)),
            InstanceConnection::Unavailable => Ok(None),
            InstanceConnection::Restarted => {
                Err(unavailable(side, "forward daemon instance changed").into())
            }
            InstanceConnection::Rebound => {
                Err(unavailable(side, "forward target selected another daemon").into())
            }
        }
    }

    let mut listen_changes = listen.watch();
    let mut connect_changes = connect.watch();
    loop {
        if cancel.is_cancelled() {
            return Ok(None);
        }
        let listen_link = ready(listen)?;
        let connect_link = if listen.same_owner(connect) {
            listen_link.clone()
        } else {
            ready(connect)?
        };
        if let (Some(listen), Some(connect)) = (listen_link, connect_link) {
            return Ok(Some(RelayBinding { listen, connect }));
        }
        tokio::select! {
            _ = cancel.cancelled() => return Ok(None),
            changed = listen_changes.changed() => changed?,
            changed = connect_changes.changed() => changed?,
        }
    }
}

async fn cleanup_forward(
    id: &ForwardId,
    listen: &SideHandle,
    connect: &SideHandle,
    receipts: RegistrationReceipts,
    deadline: tokio::time::Instant,
    registration: &MuxForwardRegistration,
) -> Option<ForwardCleanupResult> {
    if let Some(link) = &receipts.listen {
        link.remove_forward_route(id.as_str()).await;
    }
    let unconfirmed = if listen.same_owner(connect) {
        let mut roles = Vec::new();
        if receipts.listen.is_some() {
            roles.push(ForwardRole::Listen);
        }
        if receipts.connect.is_some() {
            roles.push(ForwardRole::Connect);
        }
        cleanup_side(
            id,
            listen,
            receipts.listen.or(receipts.connect),
            roles,
            deadline,
        )
        .await
        .into_iter()
        .collect::<Vec<_>>()
    } else {
        let (listen_result, connect_result) = tokio::join!(
            cleanup_side(
                id,
                listen,
                receipts.listen,
                vec![ForwardRole::Listen],
                deadline
            ),
            cleanup_side(
                id,
                connect,
                receipts.connect,
                vec![ForwardRole::Connect],
                deadline
            )
        );
        listen_result.into_iter().chain(connect_result).collect()
    };
    (!unconfirmed.is_empty()).then(|| ForwardCleanupResult {
        listen_endpoint: registration.listen_endpoint.clone(),
        connect_endpoint: registration.connect_endpoint.clone(),
        unconfirmed,
    })
}

async fn cleanup_side(
    id: &ForwardId,
    side: &SideHandle,
    registered: Option<Arc<crate::daemon_link::DaemonLink>>,
    roles: Vec<ForwardRole>,
    deadline: tokio::time::Instant,
) -> Option<ForwardUnconfirmed> {
    side.cleanup_source(registered?)
        .remove(side.instance(), id, deadline)
        .await
        .err()
        .map(|error| ForwardUnconfirmed {
            side: side.name().into(),
            roles,
            error: error.with_target(side.name()),
        })
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum RelayEnd {
    Cancelled,
    LinkLost,
}

struct ActiveStreamGuard {
    store: PortForwardStore,
    forward_id: String,
}

impl Drop for ActiveStreamGuard {
    fn drop(&mut self) {
        self.store
            .release_active_tcp_stream(self.forward_id.as_str());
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
    bridges: &mut tokio::task::JoinSet<()>,
    udp: Option<PreparedUdp>,
) -> RelayEnd {
    let mut link_state = listen_link.state();
    let mut connect_state = connect_link.state();
    match protocol {
        PublicForwardPortProtocol::Tcp => {
            let outcome = loop {
                let inbound = tokio::select! {
                    _ = cancel.cancelled() => break RelayEnd::Cancelled,
                    joined = bridges.join_next(), if !bridges.is_empty() => {
                    if let Some(Err(error)) = joined { tracing::error!(%forward_id, error = %format_args!("{error:#}"), "forward TCP child failed"); }
                    continue;
                },
                    changed = link_state.changed() => {
                        if changed.is_err()
                            || matches!(&*link_state.borrow(), remote_exec_mux::MuxState::Closed(_))
                        {
                            break RelayEnd::LinkLost;
                        }
                        continue;
                    }
                    changed = connect_state.changed() => {
                        if changed.is_err()
                            || matches!(&*connect_state.borrow(), remote_exec_mux::MuxState::Closed(_))
                        {
                            break RelayEnd::LinkLost;
                        }
                        continue;
                    }
                    inbound = inbound.recv() => inbound,
                };
                let Some(inbound) = inbound else {
                    break RelayEnd::LinkLost;
                };
                if !store
                    .try_reserve_active_tcp_stream(forward_id.as_str(), max_streams)
                    .await
                {
                    continue;
                }
                let connect_link = connect_link.clone();
                let dial_forward_id = inbound.accept.forward_id.clone();
                let relay_cancel = cancel.clone();
                let active = ActiveStreamGuard {
                    store: store.clone(),
                    forward_id: forward_id.clone(),
                };
                bridges.spawn(async move {
                    let accepted_abort = inbound.abort;
                    // Constructed before spawn so cancelling an unpolled task
                    // also returns the stream reservation.
                    let _active = active;
                    let opened = tokio::select! {
                        _ = relay_cancel.cancelled() => return,
                        opened = connect_link.open_stream() => opened,
                    };
                    let mut dialed = match opened {
                        Ok(stream) => stream,
                        Err(error) => {
                            tracing::debug!(error = %format_args!("{error:#}"), "mux forward dial stream open failed");
                            return;
                        }
                    };
                    let dial = ForwardDial {
                        forward_id: dial_forward_id,
                        stream_seq: inbound.accept.stream_seq,
                        peer: inbound.accept.peer,
                    };
                    let writing = write_message::<msg::ForwardDial>(&mut dialed, &dial);
                    let written = tokio::select! {
                        _ = relay_cancel.cancelled() => return,
                        written = writing => written,
                    };
                    if let Err(error) = written {
                        tracing::debug!(error = %format_args!("{error:#}"), "mux forward dial preface failed");
                        return;
                    }
                    let mut stream = inbound.stream;
                    tokio::select! {
                        _ = relay_cancel.cancelled() => {}
                        result = tokio::io::copy_bidirectional(&mut stream, &mut dialed) => {
                            match result {
                                Ok(_) => { accepted_abort.disarm(); dialed.complete(); }
                                Err(error) => tracing::debug!(error = %format_args!("{error:#}"), "mux TCP forward ended"),
                            }
                        }
                    }
                });
            };
            bridges.abort_all();
            while let Some(result) = bridges.join_next().await {
                if let Err(error) = result {
                    if !error.is_cancelled() {
                        tracing::error!(error = %format_args!("{error:#}"), "forward TCP child failed");
                    }
                }
            }
            outcome
        }
        PublicForwardPortProtocol::Udp => {
            let Some(PreparedUdp {
                mut accepted,
                mut dialed,
                accepted_abort,
            }) = udp
            else {
                return RelayEnd::LinkLost;
            };
            let dial_abort = dialed.take_abort_guard();
            let copying = relay_udp_lane(&mut accepted, &mut dialed);
            tokio::pin!(copying);
            loop {
                tokio::select! {
                    _ = cancel.cancelled() => return RelayEnd::Cancelled,
                    changed = link_state.changed() => {
                        if changed.is_err() || listen_link.is_closed() { return RelayEnd::LinkLost; }
                    }
                    changed = connect_state.changed() => {
                        if changed.is_err() || connect_link.is_closed() { return RelayEnd::LinkLost; }
                    }
                    result = &mut copying => {
                        match result {
                            Ok(_) => { accepted_abort.disarm(); dial_abort.disarm(); }
                            Err(error) => tracing::debug!(error = %format_args!("{error:#}"), "mux UDP forward ended"),
                        }
                        return RelayEnd::LinkLost;
                    }
                }
            }
        }
    }
}

// The UDP lane framing is shared across protocol minors. The endpoints
// interpret their own headers while the broker preserves the framed bytes.
async fn relay_udp_lane(
    left: &mut (impl tokio::io::AsyncRead + tokio::io::AsyncWrite + Unpin),
    right: &mut (impl tokio::io::AsyncRead + tokio::io::AsyncWrite + Unpin),
) -> std::io::Result<()> {
    tokio::io::copy_bidirectional(left, right).await?;
    Ok(())
}

#[cfg(test)]
mod cleanup_tests {
    use super::*;

    #[tokio::test]
    async fn rebound_connect_side_ends_recovery_while_listen_is_offline() {
        use crate::daemon_client::DaemonIdentityDirectory;
        use crate::daemon_link::health_tests::peer_link_as;
        use crate::transcript_sink::tests::test_backend;

        let directory = DaemonIdentityDirectory::default();
        let listen_target = directory.target("listen");
        let connect_target = directory.target("connect");
        let (listen_link, _listen_peer, _listen_streams, _listen_gate) =
            peer_link_as("listen", true).await;
        let (connect_link, _connect_peer, _connect_streams, _connect_gate) =
            peer_link_as("connect", true).await;
        let listen_backend = test_backend(listen_target.clone(), 2000);
        let connect_backend = test_backend(connect_target.clone(), 2000);
        let make_side = |name: &str, link: &crate::daemon_link::DaemonLink, backend| {
            SideHandle::target(
                name.into(),
                crate::TargetHandle::unavailable(backend, None),
                link.info().daemon_id.clone(),
                link.info().daemon_instance_id.clone(),
            )
        };
        let listen = make_side("listen", &listen_link, listen_backend.clone());
        let connect = make_side("connect", &connect_link, connect_backend.clone());
        listen_target.bind_local(listen_link).unwrap();
        connect_target.bind_local(connect_link).unwrap();
        listen_target.slot().close_current();
        let cancel = CancellationToken::new();
        let mut recovery = Box::pin(wait_for_links(&listen, &connect, &cancel));
        assert!(recovery.as_mut().now_or_never().is_none());

        let (foreign, _peer, _streams, _gate) = peer_link_as("foreign", true).await;
        connect_target.bind_local(foreign).unwrap();
        let result = tokio::time::timeout(Duration::from_secs(2), recovery)
            .await
            .unwrap();
        let error = result
            .err()
            .expect("a replaced side must close its old forward");
        assert!(error.to_string().contains("selected another daemon"));
        listen_backend.shutdown().await;
        connect_backend.shutdown().await;
    }

    #[tokio::test]
    async fn different_minor_udp_lanes_relay_both_directions_after_a_half_close() {
        use remote_exec_mux::{FrameError, Framed, read_frame, write_frame, write_message};
        use remote_exec_proto::generated::contract::MessageKind;
        use remote_exec_proto::message_codec;
        use remote_exec_proto::wire_contract::DatagramHeader;
        use tokio::io::AsyncWriteExt;
        let (left_user, left_relay) = tokio::io::duplex(8);
        let (right_user, right_relay) = tokio::io::duplex(8);
        let relay = tokio::spawn(async move {
            relay_udp_lane(
                &mut Framed::new(left_relay).with_protocol_minor(0),
                &mut Framed::new(right_relay).with_protocol_minor(1),
            )
            .await
            .unwrap();
        });
        let left = async move {
            let mut peer = Framed::new(left_user).with_protocol_minor(0);
            write_message::<msg::DatagramHeader>(
                &mut peer,
                &DatagramHeader {
                    peer: "127.0.0.1:7".into(),
                    length: 3,
                },
            )
            .await
            .unwrap();
            write_frame(&mut peer, MessageKind::RawData, b"one")
                .await
                .unwrap();
            peer.shutdown().await.unwrap();
            let (kind, body) = read_frame(&mut peer).await.unwrap();
            assert_eq!(kind, MessageKind::DatagramHeader);
            let header: DatagramHeader =
                message_codec::decode::<msg::DatagramHeader>(&body, 0).unwrap();
            assert_eq!(header.length, 3);
            assert_eq!(
                read_frame(&mut peer).await.unwrap(),
                (MessageKind::RawData, b"two".to_vec())
            );
            assert!(matches!(read_frame(&mut peer).await, Err(FrameError::Eof)));
        };
        let right = async move {
            let mut peer = Framed::new(right_user).with_protocol_minor(1);
            let (kind, body) = read_frame(&mut peer).await.unwrap();
            assert_eq!(kind, MessageKind::DatagramHeader);
            let header: DatagramHeader =
                message_codec::decode::<msg::DatagramHeader>(&body, 1).unwrap();
            assert_eq!(header.length, 3);
            assert_eq!(
                read_frame(&mut peer).await.unwrap(),
                (MessageKind::RawData, b"one".to_vec())
            );
            assert!(matches!(read_frame(&mut peer).await, Err(FrameError::Eof)));
            write_message::<msg::DatagramHeader>(&mut peer, &header)
                .await
                .unwrap();
            write_frame(&mut peer, MessageKind::RawData, b"two")
                .await
                .unwrap();
            peer.shutdown().await.unwrap();
        };
        tokio::time::timeout(Duration::from_secs(2), async {
            tokio::join!(left, right);
            relay.await.unwrap();
        })
        .await
        .unwrap();
    }
}

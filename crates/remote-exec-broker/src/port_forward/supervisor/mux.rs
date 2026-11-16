//! One forward owner runs setup, relay/recovery, and final cleanup.
use std::panic::AssertUnwindSafe;
use std::sync::{Arc, Mutex};
use std::time::Duration;

use futures_util::FutureExt;
use remote_exec_mux::write_json;
use remote_exec_proto::error::Error as DomainError;
use remote_exec_proto::generated::contract::MessageKind;
use remote_exec_proto::port_forward::{
    ForwardId, PortForwardProtoError, ensure_nonzero_connect_endpoint, normalize_endpoint,
};
use remote_exec_proto::public::{
    ForwardPortProtocol as PublicForwardPortProtocol, ForwardPortSpec,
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
    listen: Mutex<Option<Arc<crate::daemon_link::DaemonLink>>>,
    connect: Mutex<Option<Arc<crate::daemon_link::DaemonLink>>>,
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
    let connect_link = connect_side
        .daemon_link()
        .ok_or_else(|| unavailable(&connect_side, "connect link unavailable"))?;
    let record = reservation.record_permit();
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
        let receipts = RegistrationReceipts::default();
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
                &receipts,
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
                    let Some(listen) = wait_for_link(&listen_side, &cancel).await? else {
                        return Ok(());
                    };
                    let Some(connect) = wait_for_link(&connect_side, &cancel).await? else {
                        return Ok(());
                    };
                    match prepare_pair(
                        &listen,
                        &connect,
                        &listen_side,
                        &connect_side,
                        &mut registration,
                        &receipts,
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
                            tracing::error!(%forward_id, %error, "forward registration failed; retrying");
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
            Err(_) => {
                Err(DomainError::new(RpcErrorCode::Internal, "forward owner panicked").into())
            }
        };
        match result {
            Ok(()) => store.begin_close(&forward_id, FinishReason::RequestedClose),
            Err(error) => {
                tracing::error!(%forward_id, %error, "forward owner failed");
                store.begin_close(&forward_id, FinishReason::Failed(domain_error(&error)));
            }
        }
        children.abort_all();
        while let Some(result) = children.join_next().await {
            if let Err(error) = result {
                if !error.is_cancelled() {
                    tracing::error!(%forward_id, %error, "forward child panicked during shutdown");
                }
            }
        }
        drop(inbound);
        drop(inbound_tx);
        // Release actual local relay resources before giving up the live slot.
        // Target owners retain remote cleanup beyond this forward's deadline.
        let cleanup_error = cleanup_forward(
            &forward_id,
            &listen_side,
            &connect_side,
            &receipts,
            record,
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
    receipts: &RegistrationReceipts,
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
        write_json(&mut dialed, MessageKind::ForwardDial, &dial).await?;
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
    receipts: &RegistrationReceipts,
    inbound: &mpsc::Sender<crate::daemon_link::InboundForward>,
    cancel: &CancellationToken,
) -> anyhow::Result<()> {
    anyhow::ensure!(!cancel.is_cancelled(), "forward setup was cancelled");
    anyhow::ensure!(
        !listen_side.instance_changed().await && !connect_side.instance_changed().await,
        "forward daemon instance changed"
    );
    let request = |role| ForwardRegister {
        forward_id: registration.forward_id.as_str().to_owned(),
        role,
        protocol: registration.protocol,
        listen_endpoint: registration.listen_endpoint.clone(),
        connect_endpoint: registration.connect_endpoint.clone(),
    };
    connect_side.validate_link(connect)?;
    *receipts.connect.lock().unwrap_or_else(|p| p.into_inner()) = Some(connect.clone());
    connect
        .register_forward(&request(ForwardRole::Connect))
        .await
        .map_err(|error| error.into_anyhow())?;
    anyhow::ensure!(!cancel.is_cancelled(), "forward setup was cancelled");
    listen_side.validate_link(listen)?;
    let old = receipts
        .listen
        .lock()
        .unwrap_or_else(|p| p.into_inner())
        .replace(listen.clone());
    if let Some(old) = old {
        if !Arc::ptr_eq(&old, listen) {
            old.remove_forward_route(registration.forward_id.as_str())
                .await;
        }
    }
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

async fn wait_for_link(
    side: &SideHandle,
    cancel: &CancellationToken,
) -> anyhow::Result<Option<Arc<crate::daemon_link::DaemonLink>>> {
    let mut changes = side.watch();
    loop {
        if side.instance_changed().await {
            return Err(unavailable(side, "forward daemon instance changed").into());
        }
        if cancel.is_cancelled() {
            return Ok(None);
        }
        if let Some(link) = side.daemon_link().filter(|link| !link.is_closed()) {
            return Ok(Some(link));
        }
        tokio::select! { _ = cancel.cancelled() => return Ok(None), changed = changes.changed() => changed? }
    }
}

#[allow(
    clippy::too_many_arguments,
    reason = "cleanup transfers concrete ownership once"
)]
async fn cleanup_forward(
    id: &ForwardId,
    listen: &SideHandle,
    connect: &SideHandle,
    receipts: &RegistrationReceipts,
    record: Arc<super::super::store::ForwardRecordPermit>,
    deadline: tokio::time::Instant,
    registration: &MuxForwardRegistration,
) -> Option<DomainError> {
    let listen_receipt = receipts
        .listen
        .lock()
        .unwrap_or_else(|p| p.into_inner())
        .take();
    let connect_receipt = receipts
        .connect
        .lock()
        .unwrap_or_else(|p| p.into_inner())
        .take();
    let (listen_result, connect_result) = if listen.same_owner(connect) {
        // ForwardRemove removes both roles on this daemon. Submit one owner even
        // if its ACK could arrive between two concurrent submissions.
        let links = listen_receipt.into_iter().chain(connect_receipt).collect();
        (
            cleanup_side(id, listen, links, record, deadline).await,
            Ok(()),
        )
    } else {
        tokio::join!(
            cleanup_side(
                id,
                listen,
                listen_receipt.into_iter().collect(),
                record.clone(),
                deadline
            ),
            cleanup_side(
                id,
                connect,
                connect_receipt.into_iter().collect(),
                record,
                deadline
            )
        )
    };
    let mut unconfirmed = Vec::new();
    for (side, role, endpoint, result) in [
        (
            listen,
            "listen",
            &registration.listen_endpoint,
            listen_result,
        ),
        (
            connect,
            "connect",
            &registration.connect_endpoint,
            connect_result,
        ),
    ] {
        if let Err(error) = result {
            let roles = if listen.same_owner(connect) {
                vec!["listen", "connect"]
            } else {
                vec![role]
            };
            unconfirmed.push(serde_json::json!({
                "side": side.name(), "roles": roles, "endpoint": endpoint, "error": error,
                "listen_endpoint": registration.listen_endpoint,
                "connect_endpoint": registration.connect_endpoint,
            }));
        }
    }
    (!unconfirmed.is_empty()).then(|| {
        DomainError::new(
            RpcErrorCode::ForwardCleanupUnconfirmed,
            "local forward ended; remote resource release is unconfirmed",
        )
        .with_details(serde_json::json!({"unconfirmed": unconfirmed}))
    })
}

async fn cleanup_side(
    id: &ForwardId,
    side: &SideHandle,
    originals: Vec<Arc<crate::daemon_link::DaemonLink>>,
    record: Arc<super::super::store::ForwardRecordPermit>,
    deadline: tokio::time::Instant,
) -> Result<(), DomainError> {
    if originals.is_empty() {
        return Ok(());
    }
    for original in &originals {
        original.detach_forward(id.as_str()).await;
    }
    let work = side.cleanup_work(id.clone(), record);
    let daemon_id = work.daemon_id.clone();
    let instance_id = work.daemon_instance_id.clone();
    let mut completion = side.cleanup_handle().submit(work);
    drop(originals);
    loop {
        if let Some(result) = completion.borrow_and_update().clone() {
            return result;
        }
        match tokio::time::timeout_at(deadline, completion.changed()).await {
            Ok(Ok(())) => {}
            _ => {
                return Err(DomainError::new(
                    RpcErrorCode::ForwardCleanupUnconfirmed,
                    "remote forward removal was not confirmed before the close deadline",
                )
                .with_target(side.name())
                .with_instance_id(instance_id)
                .with_details(serde_json::json!({"daemon_id": daemon_id})));
            }
        }
    }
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
                    if let Some(Err(error)) = joined { tracing::error!(%forward_id, %error, "forward TCP child failed"); }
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
                            tracing::debug!(%error, "mux forward dial stream open failed");
                            return;
                        }
                    };
                    let dial = ForwardDial {
                        forward_id: dial_forward_id,
                        stream_seq: inbound.accept.stream_seq,
                        peer: inbound.accept.peer,
                    };
                    let writing = write_json(&mut dialed, MessageKind::ForwardDial, &dial);
                    let written = tokio::select! {
                        _ = relay_cancel.cancelled() => return,
                        written = writing => written,
                    };
                    if let Err(error) = written {
                        tracing::debug!(%error, "mux forward dial preface failed");
                        return;
                    }
                    let mut stream = inbound.stream;
                    tokio::select! {
                        _ = relay_cancel.cancelled() => {}
                        result = tokio::io::copy_bidirectional(&mut stream, &mut dialed) => {
                            match result {
                                Ok(_) => { accepted_abort.disarm(); dialed.complete(); }
                                Err(error) => tracing::debug!(%error, "mux TCP forward ended"),
                            }
                        }
                    }
                });
            };
            bridges.abort_all();
            while let Some(result) = bridges.join_next().await {
                if let Err(error) = result {
                    if !error.is_cancelled() {
                        tracing::error!(%error, "forward TCP child failed");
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
            let copying = tokio::io::copy_bidirectional(&mut accepted, &mut dialed);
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
                            Err(error) => tracing::debug!(%error, "mux UDP forward ended"),
                        }
                        return RelayEnd::LinkLost;
                    }
                }
            }
        }
    }
}

#[cfg(test)]
mod cleanup_tests {
    use super::*;

    #[tokio::test]
    async fn same_target_different_instances_remove_the_instance_that_actually_registered() {
        let temp = tempfile::tempdir().unwrap();
        let config = serde_json::from_value(serde_json::json!({
            "default_workdir": temp.path(),
            "exec_replay": {"dir": temp.path().join("replay")},
        }))
        .unwrap();
        let client = crate::local::backend::LocalDaemonClient::new_with_capabilities(
            "cleanup-test",
            &config,
            None,
            false,
            false,
            false,
        )
        .await
        .unwrap();
        let info = client.target_info().await.unwrap();
        let link = client.daemon_link();
        let target = crate::TargetHandle::verified(
            crate::target::TargetBackend::local(client.clone()),
            None,
            None,
            &info,
        );
        let listen = SideHandle::target(
            "local".into(),
            target.clone(),
            info.daemon_id.clone(),
            "previous-instance".into(),
        );
        let connect = SideHandle::target(
            "local".into(),
            target,
            info.daemon_id.clone(),
            info.daemon_instance_id,
        );
        let id = remote_exec_host::ids::new_forward_id();
        let mut request = ForwardRegister {
            forward_id: id.as_str().into(),
            role: ForwardRole::Connect,
            protocol: ForwardProtocol::Tcp,
            listen_endpoint: "127.0.0.1:0".into(),
            connect_endpoint: "127.0.0.1:9".into(),
        };
        link.register_forward(&request).await.unwrap();
        let receipts = RegistrationReceipts::default();
        *receipts.connect.lock().unwrap() = Some(link.clone());
        let registration = MuxForwardRegistration {
            forward_id: id.clone(),
            public_protocol: PublicForwardPortProtocol::Tcp,
            protocol: ForwardProtocol::Tcp,
            listen_endpoint: request.listen_endpoint.clone(),
            connect_endpoint: request.connect_endpoint.clone(),
            max_streams: 1,
        };
        let cleanup = cleanup_forward(
            &id,
            &listen,
            &connect,
            &receipts,
            super::super::super::ForwardRecordPermit::test_permit(),
            tokio::time::Instant::now() + Duration::from_secs(2),
            &registration,
        )
        .await;
        assert!(
            cleanup.is_none(),
            "actual registration must be removed: {cleanup:?}"
        );
        // Merely confirming that the old listen instance disappeared leaves the
        // new connect role behind, and this changed registration would conflict.
        request.connect_endpoint = "127.0.0.1:10".into();
        link.register_forward(&request)
            .await
            .expect("new connect role was leaked by merging different instance owners");
        link.detach_forward(id.as_str()).await;
        link.remove_forward_cleanup(id.as_str()).await.unwrap();
        client.shutdown().await;
    }
}

//! Yamux forwarding setup for targets that have a mux link.

use std::sync::Arc;
use std::time::Duration;

use remote_exec_mux::write_json;
use remote_exec_proto::generated::contract::MessageKind;
use remote_exec_proto::port_forward::{
    ForwardId, ensure_nonzero_connect_endpoint, normalize_endpoint,
};
use remote_exec_proto::public::{
    ForwardPortLimitSummary, ForwardPortProtocol as PublicForwardPortProtocol, ForwardPortSpec,
};
use remote_exec_proto::wire_contract::{
    ForwardDial, ForwardProtocol, ForwardRegister, ForwardRole,
};
use tokio::sync::mpsc;
use tokio_util::sync::CancellationToken;

use super::super::session::ListenSessionControl;
use super::super::side::SideHandle;
use super::super::store::{OpenForwardReservation, PortForwardRecord};
use super::OpenedForward;

pub(super) async fn open_mux_forward(
    reservation: OpenForwardReservation,
    limits: ForwardPortLimitSummary,
    listen_side: SideHandle,
    connect_side: SideHandle,
    spec: &ForwardPortSpec,
) -> anyhow::Result<Option<OpenedForward>> {
    let (Some(listen_link), Some(connect_link)) =
        (listen_side.daemon_link(), connect_side.daemon_link())
    else {
        return Ok(None);
    };
    let mut listen_endpoint = normalize_endpoint(&spec.listen_endpoint)?;
    let connect_endpoint = ensure_nonzero_connect_endpoint(&spec.connect_endpoint)?;
    let forward_id = reservation.forward_id().clone();
    let protocol = spec.protocol;
    let wire_protocol = match protocol {
        PublicForwardPortProtocol::Tcp => ForwardProtocol::Tcp,
        PublicForwardPortProtocol::Udp => ForwardProtocol::Udp,
    };
    let max_streams = match protocol {
        PublicForwardPortProtocol::Tcp => {
            u32::try_from(limits.max_active_tcp_streams).unwrap_or(u32::MAX)
        }
        PublicForwardPortProtocol::Udp => u32::try_from(limits.max_udp_peers).unwrap_or(u32::MAX),
    };

    let (inbound_tx, inbound_rx) = mpsc::channel(64);
    listen_link
        .add_forward_route(forward_id.as_str().to_string(), inbound_tx)
        .await;

    let listen_registration = ForwardRegister {
        forward_id: forward_id.as_str().to_string(),
        role: ForwardRole::Listen,
        protocol: wire_protocol,
        listen_endpoint: listen_endpoint.clone(),
        connect_endpoint: connect_endpoint.clone(),
        max_streams: Some(max_streams),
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
        max_streams: Some(max_streams),
    };
    if let Err(error) = connect_link.register_forward(&connect_registration).await {
        let _ = listen_link.remove_forward(forward_id.as_str()).await;
        listen_link.remove_forward_route(forward_id.as_str()).await;
        return Err(error.into_anyhow());
    }

    let cancel = CancellationToken::new();
    let task = tokio::spawn(run_mux_forward(
        listen_link.clone(),
        connect_link,
        forward_id.clone(),
        protocol,
        inbound_rx,
        cancel.clone(),
    ));

    let listen_session = Arc::new(ListenSessionControl::new_mux(
        listen_side.clone(),
        forward_id.clone(),
        protocol,
        Duration::ZERO,
        limits.max_tunnel_queued_bytes as usize,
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
    let record = PortForwardRecord::new(
        entry,
        listen_session,
        cancel,
        listen_side.owner(),
        connect_side.owner(),
    );
    record.set_task(task).await;
    Ok(Some(OpenedForward::from_mux(record, reservation)))
}

async fn run_mux_forward(
    listen_link: Arc<crate::daemon_link::DaemonLink>,
    connect_link: Arc<crate::daemon_link::DaemonLink>,
    forward_id: ForwardId,
    protocol: PublicForwardPortProtocol,
    mut inbound: mpsc::Receiver<crate::daemon_link::InboundForward>,
    cancel: CancellationToken,
) {
    match protocol {
        PublicForwardPortProtocol::Tcp => loop {
            let inbound = tokio::select! {
                _ = cancel.cancelled() => break,
                inbound = inbound.recv() => inbound,
            };
            let Some(inbound) = inbound else {
                break;
            };
            let connect_link = connect_link.clone();
            let forward_id = forward_id.clone();
            let relay_cancel = cancel.clone();
            tokio::spawn(async move {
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
                        forward_id: forward_id.as_str().to_string(),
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
        PublicForwardPortProtocol::Udp => {
            let inbound = tokio::select! {
                _ = cancel.cancelled() => None,
                inbound = inbound.recv() => inbound,
            };
            if let Some(inbound) = inbound {
                match connect_link.open_stream().await {
                    Ok(mut dialed) => {
                        if write_json(
                            &mut dialed,
                            MessageKind::ForwardDial,
                            &ForwardDial {
                                forward_id: forward_id.as_str().to_string(),
                                stream_seq: 0,
                                peer: String::new(),
                            },
                        )
                        .await
                        .is_ok()
                        {
                            let mut stream = inbound.stream;
                            tokio::select! {
                                _ = cancel.cancelled() => {}
                                result = tokio::io::copy_bidirectional(&mut stream, &mut dialed) => {
                                    if let Err(error) = result {
                                        tracing::debug!(%error, "mux UDP forward ended");
                                    }
                                }
                            }
                        }
                    }
                    Err(error) => {
                        tracing::debug!(%error, "mux UDP forward dial stream open failed");
                    }
                }
            }
        }
    }

    listen_link.remove_forward_route(forward_id.as_str()).await;
    let _ = listen_link.remove_forward(forward_id.as_str()).await;
    let _ = connect_link.remove_forward(forward_id.as_str()).await;
}

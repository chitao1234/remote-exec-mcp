use anyhow::Context;
use remote_exec_proto::public::{ForwardPortLimitSummary, ForwardPortSpec};

use super::super::side::SideHandle;
use super::super::store::{OpenForwardReservation, PortForwardStore};
use super::OpenedForward;

pub async fn open_forward(
    store: PortForwardStore,
    reservation: OpenForwardReservation,
    limits: ForwardPortLimitSummary,
    listen_side: SideHandle,
    connect_side: SideHandle,
    spec: &ForwardPortSpec,
) -> anyhow::Result<OpenedForward> {
    let listen_link = listen_side
        .daemon_link()
        .with_context(|| format!("`{}` has no mux link for forwarding", listen_side.name()))?;
    let connect_link = connect_side
        .daemon_link()
        .with_context(|| format!("`{}` has no mux link for forwarding", connect_side.name()))?;
    let supports_forward = |link: &crate::daemon_link::DaemonLink| {
        link.welcome()
            .capabilities
            .iter()
            .any(|capability| capability == "forward")
    };
    anyhow::ensure!(
        supports_forward(&listen_link),
        "`{}` does not advertise mux forwarding",
        listen_side.name()
    );
    anyhow::ensure!(
        supports_forward(&connect_link),
        "`{}` does not advertise mux forwarding",
        connect_side.name()
    );
    let limits = effective_mux_limits(limits, &listen_link, &connect_link);
    super::mux::open_mux_forward(reservation, limits, listen_side, connect_side, spec, store)
        .await?
        .context("mux forward setup returned no forward")
}

fn effective_mux_limits(
    broker: ForwardPortLimitSummary,
    listen: &crate::daemon_link::DaemonLink,
    connect: &crate::daemon_link::DaemonLink,
) -> ForwardPortLimitSummary {
    let listen = listen.welcome();
    let connect = connect.welcome();
    ForwardPortLimitSummary {
        max_active_tcp_streams: broker
            .max_active_tcp_streams
            .min(u64::from(listen.max_forward_streams))
            .min(u64::from(listen.max_streams_per_forward))
            .min(u64::from(connect.max_forward_streams))
            .min(u64::from(connect.max_streams_per_forward))
            .max(1),
        max_udp_peers: broker
            .max_udp_peers
            .min(u64::from(listen.max_forward_streams))
            .min(u64::from(connect.max_forward_streams))
            .max(1),
        max_pending_tcp_bytes_per_stream: broker.max_pending_tcp_bytes_per_stream,
        max_pending_tcp_bytes_per_forward: broker.max_pending_tcp_bytes_per_forward,
        max_tunnel_queued_bytes: broker
            .max_tunnel_queued_bytes
            .min(listen.max_forward_queued_bytes)
            .min(connect.max_forward_queued_bytes),
        max_reconnecting_forwards: broker.max_reconnecting_forwards,
    }
}

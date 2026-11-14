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
    super::mux::open_mux_forward(reservation, limits, listen_side, connect_side, spec, store)
        .await?
        .context("mux forward setup returned no forward")
}

use remote_exec_proto::public::ForwardPortLimitSummary;
use serde::Deserialize;

#[derive(Debug, Clone, Copy, Deserialize)]
#[serde(default)]
pub struct BrokerPortForwardLimits {
    pub max_open_forwards_total: usize,
    pub max_forwards_per_side_pair: usize,
    pub max_active_tcp_streams_per_forward: u64,
    pub max_reconnecting_forwards: usize,
}

impl Default for BrokerPortForwardLimits {
    fn default() -> Self {
        Self {
            max_open_forwards_total: 1_000_000,
            max_forwards_per_side_pair: 1_000_000,
            max_active_tcp_streams_per_forward: 1_000_000,
            max_reconnecting_forwards: 1_000_000,
        }
    }
}

impl BrokerPortForwardLimits {
    pub fn public_summary(self) -> ForwardPortLimitSummary {
        ForwardPortLimitSummary {
            max_active_tcp_streams: self.max_active_tcp_streams_per_forward,
            max_reconnecting_forwards: self.max_reconnecting_forwards,
        }
    }

    pub fn validate(&self) -> anyhow::Result<()> {
        anyhow::ensure!(
            self.max_open_forwards_total > 0,
            "port_forward_limits.max_open_forwards_total must be greater than zero"
        );
        anyhow::ensure!(
            self.max_forwards_per_side_pair > 0,
            "port_forward_limits.max_forwards_per_side_pair must be greater than zero"
        );
        anyhow::ensure!(
            self.max_active_tcp_streams_per_forward > 0,
            "port_forward_limits.max_active_tcp_streams_per_forward must be greater than zero"
        );
        anyhow::ensure!(
            self.max_reconnecting_forwards > 0,
            "port_forward_limits.max_reconnecting_forwards must be greater than zero"
        );
        Ok(())
    }
}

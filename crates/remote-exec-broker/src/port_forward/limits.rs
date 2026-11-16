use serde::Deserialize;

#[derive(Debug, Clone, Copy, Deserialize)]
#[serde(default)]
pub struct BrokerPortForwardLimits {
    pub max_open_forwards_total: usize,
    /// Live records, retained outcomes, and unconfirmed remote cleanup combined.
    pub max_forward_records: usize,
    pub max_forwards_per_side_pair: usize,
    pub max_active_tcp_streams_per_forward: u64,
}

impl Default for BrokerPortForwardLimits {
    fn default() -> Self {
        Self {
            max_open_forwards_total: 1_000_000,
            max_forward_records: 2_000_000,
            max_forwards_per_side_pair: 1_000_000,
            max_active_tcp_streams_per_forward: 1_000_000,
        }
    }
}

impl BrokerPortForwardLimits {
    pub fn validate(&self) -> anyhow::Result<()> {
        anyhow::ensure!(
            self.max_open_forwards_total > 0,
            "port_forward_limits.max_open_forwards_total must be greater than zero"
        );
        anyhow::ensure!(
            self.max_forward_records > 0,
            "port_forward_limits.max_forward_records must be greater than zero"
        );
        anyhow::ensure!(
            self.max_forwards_per_side_pair > 0,
            "port_forward_limits.max_forwards_per_side_pair must be greater than zero"
        );
        anyhow::ensure!(
            self.max_active_tcp_streams_per_forward > 0,
            "port_forward_limits.max_active_tcp_streams_per_forward must be greater than zero"
        );
        Ok(())
    }
}

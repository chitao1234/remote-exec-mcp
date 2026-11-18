//! Native yamux liveness shared by connection owners.

use std::time::Duration;

use serde::Deserialize;
use tokio::time::{Instant, MissedTickBehavior};
use tokio_util::sync::CancellationToken;

use crate::{MuxHandle, MuxState};

#[derive(Debug, Clone, Copy, Deserialize, PartialEq, Eq)]
pub struct LivenessConfig {
    #[serde(default = "default_interval_ms")]
    pub interval_ms: u64,
    #[serde(default = "default_timeout_ms")]
    pub timeout_ms: u64,
    #[serde(default = "default_missed_pongs")]
    pub missed_pongs: u32,
}

const fn default_interval_ms() -> u64 {
    10_000
}

const fn default_timeout_ms() -> u64 {
    10_000
}

const fn default_missed_pongs() -> u32 {
    3
}

impl Default for LivenessConfig {
    fn default() -> Self {
        Self {
            interval_ms: default_interval_ms(),
            timeout_ms: default_timeout_ms(),
            missed_pongs: default_missed_pongs(),
        }
    }
}

impl LivenessConfig {
    pub fn validate(self) -> std::io::Result<()> {
        for (valid, message) in [
            (
                self.interval_ms > 0,
                "liveness.interval_ms must be greater than zero",
            ),
            (
                self.timeout_ms > 0,
                "liveness.timeout_ms must be greater than zero",
            ),
            (
                self.missed_pongs > 0,
                "liveness.missed_pongs must be greater than zero",
            ),
        ] {
            if !valid {
                return Err(std::io::Error::new(
                    std::io::ErrorKind::InvalidInput,
                    message,
                ));
            }
        }
        Ok(())
    }

    pub fn interval(self) -> Duration {
        Duration::from_millis(self.interval_ms)
    }

    pub fn timeout(self) -> Duration {
        Duration::from_millis(self.timeout_ms)
    }
}

/// Closes a connection after its native probes fail. Dropping this future stops
/// probing; it creates no detached work or business RPCs.
pub async fn supervise_liveness(
    handle: &MuxHandle,
    config: LivenessConfig,
    shutdown: &CancellationToken,
) {
    let mut ticks = tokio::time::interval_at(Instant::now() + config.interval(), config.interval());
    ticks.set_missed_tick_behavior(MissedTickBehavior::Skip);
    let mut state = handle.state();
    let mut missed = 0;
    loop {
        tokio::select! {
            biased;
            _ = shutdown.cancelled() => return,
            changed = state.changed() => {
                if changed.is_err() || matches!(*state.borrow(), MuxState::Closed(_)) {
                    return;
                }
            }
            _ = ticks.tick() => {
                let probe = tokio::select! {
                    _ = shutdown.cancelled() => return,
                    result = handle.ping(config.timeout()) => result,
                };
                match probe {
                    Ok(()) => missed = 0,
                    Err(error) => {
                        missed += 1;
                        tracing::debug!(%error, missed, "native yamux liveness probe failed");
                        if missed >= config.missed_pongs {
                            handle.close();
                            return;
                        }
                    }
                }
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[tokio::test]
    async fn a_blackholed_peer_is_closed_without_a_business_request() {
        let (socket, _blackhole) = tokio::io::duplex(1024);
        let (client, _inbound, mut state) =
            crate::start_client(Box::new(socket), Default::default());
        let stop = CancellationToken::new();
        tokio::time::timeout(Duration::from_secs(5), async {
            supervise_liveness(
                &client,
                LivenessConfig {
                    interval_ms: 25,
                    timeout_ms: 100,
                    missed_pongs: 1,
                },
                &stop,
            )
            .await;
            state
                .wait_for(|state| matches!(state, MuxState::Closed(_)))
                .await
                .unwrap();
            client.wait_closed().await;
        })
        .await
        .expect("blackholed peer and driver must close within the scenario deadline");
    }

    #[tokio::test]
    async fn an_idle_peer_answering_native_probes_stays_open() {
        let (socket, peer) = tokio::io::duplex(1024);
        let (client, _inbound, _) = crate::start_client(Box::new(socket), Default::default());
        let (server, _server_inbound, _) = crate::start_server(Box::new(peer), Default::default());
        tokio::time::timeout(Duration::from_secs(5), async {
            // Acknowledging probes from both sides settles their startup RTT
            // exchange before measuring traffic caused by the supervisor.
            let (client_ready, server_ready) = tokio::join!(
                client.ping(Duration::from_secs(3)),
                server.ping(Duration::from_secs(3)),
            );
            client_ready.unwrap();
            server_ready.unwrap();
            let before = client.read_bytes();
            let stop = CancellationToken::new();
            let work = supervise_liveness(
                &client,
                LivenessConfig {
                    interval_ms: 25,
                    timeout_ms: 3000,
                    missed_pongs: 1,
                },
                &stop,
            );
            tokio::pin!(work);
            // No business streams are opened, and automatic RTT probes are ten
            // seconds apart. Each extra 12-byte frame is a supervisor Pong; the
            // fourth proves that three previous probes completed successfully.
            let answered = remote_exec_test_support::test_helpers::poll_until_ready(
                Duration::from_secs(4),
                Duration::from_millis(5),
                || async { client.read_bytes() >= before + 4 * 12 },
                || client.is_closed(),
            );
            tokio::select! {
                _ = &mut work => panic!("healthy idle connection was closed"),
                observed = answered => assert_eq!(
                    observed,
                    remote_exec_test_support::test_helpers::ReadinessWaitOutcome::Ready,
                    "the actual supervisor must complete repeated native probes",
                ),
            }
            assert!(!client.is_closed());
            stop.cancel();
            work.await;
            client.close();
            server.close();
            tokio::join!(client.wait_closed(), server.wait_closed());
        })
        .await
        .expect("idle liveness scenario must finish within its deadline");
    }
}

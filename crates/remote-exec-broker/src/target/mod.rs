mod dispatch;
mod handle;
mod routes;

pub(crate) use dispatch::TargetBackend;
pub(crate) use handle::CachedTargetHealthStatus;
pub use handle::TargetHandle;
pub(crate) use handle::VerifiedTarget;
pub(crate) use routes::{DaemonEndpoint, InstanceConnection, TargetRoutes};

pub(crate) fn ensure_expected_daemon_id(
    target_name: &str,
    expected_daemon_id: Option<&str>,
    actual_daemon_id: &str,
) -> anyhow::Result<()> {
    if let Some(expected_daemon_id) = expected_daemon_id {
        anyhow::ensure!(
            actual_daemon_id == expected_daemon_id,
            "target `{target_name}` resolved to daemon id `{actual_daemon_id}` instead of `{expected_daemon_id}`"
        );
    }
    Ok(())
}

pub(crate) fn ensure_expected_daemon_name(
    target_name: &str,
    expected_daemon_name: Option<&str>,
    actual_daemon_name: &str,
) -> anyhow::Result<()> {
    if let Some(expected_daemon_name) = expected_daemon_name {
        anyhow::ensure!(
            actual_daemon_name == expected_daemon_name,
            "target `{target_name}` resolved to daemon `{actual_daemon_name}` instead of `{expected_daemon_name}`"
        );
    }

    Ok(())
}

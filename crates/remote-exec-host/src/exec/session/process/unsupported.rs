use super::{ExitResult, SessionChild, SessionProcess, wait_error};

pub(super) struct ProcessState;

impl ProcessState {
    pub(super) fn new(_child: &SessionChild) -> anyhow::Result<Self> {
        Ok(Self)
    }
}

impl SessionProcess {
    pub(in crate::exec::session) fn has_pending_stop(&self) -> bool {
        false
    }

    pub(super) async fn wait_native(&self) -> ExitResult {
        let _ = &self.native;
        Err(wait_error("native process exit observation is unavailable"))
    }

    pub(super) async fn stop_native(&self) -> anyhow::Result<()> {
        Ok(())
    }
}

pub(in crate::exec::session) struct LaunchGuard;

impl LaunchGuard {
    pub(in crate::exec::session) fn new(_child: &SessionChild) -> anyhow::Result<Self> {
        Ok(Self)
    }

    pub(in crate::exec::session) fn installed(&mut self) {}
}

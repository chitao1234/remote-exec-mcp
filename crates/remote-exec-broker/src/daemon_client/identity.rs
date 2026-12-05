//! Target-owned daemon identity claims. Transport reconnects do not release a
//! binding; two independent targets cannot take turns fencing the same daemon.
use std::collections::HashMap;
use std::sync::{Arc, Mutex, Weak};

use super::{DaemonClientError, DaemonLinkSlot};
use crate::daemon_link::DaemonLink;
use remote_exec_proto::rpc::TargetInfoResponse;
use tokio::sync::watch;

#[derive(Clone, Debug, PartialEq, Eq, Hash)]
pub(crate) struct DaemonInstance {
    pub(crate) daemon_id: String,
    pub(crate) instance_id: String,
}

impl DaemonInstance {
    pub(crate) fn new(daemon_id: String, instance_id: String) -> Self {
        Self {
            daemon_id,
            instance_id,
        }
    }

    pub(crate) fn matches(&self, info: &TargetInfoResponse) -> bool {
        self.daemon_id == info.daemon_id && self.instance_id == info.daemon_instance_id
    }

    pub(crate) fn superseded_by(&self, current: &Self) -> bool {
        self.daemon_id == current.daemon_id && self.instance_id != current.instance_id
    }
}

impl From<&TargetInfoResponse> for DaemonInstance {
    fn from(info: &TargetInfoResponse) -> Self {
        Self::new(info.daemon_id.clone(), info.daemon_instance_id.clone())
    }
}

#[derive(Clone, Default)]
pub(crate) struct DaemonIdentityDirectory(Arc<Directory>);

#[derive(Default)]
struct Directory {
    claims: Mutex<HashMap<String, Weak<Claim>>>,
    changes: watch::Sender<()>,
}

struct Claim {
    target: Arc<str>,
    owner: Weak<TargetIdentity>,
    daemon: String,
    directory: DaemonIdentityDirectory,
}

#[derive(Clone)]
pub(crate) struct TargetIdentityBinding(Arc<TargetIdentity>);

struct TargetIdentity {
    target: Arc<str>,
    directory: DaemonIdentityDirectory,
    current: Mutex<Option<Arc<Claim>>>,
    slot: DaemonLinkSlot,
    activation: tokio::sync::Mutex<()>,
    pending_driver: Mutex<Option<remote_exec_mux::MuxHandle>>,
}

struct CandidateIdentityClaim {
    binding: TargetIdentityBinding,
    claim: Arc<Claim>,
}

impl CandidateIdentityClaim {
    fn install(self, link: Arc<DaemonLink>) {
        let slot = self.binding.slot();
        self.commit(|| slot.install(link));
    }

    fn commit(self, install: impl FnOnce()) {
        let directory = &self.binding.0.directory;
        // Publish the link and its lookup entry under the same directory lock.
        // Claims can acquire this lock in Drop, so release the old claim outside it.
        let claims = directory.0.claims.lock().unwrap_or_else(|p| p.into_inner());
        install();
        let previous = self
            .binding
            .0
            .current
            .lock()
            .unwrap_or_else(|p| p.into_inner())
            .replace(self.claim.clone());
        drop(claims);
        drop(previous);
        directory.0.changes.send_replace(());
    }
}

impl DaemonIdentityDirectory {
    pub(crate) fn target(&self, target: &str) -> TargetIdentityBinding {
        TargetIdentityBinding(Arc::new(TargetIdentity {
            target: Arc::from(target),
            directory: self.clone(),
            current: Mutex::new(None),
            slot: DaemonLinkSlot::default(),
            activation: tokio::sync::Mutex::new(()),
            pending_driver: Mutex::new(None),
        }))
    }

    fn binding_for(&self, daemon_id: &str) -> Option<Arc<TargetIdentity>> {
        let claims = self.0.claims.lock().unwrap_or_else(|p| p.into_inner());
        let claim = claims.get(daemon_id).and_then(Weak::upgrade);
        let owner = claim.as_ref().and_then(|claim| claim.owner.upgrade());
        let committed = owner.as_ref().is_some_and(|owner| {
            let current = owner.current.lock().unwrap_or_else(|p| p.into_inner());
            current.as_ref().is_some_and(|current| {
                claim
                    .as_ref()
                    .is_some_and(|claim| Arc::ptr_eq(current, claim))
            })
        });
        drop(claims);
        owner.filter(|_| committed)
    }

    pub(crate) fn target_for(&self, daemon_id: &str) -> Option<Arc<str>> {
        self.binding_for(daemon_id)
            .map(|owner| owner.target.clone())
    }

    pub(crate) fn connection(&self, daemon_id: &str) -> super::ConnectionSnapshot {
        self.binding_for(daemon_id)
            .map(|owner| owner.slot.snapshot())
            .filter(|snapshot| {
                snapshot
                    .last_info
                    .as_ref()
                    .is_some_and(|info| info.daemon_id == daemon_id)
            })
            .unwrap_or_default()
    }

    pub(crate) fn subscribe(&self) -> watch::Receiver<()> {
        self.0.changes.subscribe()
    }
}

impl TargetIdentityBinding {
    pub(crate) fn directory(&self) -> DaemonIdentityDirectory {
        self.0.directory.clone()
    }

    pub(crate) fn slot(&self) -> DaemonLinkSlot {
        self.0.slot.clone()
    }

    pub(crate) async fn activate(
        &self,
        mut link: DaemonLink,
    ) -> Result<Arc<DaemonLink>, DaemonClientError> {
        // Competing reverse candidates for one target must install in the same
        // order in which they activate on the daemon.
        let _activation = self.0.activation.lock().await;
        let claim = self.claim(link.daemon_id())?;
        link.activate().await?;
        let link = Arc::new(link);
        claim.install(link.clone());
        Ok(link)
    }

    pub(crate) fn bind_local(&self, link: Arc<DaemonLink>) -> Result<(), DaemonClientError> {
        self.claim(link.daemon_id())?.install(link);
        Ok(())
    }

    pub(crate) fn track_candidate(&self, handle: remote_exec_mux::MuxHandle) {
        let previous = self
            .0
            .pending_driver
            .lock()
            .unwrap_or_else(|p| p.into_inner())
            .replace(handle);
        debug_assert!(
            previous.is_none(),
            "one direct candidate belongs to a target owner"
        );
        if let Some(previous) = previous {
            previous.close();
        }
    }

    pub(crate) fn activate_candidate(&self) {
        self.0
            .pending_driver
            .lock()
            .unwrap_or_else(|p| p.into_inner())
            .take();
    }

    pub(crate) fn cancel_candidate(&self) {
        if let Some(handle) = self
            .0
            .pending_driver
            .lock()
            .unwrap_or_else(|p| p.into_inner())
            .as_ref()
        {
            handle.close();
        }
    }

    pub(crate) async fn join_candidate(&self) {
        let handle = self
            .0
            .pending_driver
            .lock()
            .unwrap_or_else(|p| p.into_inner())
            .take();
        if let Some(handle) = handle {
            handle.close();
            handle.wait_closed().await;
        }
    }

    fn claim(&self, daemon_id: &str) -> Result<CandidateIdentityClaim, DaemonClientError> {
        let mut claims = self
            .0
            .directory
            .0
            .claims
            .lock()
            .unwrap_or_else(|p| p.into_inner());
        let owner = Arc::downgrade(&self.0);
        if let Some(claim) = claims.get(daemon_id).and_then(Weak::upgrade) {
            // Release the directory lock before dropping a possibly last
            // strong claim: its destructor removes its own directory entry.
            drop(claims);
            if !claim.owner.ptr_eq(&owner) {
                return Err(DaemonClientError::ConnectionRejected(anyhow::anyhow!(
                    "target `{}` cannot bind daemon `{daemon_id}` because it is already bound to target `{}`; two targets for the same daemon are not supported",
                    self.0.target,
                    claim.target,
                )));
            }
            return Ok(CandidateIdentityClaim {
                binding: self.clone(),
                claim,
            });
        }
        let claim = Arc::new(Claim {
            target: self.0.target.clone(),
            owner,
            daemon: daemon_id.to_owned(),
            directory: self.0.directory.clone(),
        });
        claims.insert(daemon_id.to_owned(), Arc::downgrade(&claim));
        Ok(CandidateIdentityClaim {
            binding: self.clone(),
            claim,
        })
    }
}

impl Drop for TargetIdentity {
    fn drop(&mut self) {
        if let Some(handle) = self
            .pending_driver
            .get_mut()
            .unwrap_or_else(|p| p.into_inner())
            .take()
        {
            handle.close();
        }
    }
}

impl Drop for Claim {
    fn drop(&mut self) {
        let mut claims = self
            .directory
            .0
            .claims
            .lock()
            .unwrap_or_else(|p| p.into_inner());
        if claims
            .get(&self.daemon)
            .is_some_and(|claim| std::ptr::eq(claim.as_ptr(), self))
        {
            claims.remove(&self.daemon);
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn a_target_keeps_its_claim_across_reconnect_and_releases_it_when_rebound_or_removed() {
        let directory = DaemonIdentityDirectory::default();
        let first = directory.target("first");
        let second = directory.target("second");
        first.claim("daemon-a").unwrap().commit(|| {});
        first.claim("daemon-a").unwrap().commit(|| {});
        let error = second.claim("daemon-a").err().unwrap().to_string();
        assert!(error.contains("first") && error.contains("second") && error.contains("daemon-a"));
        second.claim("daemon-b").unwrap().commit(|| {});
        assert!(first.claim("daemon-b").is_err());
        assert!(
            second.claim("daemon-a").is_err(),
            "a failed claim cannot discard its existing binding"
        );
        first.claim("daemon-c").unwrap().commit(|| {});
        second.claim("daemon-a").unwrap().commit(|| {});
        drop(second);
        first.claim("daemon-a").unwrap().commit(|| {});
    }

    #[test]
    fn a_candidate_preserves_the_old_binding_and_only_successful_activation_swaps_it() {
        let directory = DaemonIdentityDirectory::default();
        let first = directory.target("first");
        let second = directory.target("second");
        first.claim("old").unwrap().commit(|| {});
        let changes = directory.subscribe();
        let pending = first.claim("new").unwrap();
        assert_eq!(directory.target_for("old").as_deref(), Some("first"));
        assert!(directory.target_for("new").is_none());
        assert!(!changes.has_changed().unwrap());
        assert!(second.claim("old").is_err());
        assert!(second.claim("new").is_err());
        drop(pending);
        assert!(second.claim("old").is_err());
        drop(second.claim("new").unwrap());
        let pending = first.claim("new").unwrap();
        pending.commit(|| {});
        assert!(changes.has_changed().unwrap());
        assert!(directory.target_for("old").is_none());
        assert_eq!(directory.target_for("new").as_deref(), Some("first"));
        assert!(second.claim("new").is_err());
        second.claim("old").unwrap().commit(|| {});
        assert_eq!(directory.target_for("old").as_deref(), Some("second"));
    }

    #[test]
    fn concurrent_candidates_cannot_claim_one_daemon_for_two_targets() {
        let directory = DaemonIdentityDirectory::default();
        let first = directory.target("first");
        let second = directory.target("second");
        let barrier = Arc::new(std::sync::Barrier::new(3));
        let tasks: Vec<_> = [first.clone(), second.clone()]
            .into_iter()
            .map(|owner| {
                let barrier = barrier.clone();
                std::thread::spawn(move || {
                    barrier.wait();
                    let claim = owner.claim("daemon");
                    barrier.wait();
                    claim.is_ok()
                })
            })
            .collect();
        barrier.wait();
        barrier.wait();
        assert_eq!(
            tasks
                .into_iter()
                .map(|task| task.join().unwrap())
                .filter(|success| *success)
                .count(),
            1
        );
    }
}

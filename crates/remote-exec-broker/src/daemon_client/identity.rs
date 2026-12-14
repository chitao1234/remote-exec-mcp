//! Target-owned daemon identity claims.

use std::collections::HashMap;
use std::sync::{Arc, Mutex, Weak};

use super::{DaemonClientError, DaemonLinkSlot};
use crate::config::ReverseTransport;
use crate::daemon_link::DaemonLink;
use remote_exec_proto::rpc::TargetInfoResponse;
use tokio::sync::watch;

#[derive(Clone, Debug, PartialEq, Eq, Hash)]
pub(crate) struct DaemonInstance {
    pub(crate) daemon_id: String,
    pub(crate) instance_id: String,
    pub(crate) dynamic_reverse: Option<ReverseTransport>,
}

impl DaemonInstance {
    pub(crate) fn new(daemon_id: String, instance_id: String) -> Self {
        Self {
            daemon_id,
            instance_id,
            dynamic_reverse: None,
        }
    }

    pub(crate) fn matches(&self, info: &TargetInfoResponse) -> bool {
        self.daemon_id == info.daemon_id && self.instance_id == info.daemon_instance_id
    }
}

impl From<&TargetInfoResponse> for DaemonInstance {
    fn from(info: &TargetInfoResponse) -> Self {
        Self::new(info.daemon_id.clone(), info.daemon_instance_id.clone())
    }
}

#[derive(Clone, Default)]
pub(crate) struct DaemonIdentityDirectory(Arc<Mutex<Directory>>);

#[derive(Default)]
struct Directory {
    owners: HashMap<String, IdentityOwner>,
    changes: watch::Sender<()>,
}

struct IdentityOwner {
    target: Weak<TargetIdentity>,
    target_name: Arc<str>,
    committed: bool,
    pending: usize,
}

#[derive(Clone)]
pub(crate) struct TargetIdentityBinding(Arc<TargetIdentity>);

struct TargetIdentity {
    target: Arc<str>,
    directory: DaemonIdentityDirectory,
    slot: DaemonLinkSlot,
    dynamic_reverse: Option<ReverseTransport>,
    activation: tokio::sync::Mutex<()>,
}

struct CandidateIdentityClaim {
    binding: TargetIdentityBinding,
    daemon_id: String,
    reserved: bool,
}

impl CandidateIdentityClaim {
    fn install(self, link: Arc<DaemonLink>) {
        let slot = self.binding.slot();
        self.commit(|| slot.install(link));
    }

    fn commit(mut self, install: impl FnOnce()) {
        let mut directory = self.binding.0.directory.0.lock().unwrap();
        let target = Arc::downgrade(&self.binding.0);

        let previous = directory
            .owners
            .iter_mut()
            .find(|(daemon_id, owner)| {
                daemon_id.as_str() != self.daemon_id
                    && owner.committed
                    && owner.target.ptr_eq(&target)
            })
            .map(|(daemon_id, owner)| {
                owner.committed = false;
                daemon_id.clone()
            });

        let owner = directory
            .owners
            .get_mut(&self.daemon_id)
            .expect("candidate identity reservation exists until commit");
        owner.pending -= 1;
        owner.committed = true;
        self.reserved = false;
        install();

        if let Some(previous) = previous {
            let release_previous = directory
                .owners
                .get(&previous)
                .is_some_and(|owner| owner.pending == 0);
            if release_previous {
                directory.owners.remove(&previous);
            }
        }

        let changes = directory.changes.clone();
        drop(directory);
        changes.send_replace(());
    }
}

impl Drop for CandidateIdentityClaim {
    fn drop(&mut self) {
        if !self.reserved {
            return;
        }
        let Ok(mut directory) = self.binding.0.directory.0.lock() else {
            // The directory already failed. Avoid a second panic during unwind.
            return;
        };
        let target = Arc::downgrade(&self.binding.0);
        let Some(owner) = directory.owners.get_mut(&self.daemon_id) else {
            return;
        };
        if !owner.target.ptr_eq(&target) {
            return;
        }
        owner.pending -= 1;

        let release = directory
            .owners
            .get(&self.daemon_id)
            .is_some_and(|owner| !owner.committed && owner.pending == 0);
        if release {
            directory.owners.remove(&self.daemon_id);
        }
        self.reserved = false;
    }
}

impl DaemonIdentityDirectory {
    pub(crate) fn target(&self, target: &str) -> TargetIdentityBinding {
        self.target_with_transport(target, None)
    }

    pub(crate) fn target_with_transport(
        &self,
        target: &str,
        dynamic_reverse: Option<ReverseTransport>,
    ) -> TargetIdentityBinding {
        TargetIdentityBinding(Arc::new(TargetIdentity {
            target: Arc::from(target),
            directory: self.clone(),
            slot: DaemonLinkSlot::default(),
            dynamic_reverse,
            activation: tokio::sync::Mutex::new(()),
        }))
    }

    fn binding_for(&self, daemon_id: &str) -> Option<Arc<TargetIdentity>> {
        let directory = self.0.lock().unwrap();
        let owner = directory.owners.get(daemon_id)?;
        owner.committed.then(|| owner.target.upgrade()).flatten()
    }

    pub(crate) fn target_for(
        &self,
        daemon_id: &str,
        dynamic_reverse: Option<ReverseTransport>,
    ) -> Option<Arc<str>> {
        self.binding_for(daemon_id)
            .filter(|owner| owner.dynamic_reverse == dynamic_reverse)
            .map(|owner| owner.target.clone())
    }

    pub(crate) fn connection(
        &self,
        daemon_id: &str,
        dynamic_reverse: Option<ReverseTransport>,
    ) -> super::ConnectionSnapshot {
        self.binding_for(daemon_id)
            .filter(|owner| owner.dynamic_reverse == dynamic_reverse)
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
        self.0.lock().unwrap().changes.subscribe()
    }
}

impl TargetIdentityBinding {
    pub(crate) fn dynamic_reverse(&self) -> Option<ReverseTransport> {
        self.0.dynamic_reverse
    }

    pub(crate) fn directory(&self) -> DaemonIdentityDirectory {
        self.0.directory.clone()
    }

    pub(crate) fn slot(&self) -> DaemonLinkSlot {
        self.0.slot.clone()
    }

    pub(crate) async fn activate(
        &self,
        link: DaemonLink,
    ) -> Result<Arc<DaemonLink>, DaemonClientError> {
        self.activate_and_publish(link, || {}).await
    }

    pub(crate) async fn activate_and_publish(
        &self,
        mut link: DaemonLink,
        publish: impl FnOnce(),
    ) -> Result<Arc<DaemonLink>, DaemonClientError> {
        // Serialize remote lease activation and local publication for this target.
        let _activation = self.0.activation.lock().await;
        if let Some(current) = self.0.slot.current_link() {
            if current.daemon_id() != link.daemon_id() {
                return Err(DaemonClientError::ConnectionRejected(anyhow::anyhow!(
                    "target `{}` already has a live daemon `{}`; candidate `{}` cannot replace it",
                    self.0.target,
                    current.daemon_id(),
                    link.daemon_id(),
                )));
            }
        }
        let claim = self.claim(link.daemon_id())?;
        link.activate().await?;
        let link = Arc::new(link);
        claim.commit(|| {
            self.0.slot.install(link.clone());
            // Recovery waiters must see the route when the directory wakes them.
            publish();
        });
        Ok(link)
    }

    pub(crate) fn bind_local(&self, link: Arc<DaemonLink>) -> Result<(), DaemonClientError> {
        self.claim(link.daemon_id())?.install(link);
        Ok(())
    }

    fn claim(&self, daemon_id: &str) -> Result<CandidateIdentityClaim, DaemonClientError> {
        let mut directory = self.0.directory.0.lock().unwrap();
        prune_dead_owners(&mut directory);

        let target = Arc::downgrade(&self.0);
        if let Some(owner) = directory.owners.get_mut(daemon_id) {
            if !owner.target.ptr_eq(&target) {
                return Err(DaemonClientError::ConnectionRejected(anyhow::anyhow!(
                    "target `{}` cannot bind daemon `{daemon_id}` because it is already bound to target `{}`; two targets for the same daemon are not supported",
                    self.0.target,
                    owner.target_name,
                )));
            }
            owner.pending += 1;
        } else {
            directory.owners.insert(
                daemon_id.to_owned(),
                IdentityOwner {
                    target,
                    target_name: self.0.target.clone(),
                    committed: false,
                    pending: 1,
                },
            );
        }

        Ok(CandidateIdentityClaim {
            binding: self.clone(),
            daemon_id: daemon_id.to_owned(),
            reserved: true,
        })
    }
}

fn prune_dead_owners(directory: &mut Directory) {
    directory
        .owners
        .retain(|_, owner| owner.target.strong_count() != 0);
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
        assert!(second.claim("daemon-a").is_err());
        first.claim("daemon-c").unwrap().commit(|| {});
        second.claim("daemon-a").unwrap().commit(|| {});
        drop(second);
        first.claim("daemon-a").unwrap().commit(|| {});
    }

    #[test]
    fn a_candidate_keeps_the_old_binding_until_it_commits() {
        let directory = DaemonIdentityDirectory::default();
        let first = directory.target("first");
        let second = directory.target("second");
        first.claim("old").unwrap().commit(|| {});
        let changes = directory.subscribe();
        let pending = first.claim("new").unwrap();
        assert_eq!(directory.target_for("old", None).as_deref(), Some("first"));
        assert!(directory.target_for("new", None).is_none());
        assert!(!changes.has_changed().unwrap());
        assert!(second.claim("old").is_err());
        assert!(second.claim("new").is_err());
        drop(pending);
        assert!(second.claim("old").is_err());
        drop(second.claim("new").unwrap());
        let pending = first.claim("new").unwrap();
        pending.commit(|| {});
        assert!(changes.has_changed().unwrap());
        assert!(directory.target_for("old", None).is_none());
        assert_eq!(directory.target_for("new", None).as_deref(), Some("first"));
        assert!(second.claim("new").is_err());
        second.claim("old").unwrap().commit(|| {});
        assert_eq!(directory.target_for("old", None).as_deref(), Some("second"));
    }

    #[test]
    fn a_dropped_target_releases_its_identity_claim_on_the_next_directory_access() {
        let directory = DaemonIdentityDirectory::default();
        let first = directory.target("first");
        first.claim("daemon-a").unwrap().commit(|| {});
        drop(first);
        let second = directory.target("second");
        second.claim("daemon-a").unwrap().commit(|| {});
        assert_eq!(
            directory.target_for("daemon-a", None).as_deref(),
            Some("second")
        );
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

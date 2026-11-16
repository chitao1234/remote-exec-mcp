//! Target-owned daemon identity claims. Transport reconnects do not release a
//! binding; two independent targets cannot take turns fencing the same daemon.
use std::collections::HashMap;
use std::sync::{Arc, Mutex, Weak};

use super::DaemonClientError;

#[derive(Clone, Default)]
pub(crate) struct DaemonIdentityDirectory {
    claims: Arc<Mutex<HashMap<String, Weak<Claim>>>>,
}

struct Claim {
    target: String,
    owner: usize,
    daemon: String,
    directory: DaemonIdentityDirectory,
}

#[derive(Clone)]
pub(crate) struct TargetIdentityBinding(Arc<TargetIdentity>);

struct TargetIdentity {
    target: String,
    directory: DaemonIdentityDirectory,
    current: Mutex<Option<Arc<Claim>>>,
    pending_driver: Mutex<Option<remote_exec_mux::MuxHandle>>,
}

pub(crate) struct CandidateIdentityClaim {
    binding: TargetIdentityBinding,
    claim: Arc<Claim>,
}

impl CandidateIdentityClaim {
    pub(crate) fn commit(self) {
        let previous = self
            .binding
            .0
            .current
            .lock()
            .unwrap_or_else(|p| p.into_inner())
            .replace(self.claim.clone());
        drop(previous);
    }
}

impl DaemonIdentityDirectory {
    pub(crate) fn target(&self, target: &str) -> TargetIdentityBinding {
        TargetIdentityBinding(Arc::new(TargetIdentity {
            target: target.to_owned(),
            directory: self.clone(),
            current: Mutex::new(None),
            pending_driver: Mutex::new(None),
        }))
    }
}

impl TargetIdentityBinding {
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

    pub(crate) fn claim(
        &self,
        daemon_id: &str,
    ) -> Result<CandidateIdentityClaim, DaemonClientError> {
        let mut claims = self
            .0
            .directory
            .claims
            .lock()
            .unwrap_or_else(|p| p.into_inner());
        let owner = Arc::as_ptr(&self.0) as usize;
        if let Some(claim) = claims.get(daemon_id).and_then(Weak::upgrade) {
            // Release the directory lock before dropping a possibly last
            // strong claim: its destructor removes its own directory entry.
            drop(claims);
            if claim.owner != owner {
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
        claims.retain(|_, claim| claim.strong_count() != 0);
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
        first.claim("daemon-a").unwrap().commit();
        first.claim("daemon-a").unwrap().commit();
        let error = second.claim("daemon-a").err().unwrap().to_string();
        assert!(error.contains("first") && error.contains("second") && error.contains("daemon-a"));
        second.claim("daemon-b").unwrap().commit();
        assert!(first.claim("daemon-b").is_err());
        assert!(
            second.claim("daemon-a").is_err(),
            "a failed claim cannot discard its existing binding"
        );
        first.claim("daemon-c").unwrap().commit();
        second.claim("daemon-a").unwrap().commit();
        drop(second);
        first.claim("daemon-a").unwrap().commit();
    }

    #[test]
    fn a_candidate_preserves_the_old_binding_and_only_successful_activation_swaps_it() {
        let directory = DaemonIdentityDirectory::default();
        let first = directory.target("first");
        let second = directory.target("second");
        first.claim("old").unwrap().commit();
        let pending = first.claim("new").unwrap();
        assert!(second.claim("old").is_err());
        assert!(second.claim("new").is_err());
        drop(pending);
        assert!(second.claim("old").is_err());
        drop(second.claim("new").unwrap());
        let pending = first.claim("new").unwrap();
        pending.commit();
        assert!(second.claim("new").is_err());
        second.claim("old").unwrap().commit();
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

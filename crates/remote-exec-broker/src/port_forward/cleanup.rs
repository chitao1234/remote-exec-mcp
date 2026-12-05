//! Target-owned release of remote forward resources after the broker relay ends.

use std::collections::{HashMap, VecDeque};
use std::sync::{Arc, Mutex, Weak};
use std::time::Duration;

use futures_util::StreamExt;
use futures_util::future::BoxFuture;
use futures_util::stream::FuturesUnordered;
use remote_exec_proto::error::Error as DomainError;
use remote_exec_proto::port_forward::ForwardId;
use remote_exec_proto::rpc::RpcErrorCode;
use tokio::sync::{Notify, watch};
use tokio_util::sync::CancellationToken;

use super::ForwardRecordPermit;
use crate::daemon_client::{DaemonClientError, DaemonLinkSlot};
use crate::daemon_link::DaemonLink;

const MAX_IN_FLIGHT: usize = 16;
const RETRY_DELAY: Duration = Duration::from_millis(500);

type Completion = Option<Result<(), DomainError>>;
type Identity = (String, String);
type Key = (Identity, ForwardId);
type Attempt = BoxFuture<'static, (CleanupWork, Result<(), DaemonClientError>)>;

pub(crate) struct CleanupWork {
    pub(crate) daemon_id: String,
    pub(crate) daemon_instance_id: String,
    pub(crate) forward_id: ForwardId,
    // The public record and its target cleanup entries share one admission permit.
    pub(crate) record: Arc<ForwardRecordPermit>,
    pub(crate) deadline: tokio::time::Instant,
}

impl CleanupWork {
    fn identity(&self) -> Identity {
        (self.daemon_id.clone(), self.daemon_instance_id.clone())
    }

    fn unconfirmed(&self, message: impl Into<String>) -> DomainError {
        DomainError::new(RpcErrorCode::ForwardCleanupUnconfirmed, message)
            .with_instance_id(&self.daemon_instance_id)
            .with_extension(
                "daemon_id",
                remote_exec_proto::id_tlv::extensions::ExtensionValue::string(
                    self.daemon_id.clone(),
                ),
            )
    }

    fn key(&self) -> Key {
        (self.identity(), self.forward_id.clone())
    }
}

#[derive(Default)]
struct Pending {
    waiting: HashMap<Identity, VecDeque<CleanupWork>>,
    completions: HashMap<Key, watch::Sender<Completion>>,
}

#[derive(Default)]
struct Queue {
    // None means that the owning target has ended. There is no separate closed flag.
    pending: Mutex<Option<Pending>>,
    wake: Notify,
}

impl Queue {
    fn close(&self) {
        let pending = self
            .pending
            .lock()
            .unwrap_or_else(|p| p.into_inner())
            .take();
        let Some(pending) = pending else { return };
        if !pending.completions.is_empty() {
            tracing::warn!(
                pending = pending.completions.len(),
                "target ended with remote forward release unconfirmed"
            );
        }
        for ((identity, _), completion) in pending.completions {
            completion.send_replace(Some(Err(owner_ended(&identity))));
        }
    }

    fn complete(&self, work: CleanupWork, result: Result<(), DomainError>) {
        let key = work.key();
        drop(work.record);
        if let Some(pending) = self
            .pending
            .lock()
            .unwrap_or_else(|p| p.into_inner())
            .as_mut()
        {
            if let Some(completion) = pending.completions.remove(&key) {
                completion.send_replace(Some(result));
            }
        }
    }

    fn expire_waiting(&self) -> Option<tokio::time::Instant> {
        let mut state = self.pending.lock().unwrap_or_else(|p| p.into_inner());
        let Pending {
            waiting,
            completions,
        } = state.as_mut()?;
        let now = tokio::time::Instant::now();
        let mut next = None;
        waiting.retain(|_, queue| {
            let mut expired = Vec::new();
            queue.retain(|work| {
                if work.deadline <= now {
                    expired.push((
                        work.key(),
                        work.unconfirmed("forward close deadline elapsed"),
                    ));
                    false
                } else {
                    next = Some(
                        next.map_or(work.deadline, |deadline: tokio::time::Instant| {
                            deadline.min(work.deadline)
                        }),
                    );
                    true
                }
            });
            for (key, error) in expired {
                if let Some(completion) = completions.remove(&key) {
                    completion.send_replace(Some(Err(error)));
                }
            }
            !queue.is_empty()
        });
        next
    }

    fn retry(&self, work: CleanupWork) {
        if let Some(pending) = self
            .pending
            .lock()
            .unwrap_or_else(|p| p.into_inner())
            .as_mut()
        {
            pending
                .waiting
                .entry(work.identity())
                .or_default()
                .push_back(work);
        }
    }
}

#[derive(Clone)]
pub(crate) struct ForwardCleanupHandle {
    queue: Arc<Queue>,
}

impl ForwardCleanupHandle {
    pub(crate) fn close(&self) {
        self.queue.close();
    }

    /// Ownership transfers synchronously; dropping a waiter never cancels release.
    pub(crate) fn submit(&self, work: CleanupWork) -> watch::Receiver<Completion> {
        let mut state = self.queue.pending.lock().unwrap_or_else(|p| p.into_inner());
        let Some(pending) = state.as_mut() else {
            return watch::channel(Some(Err(owner_ended(&work.identity())))).1;
        };
        let key = work.key();
        if let Some(completion) = pending.completions.get(&key) {
            return completion.subscribe();
        }
        let (completion, receiver) = watch::channel(None);
        pending.completions.insert(key, completion);
        pending
            .waiting
            .entry(work.identity())
            .or_default()
            .push_back(work);
        self.queue.wake.notify_one();
        receiver
    }

    pub(crate) fn remote(
        slot: DaemonLinkSlot,
        cancel: CancellationToken,
    ) -> (Self, ForwardCleanupWorker) {
        let changes = slot.subscribe();
        Self::new(CleanupSource::Remote { slot, changes }, cancel)
    }

    pub(crate) fn local(
        link: &Arc<DaemonLink>,
        cancel: CancellationToken,
    ) -> (Self, ForwardCleanupWorker) {
        Self::new(
            CleanupSource::Local {
                link: Arc::downgrade(link),
                changes: link.state(),
            },
            cancel,
        )
    }

    fn new(source: CleanupSource, cancel: CancellationToken) -> (Self, ForwardCleanupWorker) {
        let queue = Arc::new(Queue {
            pending: Mutex::new(Some(Pending::default())),
            wake: Notify::new(),
        });
        (
            Self {
                queue: queue.clone(),
            },
            ForwardCleanupWorker {
                queue,
                source,
                cancel,
            },
        )
    }
}

enum CleanupSource {
    Remote {
        slot: DaemonLinkSlot,
        changes: watch::Receiver<crate::daemon_client::ConnectionSnapshot>,
    },
    Local {
        link: Weak<DaemonLink>,
        changes: watch::Receiver<remote_exec_mux::MuxState>,
    },
}

impl CleanupSource {
    fn snapshot(&self) -> (Option<Identity>, Option<Arc<DaemonLink>>) {
        let (info, link) = match self {
            Self::Remote { slot, .. } => {
                let snapshot = slot.snapshot();
                (snapshot.last_info, snapshot.link)
            }
            Self::Local { link, .. } => {
                let link = link.upgrade();
                (link.as_ref().map(|link| link.cached_info()), link)
            }
        };
        (
            info.map(|info| (info.daemon_id.clone(), info.daemon_instance_id.clone())),
            link.filter(|link| !link.is_closed()),
        )
    }

    async fn changed(&mut self) -> bool {
        match self {
            Self::Remote { changes, .. } => changes.changed().await.is_ok(),
            Self::Local { changes, .. } => changes.changed().await.is_ok(),
        }
    }
}

pub(crate) struct ForwardCleanupWorker {
    queue: Arc<Queue>,
    source: CleanupSource,
    cancel: CancellationToken,
}

impl ForwardCleanupWorker {
    pub(crate) async fn run(mut self) {
        let mut attempts = FuturesUnordered::<Attempt>::new();
        let mut retry_at = None;
        loop {
            if self.cancel.is_cancelled() {
                break;
            }
            if retry_at.is_some_and(|deadline| tokio::time::Instant::now() >= deadline) {
                retry_at = None;
            }
            let (identity, link) = self.source.snapshot();
            if let Some(identity) = &identity {
                self.confirm_previous_instances(identity);
            }
            let expires_at = self.queue.expire_waiting();
            if retry_at.is_none() {
                if let (Some(identity), Some(link)) = (identity, link) {
                    self.start_attempts(&identity, &link, &mut attempts);
                }
            }
            // Never retain a disconnected or replaced connection while waiting.
            tokio::select! {
                _ = self.cancel.cancelled() => break,
                changed = self.source.changed() => if !changed { break },
                _ = self.queue.wake.notified() => {},
                result = attempts.next(), if !attempts.is_empty() => {
                    if let Some((work, result)) = result {
                        match result {
                            Ok(()) => self.queue.complete(work, Ok(())),
                            Err(error) => {
                                let (current, _) = self.source.snapshot();
                                if current.is_some_and(|(daemon, instance)| daemon == work.daemon_id
                                    && instance != work.daemon_instance_id)
                                {
                                    self.queue.complete(work, Ok(()));
                                    continue;
                                }
                                tracing::debug!(
                                    daemon_id = work.daemon_id,
                                    instance_id = work.daemon_instance_id,
                                    forward_id = work.forward_id.as_str(),
                                    %error,
                                    "remote forward release attempt failed"
                                );
                                let retryable = matches!(&error,
                                    DaemonClientError::RequestTimeout(_) | DaemonClientError::Transport(_) | DaemonClientError::Decode(_))
                                    || matches!(&error, DaemonClientError::Rpc { error } if error.retryable);
                                if retryable && tokio::time::Instant::now() < work.deadline {
                                    self.queue.retry(work);
                                    retry_at = Some(tokio::time::Instant::now() + RETRY_DELAY);
                                } else {
                                    let result = work.unconfirmed(format!("remote forward removal unconfirmed: {error}"));
                                    self.queue.complete(work, Err(result));
                                }
                            }
                        }
                    }
                },
                _ = async {
                    match retry_at.into_iter().chain(expires_at).min() {
                        Some(deadline) => tokio::time::sleep_until(deadline).await,
                        None => std::future::pending().await,
                    }
                } => {},
            }
        }
        // Dropping attempts aborts their mux streams; Queue::close publishes honest
        // unconfirmed results for both queued and in-flight work.
    }

    fn confirm_previous_instances(&self, current: &Identity) {
        let retired = {
            let mut state = self.queue.pending.lock().unwrap_or_else(|p| p.into_inner());
            let Some(pending) = state.as_mut() else {
                return;
            };
            let identities: Vec<_> = pending
                .waiting
                .keys()
                .filter(|identity| identity.0 == current.0 && identity.1 != current.1)
                .cloned()
                .collect();
            identities
                .into_iter()
                .filter_map(|identity| pending.waiting.remove(&identity))
                .collect::<Vec<_>>()
        };
        for waiting in retired {
            for work in waiting {
                self.queue.complete(work, Ok(()));
            }
        }
    }

    fn start_attempts(
        &self,
        identity: &Identity,
        link: &Arc<DaemonLink>,
        attempts: &mut FuturesUnordered<Attempt>,
    ) {
        let mut state = self.queue.pending.lock().unwrap_or_else(|p| p.into_inner());
        let Some(pending) = state.as_mut() else {
            return;
        };
        let Some(waiting) = pending.waiting.get_mut(identity) else {
            return;
        };
        while attempts.len() < MAX_IN_FLIGHT {
            let Some(work) = waiting.pop_front() else {
                break;
            };
            let link = link.clone();
            attempts.push(Box::pin(async move {
                let result = tokio::time::timeout_at(
                    work.deadline,
                    link.remove_forward_cleanup(work.forward_id.as_str()),
                )
                .await
                .unwrap_or_else(|error| Err(DaemonClientError::RequestTimeout(error.into())));
                (work, result)
            }));
        }
        if waiting.is_empty() {
            pending.waiting.remove(identity);
        }
    }
}

impl Drop for ForwardCleanupWorker {
    fn drop(&mut self) {
        self.queue.close();
    }
}

fn owner_ended(identity: &Identity) -> DomainError {
    DomainError::new(
        RpcErrorCode::ForwardCleanupUnconfirmed,
        "target ended before remote forward removal was confirmed",
    )
    .with_instance_id(&identity.1)
    .with_extension(
        "daemon_id",
        remote_exec_proto::id_tlv::extensions::ExtensionValue::string(identity.0.clone()),
    )
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::daemon_link::health_tests::peer_link;
    use remote_exec_mux::read_frame;
    use remote_exec_proto::generated::contract::MessageKind;
    use remote_exec_proto::wire_contract::{ForwardRemove, ForwardRemoveAck};
    use remote_exec_test_support::test_helpers::within;

    fn work(id: &str, record: Arc<ForwardRecordPermit>) -> CleanupWork {
        CleanupWork {
            daemon_id: crate::daemon_link::test_identity_id("test"),
            daemon_instance_id: format!("inst_{}", "01".repeat(16)),
            forward_id: ForwardId::new(id),
            record,
            deadline: tokio::time::Instant::now() + super::super::FORWARD_CLOSE_TIMEOUT,
        }
    }

    async fn completion(receiver: &mut watch::Receiver<Completion>) -> Result<(), DomainError> {
        tokio::time::timeout(Duration::from_secs(3), async {
            loop {
                if let Some(result) = receiver.borrow_and_update().clone() {
                    return result;
                }
                receiver
                    .changed()
                    .await
                    .expect("cleanup owner publishes its result before ending");
            }
        })
        .await
        .expect("cleanup completion is bounded in this test")
    }

    async fn acknowledge(stream: &mut remote_exec_mux::MuxStream, id: &str) {
        remote_exec_mux::write_message::<
            remote_exec_proto::generated::messages::message::ForwardRemoveAck,
        >(
            stream,
            &ForwardRemoveAck {
                forward_id: id.into(),
            },
        )
        .await
        .unwrap();
    }

    #[tokio::test]
    async fn slow_remove_ack_is_accepted_without_restarting_the_attempt() {
        use futures_util::FutureExt;
        let (link, _peer, mut inbound, _gate) = peer_link().await;
        link.initialize_metadata("test", None, None).unwrap();
        tokio::time::pause();
        let cancel = CancellationToken::new();
        let (handle, worker) = ForwardCleanupHandle::local(&link, cancel.clone());
        let mut done = handle.submit(work("slow", ForwardRecordPermit::test_permit()));
        let task = tokio::spawn(worker.run());
        let mut stream = inbound.recv().await.unwrap();
        read_frame(&mut stream).await.unwrap();
        tokio::time::advance(Duration::from_secs(3)).await;
        assert!(done.borrow().is_none());
        assert!(stream.abort_handle().closed().now_or_never().is_none());
        assert!(
            link.is_idle(),
            "waiting cleanup must not pin the connection"
        );
        acknowledge(&mut stream, "slow").await;
        completion(&mut done).await.unwrap();
        cancel.cancel();
        task.await.unwrap();
    }

    #[tokio::test]
    async fn timed_out_remove_retries_after_ten_seconds_within_the_same_close_budget() {
        use futures_util::FutureExt;
        let (link, _peer, mut inbound, _gate) = peer_link().await;
        link.initialize_metadata("test", None, None).unwrap();
        tokio::time::pause();
        let cancel = CancellationToken::new();
        let (handle, worker) = ForwardCleanupHandle::local(&link, cancel.clone());
        let mut done = handle.submit(work("retry", ForwardRecordPermit::test_permit()));
        let task = tokio::spawn(worker.run());
        let mut first = inbound.recv().await.unwrap();
        read_frame(&mut first).await.unwrap();
        tokio::time::advance(Duration::from_secs(9)).await;
        assert!(first.abort_handle().closed().now_or_never().is_none());
        tokio::time::advance(Duration::from_secs(1)).await;
        first.abort_handle().closed().await;
        assert!(done.borrow().is_none());
        tokio::time::advance(RETRY_DELAY).await;
        let mut retry = inbound.recv().await.unwrap();
        read_frame(&mut retry).await.unwrap();
        acknowledge(&mut retry, "retry").await;
        completion(&mut done).await.unwrap();
        assert!(link.is_idle());
        cancel.cancel();
        task.await.unwrap();
    }

    #[tokio::test]
    async fn waiting_for_reconnect_leaves_only_the_remaining_close_budget_for_remove() {
        let (link, _peer, mut inbound, _gate) = peer_link().await;
        link.initialize_metadata("test", None, None).unwrap();
        tokio::time::pause();
        let cancel = CancellationToken::new();
        let slot = DaemonLinkSlot::default();
        let (handle, worker) = ForwardCleanupHandle::remote(slot.clone(), cancel.clone());
        let request = work("reconnected", ForwardRecordPermit::test_permit());
        let deadline = request.deadline;
        let mut done = handle.submit(request);
        let task = tokio::spawn(worker.run());
        tokio::time::advance(Duration::from_secs(25)).await;
        slot.install(link.clone());
        let mut stream = inbound.recv().await.unwrap();
        read_frame(&mut stream).await.unwrap();
        tokio::time::advance(Duration::from_secs(5)).await;
        let error = completion(&mut done).await.unwrap_err();
        assert_eq!(
            error.code.as_str(),
            RpcErrorCode::ForwardCleanupUnconfirmed.wire_value()
        );
        // Tokio timers round to a clock tick; the remaining five seconds must
        // still cut this attempt short of its ordinary ten-second timeout.
        let now = tokio::time::Instant::now();
        assert!(now >= deadline && now < deadline + Duration::from_secs(1));
        stream.abort_handle().closed().await;
        cancel.cancel();
        task.await.unwrap();
    }

    #[tokio::test]
    async fn caller_drop_and_duplicate_submit_keep_one_cleanup_without_idle_pin() {
        within(
            Duration::from_secs(10),
            "caller_drop_and_duplicate_submit_keep_one_cleanup_without_idle_pin",
            async {
                let (link, _peer, mut inbound, _gate) = peer_link().await;
                link.initialize_metadata("test", None, None).unwrap();
                let slot = DaemonLinkSlot::default();
                let cancel = CancellationToken::new();
                let (handle, worker) = ForwardCleanupHandle::remote(slot.clone(), cancel.clone());
                let task = tokio::spawn(worker.run());
                let record = ForwardRecordPermit::test_permit();
                let retained = Arc::downgrade(&record);
                drop(handle.submit(work("one", record.clone())));
                let mut first = handle.submit(work("one", record.clone()));
                let mut second = handle.submit(work("one", record.clone()));
                drop(record);
                assert!(retained.upgrade().is_some());
                slot.install(link.clone());
                let mut stream = inbound.recv().await.unwrap();
                let (kind, body) = read_frame(&mut stream).await.unwrap();
                assert_eq!(kind, MessageKind::ForwardRemove);
                assert_eq!(
                    remote_exec_proto::message_codec::decode::<
                        remote_exec_proto::generated::messages::message::ForwardRemove,
                    >(&body, stream.protocol_minor())
                    .unwrap()
                    .forward_id,
                    "one"
                );
                assert!(
                    link.is_idle(),
                    "unconfirmed cleanup must not defer normal link rotation"
                );
                assert!(
                    tokio::time::timeout(Duration::from_millis(50), inbound.recv())
                        .await
                        .is_err()
                );
                acknowledge(&mut stream, "one").await;
                completion(&mut first).await.unwrap();
                completion(&mut second).await.unwrap();
                assert!(retained.upgrade().is_none());
                cancel.cancel();
                task.await.unwrap();
            },
        )
        .await;
    }

    #[tokio::test]
    async fn disconnected_cleanup_expires_and_returns_the_permit() {
        let cancel = CancellationToken::new();
        let (handle, worker) =
            ForwardCleanupHandle::remote(DaemonLinkSlot::default(), cancel.clone());
        let record = ForwardRecordPermit::test_permit();
        let retained = Arc::downgrade(&record);
        let mut request = work("offline", record.clone());
        request.deadline = tokio::time::Instant::now() + Duration::from_millis(25);
        let mut first = handle.submit(request);
        let mut duplicate = handle.submit(work("offline", record));
        let task = tokio::spawn(worker.run());
        let error = completion(&mut first).await.unwrap_err();
        assert_eq!(
            error.code.as_str(),
            RpcErrorCode::ForwardCleanupUnconfirmed.wire_value()
        );
        assert_eq!(error, completion(&mut duplicate).await.unwrap_err());
        assert!(retained.upgrade().is_none());
        cancel.cancel();
        task.await.unwrap();
    }

    #[tokio::test]
    async fn stalled_remove_does_not_block_other_cleanup() {
        within(
            Duration::from_secs(10),
            "stalled_remove_does_not_block_other_cleanup",
            async {
                let (link, _peer, mut inbound, _gate) = peer_link().await;
                link.initialize_metadata("test", None, None).unwrap();
                let cancel = CancellationToken::new();
                let (handle, worker) = ForwardCleanupHandle::local(&link, cancel.clone());
                let mut stalled =
                    handle.submit(work("stalled", ForwardRecordPermit::test_permit()));
                let mut sibling =
                    handle.submit(work("sibling", ForwardRecordPermit::test_permit()));
                let task = tokio::spawn(worker.run());
                let mut held = Vec::new();
                for _ in 0..2 {
                    let mut stream = tokio::time::timeout(Duration::from_secs(1), inbound.recv())
                        .await
                        .unwrap()
                        .unwrap();
                    let (_, body) = read_frame(&mut stream).await.unwrap();
                    let removal: ForwardRemove =
                        remote_exec_proto::message_codec::decode::<
                            remote_exec_proto::generated::messages::message::ForwardRemove,
                        >(&body, stream.protocol_minor())
                        .unwrap();
                    if removal.forward_id == "sibling" {
                        acknowledge(&mut stream, "sibling").await;
                    } else {
                        held.push(stream);
                    }
                }
                completion(&mut sibling).await.unwrap();
                assert!(stalled.borrow().is_none());
                cancel.cancel();
                task.await.unwrap();
                let error = completion(&mut stalled).await.unwrap_err();
                assert_eq!(error.code.as_str(), "forward_cleanup_unconfirmed");
            },
        )
        .await;
    }

    #[tokio::test]
    async fn principal_mismatch_waits_but_verified_new_instance_releases_old_work() {
        within(
            Duration::from_secs(10),
            "principal_mismatch_waits_but_verified_new_instance_releases_old_work",
            async {
                let (link, _peer, mut inbound, _gate) = peer_link().await;
                link.initialize_metadata("test", None, None).unwrap();
                let slot = DaemonLinkSlot::default();
                let cancel = CancellationToken::new();
                let (handle, worker) = ForwardCleanupHandle::remote(slot.clone(), cancel.clone());
                let record = ForwardRecordPermit::test_permit();
                let retained = Arc::downgrade(&record);
                let mut foreign = work("foreign", record);
                foreign.daemon_id = "00000000-0000-4000-8000-0000000000a2".into();
                let mut foreign_done = handle.submit(foreign);
                let mut retired = work("retired", ForwardRecordPermit::test_permit());
                retired.daemon_instance_id = "old-instance".into();
                let mut retired_done = handle.submit(retired);
                let task = tokio::spawn(worker.run());
                slot.install(link);
                completion(&mut retired_done).await.unwrap();
                assert!(foreign_done.borrow().is_none());
                assert!(retained.upgrade().is_some());
                assert!(
                    tokio::time::timeout(Duration::from_millis(50), inbound.recv())
                        .await
                        .is_err()
                );
                cancel.cancel();
                task.await.unwrap();
                assert!(completion(&mut foreign_done).await.is_err());
                assert!(retained.upgrade().is_none());
                let mut after_owner =
                    handle.submit(work("after-owner", ForwardRecordPermit::test_permit()));
                assert!(completion(&mut after_owner).await.is_err());
            },
        )
        .await;
    }

    #[tokio::test]
    async fn malformed_ack_retries_with_backoff_then_recovers() {
        within(
            Duration::from_secs(10),
            "malformed_ack_retries_with_backoff_then_recovers",
            async {
                let (link, _peer, mut inbound, _gate) = peer_link().await;
                link.initialize_metadata("test", None, None).unwrap();
                let cancel = CancellationToken::new();
                let (handle, worker) = ForwardCleanupHandle::local(&link, cancel.clone());
                let mut done = handle.submit(work("recover", ForwardRecordPermit::test_permit()));
                let task = tokio::spawn(worker.run());
                let mut first = inbound.recv().await.unwrap();
                read_frame(&mut first).await.unwrap();
                acknowledge(&mut first, "wrong-id").await;
                assert!(
                    tokio::time::timeout(Duration::from_millis(100), inbound.recv())
                        .await
                        .is_err()
                );
                assert!(
                    done.borrow().is_none(),
                    "a failed attempt does not abandon target ownership"
                );
                let mut retry = tokio::time::timeout(Duration::from_secs(2), inbound.recv())
                    .await
                    .unwrap()
                    .unwrap();
                read_frame(&mut retry).await.unwrap();
                acknowledge(&mut retry, "recover").await;
                completion(&mut done).await.unwrap();
                cancel.cancel();
                task.await.unwrap();
            },
        )
        .await;
    }

    #[test]
    fn worker_drop_before_start_reports_unconfirmed_and_releases_permit() {
        let (handle, worker) =
            ForwardCleanupHandle::remote(DaemonLinkSlot::default(), CancellationToken::new());
        let record = ForwardRecordPermit::test_permit();
        let retained = Arc::downgrade(&record);
        let done = handle.submit(work("queued", record));
        drop(worker);
        assert!(matches!(&*done.borrow(), Some(Err(_))));
        assert!(retained.upgrade().is_none());
        let done = handle.submit(work("late", ForwardRecordPermit::test_permit()));
        assert!(matches!(&*done.borrow(), Some(Err(_))));
    }
}

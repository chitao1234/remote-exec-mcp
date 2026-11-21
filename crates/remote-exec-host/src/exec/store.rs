use std::collections::HashMap;
use std::ops::{Deref, DerefMut};
use std::sync::{Arc, Mutex as TableMutex, MutexGuard};
use std::time::{Duration, Instant};

use remote_exec_util::reconnect_log::ReconnectLog;
use tokio::sync::{Mutex, OwnedMutexGuard};
use tokio_util::sync::CancellationToken;

use crate::HostRpcError;
use remote_exec_proto::rpc::RpcErrorCode;

use super::session::{LiveSession, SessionOutput};

type SharedSession = Arc<Mutex<LiveSession>>;
const DEFAULT_SESSION_LIMIT: usize = 64;
const WARNING_THRESHOLD_HEADROOM: usize = 4;
const CONTROL_QUEUE_LIMIT: u32 = 64;

fn session_matches(entry: &SessionEntry, session: &SharedSession) -> bool {
    Arc::ptr_eq(&entry.session, session)
}

#[derive(Clone)]
struct SessionEntry {
    session: SharedSession,
    output: SessionOutput,
    owner: String,
    last_touched_at: Instant,
    controls: Arc<tokio::sync::Semaphore>,
    removed: tokio_util::sync::CancellationToken,
    retirement: Option<ExecSourceRetirement>,
}

/// Receipt for one actual source retirement, shared by concurrent admissions.
#[derive(Clone)]
pub struct ExecSourceRetirement {
    session_id: String,
    done: tokio_util::sync::CancellationToken,
}

impl ExecSourceRetirement {
    pub fn session_id(&self) -> &str {
        &self.session_id
    }
    pub async fn wait(&self) {
        self.done.cancelled().await;
    }
}

pub(crate) struct RetirementWork {
    receipt: ExecSourceRetirement,
    output: SessionOutput,
    mode: RetirementMode,
}

#[derive(Clone, Copy)]
pub(crate) enum RetirementMode {
    /// Stop and preserve the last output attachment until it sees completion.
    Capacity,
    /// The broker has saved the exact terminal boundary.
    Committed,
    /// Recovery/output rights were explicitly abandoned.
    Abandon,
}

pub struct InsertOutcome {
    pub crossed_warning_threshold: bool,
    pub warning_threshold: usize,
    pub lease: SessionLease,
}

#[cfg(test)]
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct SessionLimitReached;

#[cfg(test)]
impl std::fmt::Display for SessionLimitReached {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.write_str("exec session limit reached")
    }
}

#[cfg(test)]
impl std::error::Error for SessionLimitReached {}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum SessionLockError {
    UnknownSession,
    TimedOut,
}

/// Existing resource-owner identity; this value adds no owner registry.
#[derive(Clone)]
pub struct ExecOwner {
    token: String,
    expired: CancellationToken,
    limit: usize,
}

impl ExecOwner {
    pub fn new(token: String, expired: CancellationToken, limit: usize) -> Self {
        assert!(limit > 0);
        Self {
            token,
            expired,
            limit,
        }
    }
    pub fn token(&self) -> &str {
        &self.token
    }
    pub fn check_active(&self) -> Result<(), HostRpcError> {
        if self.expired.is_cancelled() {
            return Err(HostRpcError::new(
                RpcErrorCode::DaemonUnavailable,
                "broker resource owner has expired",
            ));
        }
        Ok(())
    }
    pub async fn expired(&self) {
        self.expired.cancelled().await;
    }
}

#[derive(Default)]
struct SessionTable {
    sessions: HashMap<String, SessionEntry>,
    pending_by_owner: HashMap<String, usize>,
}

impl SessionTable {
    fn pending_count(&self) -> usize {
        self.pending_by_owner.values().sum()
    }
    fn release_pending(&mut self, owner: &str) {
        let count = self
            .pending_by_owner
            .get_mut(owner)
            .expect("reserved owner slot");
        *count -= 1;
        if *count == 0 {
            self.pending_by_owner.remove(owner);
        }
    }
}

#[derive(Clone)]
pub struct SessionStore {
    inner: Arc<TableMutex<SessionTable>>,
    limit: usize,
}

pub struct SessionReservation {
    inner: Arc<TableMutex<SessionTable>>,
    owner: String,
    active: bool,
}

impl Drop for SessionReservation {
    fn drop(&mut self) {
        if self.active {
            self.inner
                .lock()
                .unwrap_or_else(|p| p.into_inner())
                .release_pending(&self.owner);
        }
    }
}

pub(crate) enum SessionAdmission {
    Reserved(SessionReservation),
    Retiring(ExecSourceRetirement, Option<RetirementWork>),
}

pub struct SessionLease {
    inner: Arc<TableMutex<SessionTable>>,
    session_id: String,
    session: SharedSession,
    guard: OwnedMutexGuard<LiveSession>,
}

impl SessionStore {
    pub fn new(limit: usize) -> Self {
        assert!(limit > 0, "session store limit must be greater than zero");
        Self {
            inner: Arc::new(TableMutex::new(SessionTable::default())),
            limit,
        }
    }

    #[cfg(test)]
    pub async fn insert(
        &self,
        session_id: String,
        session: LiveSession,
    ) -> Result<InsertOutcome, SessionLimitReached> {
        let replacing = self.table().sessions.contains_key(&session_id);
        let reservation = if replacing {
            SessionReservation {
                inner: self.inner.clone(),
                owner: "test".to_string(),
                active: false,
            }
        } else {
            match self.reserve_slot("test").await {
                Ok(reservation) => reservation,
                Err(error) => {
                    let mut session = session;
                    session.discard_capture().await;
                    return Err(error);
                }
            }
        };
        Ok(self.insert_reserved(session_id, session, reservation))
    }

    fn table(&self) -> MutexGuard<'_, SessionTable> {
        self.inner.lock().unwrap_or_else(|p| p.into_inner())
    }

    #[cfg(test)]
    pub async fn reserve_slot(
        &self,
        owner: &str,
    ) -> Result<SessionReservation, SessionLimitReached> {
        let mut table = self.table();
        if table.sessions.len() + table.pending_count() >= self.limit {
            return Err(SessionLimitReached);
        }
        *table.pending_by_owner.entry(owner.to_string()).or_default() += 1;
        Ok(SessionReservation {
            inner: self.inner.clone(),
            owner: owner.to_string(),
            active: true,
        })
    }

    pub(crate) fn admit(&self, owner: &ExecOwner) -> Result<SessionAdmission, HostRpcError> {
        let mut table = self.table();
        owner.check_active()?;
        let owned = table
            .sessions
            .values()
            .filter(|entry| entry.owner == owner.token)
            .count();
        let pending = table
            .pending_by_owner
            .get(&owner.token)
            .copied()
            .unwrap_or(0);
        let owner_full = owned + pending >= owner.limit;
        let global_full = table.sessions.len() + table.pending_count() >= self.limit;
        if !owner_full && !global_full {
            *table
                .pending_by_owner
                .entry(owner.token.clone())
                .or_default() += 1;
            return Ok(SessionAdmission::Reserved(SessionReservation {
                inner: self.inner.clone(),
                owner: owner.token.clone(),
                active: true,
            }));
        }
        if let Some((receipt, work)) =
            Self::claim_capacity_locked(&mut table.sessions, &owner.token)
        {
            return Ok(SessionAdmission::Retiring(receipt, work));
        }
        Err(HostRpcError::new(
            RpcErrorCode::ExecSessionLimitExceeded,
            "exec session capacity is exhausted and this broker has no evictable session",
        )
        .with_quota(
            if owner_full { "broker" } else { "daemon" },
            "sessions",
            Some(owned as u64),
        ))
    }

    pub fn insert_reserved(
        &self,
        session_id: String,
        session: LiveSession,
        mut reservation: SessionReservation,
    ) -> InsertOutcome {
        let warning_threshold = self.warning_threshold();
        let session_id_for_log = session_id.clone();
        let output = session.output_handle();
        let shared_session = Arc::new(Mutex::new(session));
        let guard = shared_session
            .clone()
            .try_lock_owned()
            .expect("unpublished session lock");
        let mut table = self.table();
        let sessions = &mut table.sessions;
        let crossed_warning_threshold =
            sessions.len() < warning_threshold && sessions.len() + 1 >= warning_threshold;
        sessions.insert(
            session_id.clone(),
            SessionEntry {
                session: shared_session.clone(),
                output: output.clone(),
                owner: reservation.owner.clone(),
                last_touched_at: Instant::now(),
                controls: Arc::new(tokio::sync::Semaphore::new(CONTROL_QUEUE_LIMIT as usize)),
                removed: tokio_util::sync::CancellationToken::new(),
                retirement: None,
            },
        );
        if reservation.active {
            table.release_pending(&reservation.owner);
            reservation.active = false;
        }
        tracing::info!(
            session_id = %session_id_for_log,
            open_sessions = table.sessions.len(),
            crossed_warning_threshold,
            "stored exec session"
        );
        InsertOutcome {
            crossed_warning_threshold,
            warning_threshold,
            lease: SessionLease {
                inner: self.inner.clone(),
                session_id,
                session: shared_session,
                guard,
            },
        }
    }

    #[cfg(test)]
    pub(super) async fn insert_for_test(
        &self,
        session_id: String,
        session: LiveSession,
    ) -> InsertOutcome {
        self.insert(session_id, session)
            .await
            .expect("test session insert should succeed")
    }

    /// Output capture for a stored session, without locking the session itself.
    pub async fn output(&self, session_id: &str) -> Option<SessionOutput> {
        self.table()
            .sessions
            .get(session_id)
            .map(|entry| entry.output.clone())
    }

    pub fn authorized_output(
        &self,
        session_id: &str,
        owner: &ExecOwner,
    ) -> Result<Option<SessionOutput>, HostRpcError> {
        let table = self.table();
        Ok(Self::authorized_entry(&table.sessions, session_id, owner)?
            .map(|entry| entry.output.clone()))
    }

    fn authorized_entry<'a>(
        sessions: &'a HashMap<String, SessionEntry>,
        session_id: &str,
        owner: &ExecOwner,
    ) -> Result<Option<&'a SessionEntry>, HostRpcError> {
        owner.check_active()?;
        let Some(entry) = sessions.get(session_id) else {
            return Ok(None);
        };
        if entry.owner != owner.token {
            return Err(HostRpcError::new(
                RpcErrorCode::Unauthorized,
                "source belongs to another broker resource owner",
            ));
        }
        Ok(Some(entry))
    }

    pub(crate) async fn claim_release(
        &self,
        session_id: &str,
        committed_offset: Option<u64>,
        owner: Option<&ExecOwner>,
    ) -> Result<Option<(ExecSourceRetirement, Option<RetirementWork>)>, HostRpcError> {
        let mut table = self.table();
        let sessions = &mut table.sessions;
        if let Some(owner) = owner {
            Self::authorized_entry(sessions, session_id, owner)?;
        }
        let Some(entry) = sessions.get_mut(session_id) else {
            return Ok(None);
        };
        if let Some(offset) = committed_offset {
            let state = entry.output.state();
            if !state.terminal.as_ref().is_some_and(|terminal| {
                terminal.final_offset == offset
                    && matches!(
                        terminal.outcome,
                        remote_exec_proto::wire_contract::SourceOutcome::Exited(_)
                    )
            }) {
                return Err(HostRpcError::new(
                    RpcErrorCode::BadRequest,
                    "committed release requires the exact source terminal offset",
                ));
            }
        } else {
            // Abandon relinquishes replay rights even if a capacity retirement
            // already owns the work. Its existing cancellation resource wakes
            // attachments and that same retirement owner; no second job starts.
            entry.output.cancel_capture();
        }
        if let Some(receipt) = &entry.retirement {
            return Ok(Some((receipt.clone(), None)));
        }
        let receipt = ExecSourceRetirement {
            session_id: session_id.to_string(),
            done: entry.removed.clone(),
        };
        entry.retirement = Some(receipt.clone());
        let mode = if committed_offset.is_some() {
            RetirementMode::Committed
        } else {
            entry.output.request_stop();
            RetirementMode::Abandon
        };
        Ok(Some((
            receipt.clone(),
            Some(RetirementWork {
                receipt,
                output: entry.output.clone(),
                mode,
            }),
        )))
    }

    pub async fn reserve_control(
        &self,
        session_id: &str,
    ) -> Result<tokio::sync::OwnedSemaphorePermit, SessionLockError> {
        let controls = self
            .table()
            .sessions
            .get(session_id)
            .map(|entry| entry.controls.clone())
            .ok_or(SessionLockError::UnknownSession)?;
        controls
            .try_acquire_owned()
            .map_err(|_| SessionLockError::TimedOut)
    }

    pub async fn touch(&self, session_id: &str) {
        let mut table = self.table();
        let sessions = &mut table.sessions;
        if let Some(entry) = sessions.get_mut(session_id) {
            entry.last_touched_at = Instant::now();
        }
    }

    pub async fn len(&self) -> usize {
        self.table().sessions.len()
    }

    pub async fn is_empty(&self) -> bool {
        self.table().sessions.is_empty()
    }

    #[cfg(test)]
    pub fn pending_count(&self) -> usize {
        self.table().pending_count()
    }

    #[cfg(test)]
    pub async fn eviction_candidate(&self, owner: &str) -> Option<(String, bool)> {
        let table = self.table();
        let sessions = &table.sessions;
        if let Some((id, _)) = sessions
            .iter()
            .filter(|(_, entry)| entry.owner == owner && entry.output.state().finished())
            .min_by_key(|(_, entry)| entry.last_touched_at)
        {
            return Some((id.clone(), true));
        }
        sessions
            .iter()
            .filter(|(_, entry)| entry.owner == owner)
            .min_by_key(|(_, entry)| entry.last_touched_at)
            .map(|(id, _)| (id.clone(), false))
    }

    /// Select and claim under the source table lock. Concurrent requests for
    /// this owner wait on the same accepted retirement before claiming more work.
    #[cfg(test)]
    pub(crate) async fn claim_capacity_retirement(
        &self,
        owner: &str,
    ) -> Option<(ExecSourceRetirement, Option<RetirementWork>)> {
        Self::claim_capacity_locked(&mut self.table().sessions, owner)
    }

    fn claim_capacity_locked(
        sessions: &mut HashMap<String, SessionEntry>,
        owner: &str,
    ) -> Option<(ExecSourceRetirement, Option<RetirementWork>)> {
        if let Some(receipt) = sessions
            .values()
            .filter(|entry| entry.owner == owner)
            .find_map(|entry| entry.retirement.clone())
        {
            return Some((receipt, None));
        }
        let victim = sessions
            .iter()
            .filter(|(_, entry)| entry.owner == owner && !entry.output.has_creation_interest())
            .min_by_key(|(_, entry)| (!entry.output.state().finished(), entry.last_touched_at))
            .map(|(id, _)| id.clone())?;
        let entry = sessions.get_mut(&victim).expect("selected capacity victim");
        let receipt = ExecSourceRetirement {
            session_id: victim,
            done: entry.removed.clone(),
        };
        entry.retirement = Some(receipt.clone());
        // Stop accepts the close intent while the claim is still exclusive.
        entry.output.request_stop();
        Some((
            receipt.clone(),
            Some(RetirementWork {
                receipt,
                output: entry.output.clone(),
                mode: RetirementMode::Capacity,
            }),
        ))
    }

    pub(crate) async fn complete_retirement(&self, victim: RetirementWork) {
        let mut failures = ReconnectLog::new(1);
        let mut retry_delay = Duration::from_millis(100);
        loop {
            let work = async {
                if victim.receipt.done.is_cancelled() {
                    return anyhow::Ok(());
                }
                if matches!(victim.mode, RetirementMode::Abandon) {
                    self.evict(victim.receipt.session_id()).await?;
                    return Ok(());
                }
                if matches!(victim.mode, RetirementMode::Capacity) {
                    victim.output.stop_process().await?;
                }
                let mut changes = victim.output.subscribe();
                loop {
                    if victim.receipt.done.is_cancelled() {
                        return Ok(());
                    }
                    if victim.output.state().finished() && victim.output.attachment_count() == 0 {
                        self.retire_if_finished(victim.receipt.session_id()).await?;
                        return Ok(());
                    }
                    tokio::select! {
                        _ = victim.receipt.wait() => return Ok(()),
                        _ = victim.output.cancelled() => {
                            self.evict(victim.receipt.session_id()).await?;
                            return Ok(());
                        },
                        changed = changes.changed() => if changed.is_err() {
                            anyhow::bail!("capacity victim output owner ended before retirement");
                        },
                    }
                }
            }
            .await;
            match work {
                Ok(()) => {
                    let recovery = failures.connected(0);
                    if recovery.recovered {
                        tracing::info!(
                            session_id = %victim.receipt.session_id(),
                            unavailable_ms = recovery.unavailable_for.as_millis(),
                            suppressed_attempts = recovery.suppressed_attempts,
                            "exec source retirement recovered"
                        );
                    }
                    return;
                }
                Err(error) => {
                    let reason = format!("{error:#}");
                    let report = failures.failed(0, reason.clone(), false);
                    if report.visible {
                        tracing::error!(
                            error = %reason,
                            session_id = %victim.receipt.session_id(),
                            suppressed_attempts = report.suppressed_attempts,
                            "exec source retirement failed; retrying"
                        );
                    }
                    tokio::select! {
                        _ = victim.receipt.wait() => continue,
                        _ = tokio::time::sleep(retry_delay) => {},
                    }
                    retry_delay = (retry_delay * 2).min(Duration::from_secs(5));
                }
            }
        }
    }

    #[cfg(test)]
    pub async fn terminate_session(&self, session_id: &str) -> anyhow::Result<bool> {
        if let Some(output) = self.output(session_id).await {
            output.stop_process().await?;
        }
        let mut session = self
            .lock_with_timeout(session_id, std::time::Duration::from_secs(5))
            .await
            .map_err(|error| {
                anyhow::anyhow!("failed to lock exec session for capacity eviction: {error:?}")
            })?;
        session.terminate().await?;
        Ok(session
            .output_handle()
            .wait_finished(std::time::Duration::from_secs(10))
            .await)
    }

    pub async fn lock(&self, session_id: &str) -> Option<SessionLease> {
        let session = self.table().sessions.get(session_id)?.session.clone();
        self.lock_if_current(session_id, session).await
    }

    pub async fn lock_with_timeout(
        &self,
        session_id: &str,
        timeout: std::time::Duration,
    ) -> Result<SessionLease, SessionLockError> {
        let session = self
            .table()
            .sessions
            .get(session_id)
            .map(|entry| entry.session.clone())
            .ok_or(SessionLockError::UnknownSession)?;
        self.lock_if_current_with_timeout(session_id, session, timeout)
            .await
    }

    /// Remove a finished session only after its capture and OS waiters ended.
    pub async fn retire_if_finished(
        &self,
        session_id: &str,
    ) -> anyhow::Result<Option<SessionOutput>> {
        let Some(output) = self.output(session_id).await else {
            return Ok(None);
        };
        if !output.state().finished() {
            return Ok(None);
        }
        output.request_stop();
        let _controls = self.drain_controls(session_id).await;
        output.join_capture().await;
        output.cleanup().await?;
        let mut table = self.table();
        let sessions = &mut table.sessions;
        if !sessions
            .get(session_id)
            .is_some_and(|entry| entry.output.same_capture(&output))
        {
            return Ok(None);
        }
        Ok(sessions.remove(session_id).map(|entry| {
            entry.removed.cancel();
            entry.output
        }))
    }

    pub async fn ids_for_owner(&self, owner: &str) -> Vec<String> {
        self.table()
            .sessions
            .iter()
            .filter(|(_, entry)| entry.owner == owner)
            .map(|(id, _)| id.clone())
            .collect()
    }

    /// An owner expiry abandons recovery/output rights. Its existing work owner
    /// waits for actual capture/readers/attachments before releasing the slot.
    pub async fn evict(&self, session_id: &str) -> anyhow::Result<bool> {
        if let Some(output) = self.output(session_id).await {
            output.stop_process().await?;
        }
        let _controls = self.drain_controls(session_id).await;
        let Some(mut session) = self.lock(session_id).await else {
            return Ok(true);
        };
        session.terminate().await?;
        let output = session.output_handle();
        output.cancel_capture();
        output.join_capture().await;
        output.wait_detached().await;
        output.cleanup().await?;
        session.retire().await;
        Ok(true)
    }

    async fn drain_controls(&self, session_id: &str) -> Option<tokio::sync::OwnedSemaphorePermit> {
        let controls = self.table().sessions.get(session_id)?.controls.clone();
        controls.acquire_many_owned(CONTROL_QUEUE_LIMIT).await.ok()
    }

    pub async fn remove(&self, session_id: &str) {
        let mut table = self.table();
        let sessions = &mut table.sessions;
        if let Some(entry) = sessions.remove(session_id) {
            entry.removed.cancel();
            tracing::info!(
                session_id,
                open_sessions = sessions.len(),
                "removed exec session"
            );
        }
    }

    async fn lock_if_current(
        &self,
        session_id: &str,
        session: SharedSession,
    ) -> Option<SessionLease> {
        self.lock_if_current_after_guard(session_id, session.clone(), session.lock_owned().await)
            .await
    }

    async fn lock_if_current_with_timeout(
        &self,
        session_id: &str,
        session: SharedSession,
        timeout: std::time::Duration,
    ) -> Result<SessionLease, SessionLockError> {
        let guard = tokio::time::timeout(timeout, session.clone().lock_owned())
            .await
            .map_err(|_| SessionLockError::TimedOut)?;
        self.lock_if_current_after_guard(session_id, session, guard)
            .await
            .ok_or(SessionLockError::UnknownSession)
    }

    async fn lock_if_current_after_guard(
        &self,
        session_id: &str,
        session: SharedSession,
        guard: OwnedMutexGuard<LiveSession>,
    ) -> Option<SessionLease> {
        // Recheck the store entry after acquiring the session lock: the session may have been
        // removed or replaced while we were waiting on the mutex, so the lease is valid only if
        // the store still points at this exact session instance.
        let is_current = self
            .table()
            .sessions
            .get(session_id)
            .is_some_and(|current| session_matches(current, &session));
        if is_current {
            self.touch_if_current(session_id, &session).await;
            Some(SessionLease {
                inner: self.inner.clone(),
                session_id: session_id.to_string(),
                session,
                guard,
            })
        } else {
            None
        }
    }

    async fn touch_if_current(&self, session_id: &str, session: &SharedSession) {
        let mut table = self.table();
        let sessions = &mut table.sessions;
        if let Some(entry) = sessions.get_mut(session_id) {
            if session_matches(entry, session) {
                entry.last_touched_at = Instant::now();
            }
        }
    }

    fn warning_threshold(&self) -> usize {
        self.limit.saturating_sub(WARNING_THRESHOLD_HEADROOM)
    }
}

impl Default for SessionStore {
    fn default() -> Self {
        Self::new(DEFAULT_SESSION_LIMIT)
    }
}

impl SessionLease {
    pub async fn retire(self) -> bool {
        let mut table = self.inner.lock().unwrap_or_else(|p| p.into_inner());
        let sessions = &mut table.sessions;
        let is_current = sessions
            .get(&self.session_id)
            .is_some_and(|current| session_matches(current, &self.session));
        if is_current {
            if let Some(entry) = sessions.remove(&self.session_id) {
                entry.removed.cancel();
            }
            tracing::info!(
                session_id = %self.session_id,
                open_sessions = sessions.len(),
                "retired exec session"
            );
            true
        } else {
            false
        }
    }
}

impl Deref for SessionLease {
    type Target = LiveSession;

    fn deref(&self) -> &Self::Target {
        &self.guard
    }
}

impl DerefMut for SessionLease {
    fn deref_mut(&mut self) -> &mut Self::Target {
        &mut self.guard
    }
}

#[cfg(test)]
mod tests;

use std::collections::HashMap;
use std::ops::{Deref, DerefMut};
use std::sync::Arc;
use std::time::Instant;

use tokio::sync::{Mutex, OwnedMutexGuard, RwLock};

use super::session::{LiveSession, SessionOutput};

type SharedSession = Arc<Mutex<LiveSession>>;
const DEFAULT_SESSION_LIMIT: usize = 64;
const WARNING_THRESHOLD_HEADROOM: usize = 4;

fn session_matches(entry: &SessionEntry, session: &SharedSession) -> bool {
    Arc::ptr_eq(&entry.session, session)
}

#[derive(Clone)]
struct SessionEntry {
    session: SharedSession,
    output: SessionOutput,
    last_touched_at: Instant,
}

pub struct InsertOutcome {
    pub crossed_warning_threshold: bool,
    pub warning_threshold: usize,
    pub lease: SessionLease,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct SessionLimitReached;

impl std::fmt::Display for SessionLimitReached {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.write_str("exec session limit reached")
    }
}

impl std::error::Error for SessionLimitReached {}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum SessionLockError {
    UnknownSession,
    TimedOut,
}

#[derive(Clone)]
pub struct SessionStore {
    inner: Arc<RwLock<HashMap<String, SessionEntry>>>,
    limit: usize,
}

pub struct SessionLease {
    inner: Arc<RwLock<HashMap<String, SessionEntry>>>,
    session_id: String,
    session: SharedSession,
    guard: OwnedMutexGuard<LiveSession>,
}

impl SessionStore {
    pub fn new(limit: usize) -> Self {
        assert!(limit > 0, "session store limit must be greater than zero");
        Self {
            inner: Arc::new(RwLock::new(HashMap::new())),
            limit,
        }
    }

    pub async fn insert(
        &self,
        session_id: String,
        session: LiveSession,
    ) -> Result<InsertOutcome, SessionLimitReached> {
        let warning_threshold = self.warning_threshold();
        let session_id_for_log = session_id.clone();
        let output = session.output_handle();
        let shared_session = Arc::new(Mutex::new(session));
        let mut guard = shared_session.clone().lock_owned().await;
        let mut sessions = self.inner.write().await;
        if sessions.len() >= self.limit {
            drop(sessions);
            guard.discard_capture().await;
            return Err(SessionLimitReached);
        }
        let crossed_warning_threshold =
            sessions.len() < warning_threshold && sessions.len() + 1 >= warning_threshold;
        sessions.insert(
            session_id.clone(),
            SessionEntry {
                session: shared_session.clone(),
                output: output.clone(),
                last_touched_at: Instant::now(),
            },
        );
        tracing::info!(
            session_id = %session_id_for_log,
            open_sessions = sessions.len(),
            crossed_warning_threshold,
            "stored exec session"
        );
        Ok(InsertOutcome {
            crossed_warning_threshold,
            warning_threshold,
            lease: SessionLease {
                inner: self.inner.clone(),
                session_id,
                session: shared_session,
                guard,
            },
        })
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
        self.inner
            .read()
            .await
            .get(session_id)
            .map(|entry| entry.output.clone())
    }

    pub async fn lock(&self, session_id: &str) -> Option<SessionLease> {
        let session = self.inner.read().await.get(session_id)?.session.clone();
        self.lock_if_current(session_id, session).await
    }

    pub async fn lock_with_timeout(
        &self,
        session_id: &str,
        timeout: std::time::Duration,
    ) -> Result<SessionLease, SessionLockError> {
        let session = self
            .inner
            .read()
            .await
            .get(session_id)
            .map(|entry| entry.session.clone())
            .ok_or(SessionLockError::UnknownSession)?;
        self.lock_if_current_with_timeout(session_id, session, timeout)
            .await
    }

    /// Remove a finished session and hand its capture back for cleanup.
    pub async fn retire_if_finished(&self, session_id: &str) -> Option<SessionOutput> {
        let mut sessions = self.inner.write().await;
        let finished = sessions
            .get(session_id)
            .is_some_and(|entry| entry.output.state().finished());
        if !finished {
            return None;
        }
        sessions.remove(session_id).map(|entry| entry.output)
    }

    pub async fn remove(&self, session_id: &str) {
        let mut sessions = self.inner.write().await;
        if sessions.remove(session_id).is_some() {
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
            .inner
            .read()
            .await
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
        let mut sessions = self.inner.write().await;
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
        let mut sessions = self.inner.write().await;
        let is_current = sessions
            .get(&self.session_id)
            .is_some_and(|current| session_matches(current, &self.session));
        if is_current {
            sessions.remove(&self.session_id);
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

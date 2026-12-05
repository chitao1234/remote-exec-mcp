use super::{SessionStore, StoreFile, persist_file};
use anyhow::Context;
use std::path::PathBuf;
use std::sync::{Arc, Mutex};
use std::time::Duration;
use tokio::sync::{Notify, watch};
use tokio::time::Instant;
use tokio_util::sync::CancellationToken;

#[derive(Debug, Clone, Default)]
pub(super) struct Checkpoint {
    pub generation: u64,
    due: Option<Instant>,
    closing: bool,
}

impl Checkpoint {
    pub fn changed(&mut self, delay: Option<Duration>) -> u64 {
        self.generation += 1;
        if let Some(delay) = delay {
            self.request(delay);
        }
        self.generation
    }

    pub fn request(&mut self, delay: Duration) {
        let due = Instant::now() + delay;
        self.due = Some(self.due.map_or(due, |previous| previous.min(due)));
    }

    pub fn is_closing(&self) -> bool {
        self.closing
    }

    #[cfg(test)]
    pub fn is_scheduled(&self) -> bool {
        self.due.is_some()
    }
}

#[derive(Clone, Default)]
struct Progress {
    saved: u64,
    failure: Option<(u64, Arc<anyhow::Error>)>,
    closed: bool,
}

#[derive(Debug)]
struct SaveError(Arc<anyhow::Error>);

impl std::fmt::Display for SaveError {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        write!(f, "{}", self.0)
    }
}

impl std::error::Error for SaveError {
    fn source(&self) -> Option<&(dyn std::error::Error + 'static)> {
        let error: &(dyn std::error::Error + Send + Sync + 'static) = self.0.as_ref().as_ref();
        error.source()
    }
}

struct WriterFinished(watch::Sender<Progress>);

impl Drop for WriterFinished {
    fn drop(&mut self) {
        self.0.send_modify(|progress| progress.closed = true);
    }
}

#[cfg(test)]
type BeforeWrite = Arc<Mutex<Option<Box<dyn FnOnce() + Send>>>>;

pub(super) struct Writer {
    wake: Arc<Notify>,
    progress: watch::Sender<Progress>,
    stop: CancellationToken,
    task: Mutex<Option<tokio::task::JoinHandle<()>>>,
    _state_lock: Option<Arc<remote_exec_host::state_lock::StateLock>>,
    #[cfg(test)]
    pub before_write: BeforeWrite,
}

impl Writer {
    pub fn start(
        inner: Arc<Mutex<StoreFile>>,
        path: Arc<PathBuf>,
        state_lock: Option<Arc<remote_exec_host::state_lock::StateLock>>,
    ) -> Self {
        let wake = Arc::new(Notify::new());
        let progress = watch::channel(Progress::default()).0;
        let stop = CancellationToken::new();
        // An idle task must not delay releasing the last owner's directory
        // lock. Only an accepted write upgrades this weak reference.
        let directory_lock = state_lock.as_ref().map(Arc::downgrade);
        let writer = Self {
            wake: wake.clone(),
            progress: progress.clone(),
            stop: stop.clone(),
            task: Mutex::new(None),
            _state_lock: state_lock,
            #[cfg(test)]
            before_write: Arc::default(),
        };
        #[cfg(test)]
        let before_write = writer.before_write.clone();
        let task = tokio::spawn(async move {
            let _finished = WriterFinished(progress.clone());
            let mut diagnostics = remote_exec_util::reconnect_log::ReconnectLog::new(1);
            let mut retry_at = None;
            let mut retry_delay = Duration::from_millis(250);
            loop {
                // Register before inspecting state: wake is a hint; due/generation
                // under the memory lock decide whether any work is necessary.
                let notified = wake.notified();
                tokio::pin!(notified);
                notified.as_mut().enable();
                let due = {
                    let file = inner.lock().unwrap_or_else(|p| p.into_inner());
                    let checkpoint = &file.checkpoint;
                    checkpoint.due.map(|due| {
                        if checkpoint.closing {
                            due
                        } else {
                            retry_at.map_or(due, |retry: Instant| due.max(retry))
                        }
                    })
                };
                tokio::select! {
                    biased;
                    _ = stop.cancelled() => break,
                    _ = async {
                        match due {
                            Some(due) => tokio::time::sleep_until(due).await,
                            None => std::future::pending().await,
                        }
                    } => {},
                    _ = &mut notified => continue,
                }
                let (snapshot, generation) = {
                    let mut file = inner.lock().unwrap_or_else(|p| p.into_inner());
                    file.checkpoint.due = None;
                    (file.clone(), file.checkpoint.generation)
                };
                let file_path = path.clone();
                let write_lock = match &directory_lock {
                    Some(lock) => match lock.upgrade() {
                        Some(lock) => Some(lock),
                        None => break,
                    },
                    None => None,
                };
                #[cfg(test)]
                let hook = before_write.lock().unwrap().take();
                // Accepted blocking I/O is always joined. Cancelling a waiter,
                // dropping the store or shutdown cannot allow a second writer
                // to overtake this snapshot's atomic replacement.
                let result = tokio::task::spawn_blocking(move || {
                    // Retain the directory lock even if runtime shutdown drops
                    // the async writer while this blocking operation is active.
                    let _write_lock = write_lock;
                    #[cfg(test)]
                    if let Some(hook) = hook {
                        hook();
                    }
                    persist_file(&file_path, &snapshot)
                })
                .await
                .context("exec checkpoint worker failed")
                .and_then(|result| result);
                let failed = result.is_err();
                match result {
                    Ok(()) => {
                        progress.send_modify(|progress| {
                            progress.saved = generation;
                            progress.failure = None;
                        });
                        retry_at = None;
                        retry_delay = Duration::from_millis(250);
                        let recovered = diagnostics.connected(0);
                        if recovered.recovered {
                            tracing::info!(path = %path.display(), suppressed = recovered.suppressed_attempts,
                                "exec session checkpoint recovered");
                        }
                    }
                    Err(error) => {
                        let reason = format!("{error:#}");
                        let report = diagnostics.failed(0, reason.clone(), false);
                        if report.visible {
                            tracing::warn!(path = %path.display(), cause = %reason, suppressed = report.suppressed_attempts,
                                "exec session checkpoint failed; state retained in memory");
                        }
                        progress.send_modify(|progress| {
                            progress.failure = Some((generation, Arc::new(error)));
                        });
                        retry_at = Some(Instant::now() + retry_delay);
                        retry_delay = (retry_delay * 2).min(Duration::from_secs(5));
                    }
                }
                let mut file = inner.lock().unwrap_or_else(|p| p.into_inner());
                if file.checkpoint.closing && (failed || file.checkpoint.generation == generation) {
                    break;
                }
                if failed || file.checkpoint.closing {
                    file.checkpoint.request(Duration::ZERO);
                }
            }
        });
        *writer.task.lock().unwrap() = Some(task);
        writer
    }

    pub fn wake(&self) {
        self.wake.notify_one();
    }

    pub async fn wait_for(&self, generation: u64, deadline: Instant) -> anyhow::Result<()> {
        let mut progress = self.progress.subscribe();
        tokio::time::timeout_at(deadline, async {
            loop {
                {
                    let progress = progress.borrow_and_update();
                    if progress.saved >= generation {
                        return Ok(());
                    }
                    if let Some((failed_generation, error)) = &progress.failure {
                        if *failed_generation >= generation {
                            return Err(anyhow::Error::new(SaveError(error.clone())));
                        }
                    }
                    anyhow::ensure!(!progress.closed, "exec checkpoint writer has stopped");
                }
                progress
                    .changed()
                    .await
                    .context("exec checkpoint writer ended")?;
            }
        })
        .await
        .context("waiting for exec session checkpoint timed out")?
    }

    pub async fn shutdown(&self, inner: &Mutex<StoreFile>) -> anyhow::Result<()> {
        let generation = {
            let mut file = inner.lock().unwrap_or_else(|p| p.into_inner());
            file.checkpoint.closing = true;
            file.checkpoint.request(Duration::ZERO);
            file.checkpoint.generation
        };
        let mut progress = self.progress.subscribe();
        self.wake();
        progress.wait_for(|progress| progress.closed).await?;
        let task = self.task.lock().unwrap_or_else(|p| p.into_inner()).take();
        if let Some(task) = task {
            task.await.context("exec checkpoint writer failed")?;
        }
        let progress = progress.borrow();
        if let Some((_, error)) = &progress.failure {
            return Err(anyhow::Error::new(SaveError(error.clone())));
        }
        anyhow::ensure!(
            progress.saved >= generation,
            "final exec checkpoint was not saved"
        );
        Ok(())
    }
}

impl Drop for Writer {
    fn drop(&mut self) {
        self.stop.cancel();
    }
}

// This guard exists only until the new mapping's save barrier completes. The
// daemon still owns the provisional source. A failed/cancelled wait removes the
// unpublished mapping through the same writer, after any snapshot already in I/O.
pub(super) struct Insertion<'a> {
    pub store: &'a SessionStore,
    pub id: &'a str,
    pub saved: bool,
}

impl Drop for Insertion<'_> {
    fn drop(&mut self) {
        if !self.saved {
            self.store.update_cleanup(|file| {
                file.inserting.remove(self.id);
                file.cleanup_deadlines.remove(self.id);
                let removed = file.sessions.remove(self.id).is_some();
                if removed {
                    self.store.capacity_changed.notify_waiters();
                }
                ((), removed)
            });
        }
    }
}

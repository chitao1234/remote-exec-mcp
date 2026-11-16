//! Transport-neutral session output tail.
//!
//! A tail turns one attached replay window into a stream of output, gap, and
//! exit events. The daemon maps these to wire frames; a same-process consumer
//! can read them directly.

use tokio::sync::mpsc;

use super::output_pump::{ReplaySnapshot, SessionAttachment, SessionExit, SessionOutput};

const TAIL_QUEUE: usize = 64;
const TAIL_CHUNK_BYTES: usize = 64 * 1024;

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum SessionEvent {
    /// Initial replay window state.
    ReplayInfo(ReplaySnapshot),
    /// One chunk of canonical output.
    Output { seq: u64, text: String },
    /// Bytes that are no longer retained.
    Gap { from_offset: u64, to_offset: u64 },
    /// Terminal event. No event follows it.
    Exit {
        exit: SessionExit,
        wall_time_ms: u64,
    },
}

pub struct SessionTail {
    events: mpsc::Receiver<SessionEvent>,
    _attachment: SessionAttachment,
    task: tokio::task::JoinHandle<()>,
    cancel: tokio_util::sync::CancellationToken,
}

impl SessionTail {
    pub async fn recv(&mut self) -> Option<SessionEvent> {
        tokio::select! {
            biased;
            _ = self.cancel.cancelled() => None,
            event = self.events.recv() => event,
        }
    }
}

impl Drop for SessionTail {
    fn drop(&mut self) {
        self.task.abort();
    }
}

impl SessionOutput {
    /// Tail this session's replay window from `from_offset`.
    pub fn tail(&self, attachment: SessionAttachment, from_offset: u64) -> SessionTail {
        let (sender, events) = mpsc::channel(TAIL_QUEUE);
        let output = self.clone();
        let task = tokio::spawn(async move {
            run_tail(sender, output, from_offset).await;
        });
        SessionTail {
            events,
            _attachment: attachment,
            task,
            cancel: self.cancellation(),
        }
    }
}

async fn run_tail(sender: mpsc::Sender<SessionEvent>, output: SessionOutput, from_offset: u64) {
    let snapshot = output.replay_snapshot().await;
    if sender
        .send(SessionEvent::ReplayInfo(snapshot.clone()))
        .await
        .is_err()
    {
        return;
    }

    let mut next = from_offset;
    if next < snapshot.earliest_offset {
        if !send_gap(&sender, next, snapshot.earliest_offset).await {
            return;
        }
        next = snapshot.earliest_offset;
    }
    next = next.min(snapshot.total_bytes);

    let mut changes = output.subscribe();
    let mut seq = 0u64;
    loop {
        let state = output.state();
        if next < state.earliest_offset {
            if !send_gap(&sender, next, state.earliest_offset).await {
                return;
            }
            next = state.earliest_offset;
        }
        if next < state.total_bytes {
            let bytes = match output.read(next, TAIL_CHUNK_BYTES).await {
                Ok(bytes) => bytes,
                Err(error) => {
                    tracing::debug!(%error, "session tail read failed");
                    return;
                }
            };
            let valid = match std::str::from_utf8(&bytes) {
                Ok(_) => bytes.len(),
                Err(error) => error.valid_up_to(),
            };
            if valid == 0 {
                tracing::warn!("session tail read ended inside a character");
                return;
            }
            let text = match std::str::from_utf8(&bytes[..valid]) {
                Ok(text) => text.to_string(),
                Err(_) => return,
            };
            if sender
                .send(SessionEvent::Output { seq, text })
                .await
                .is_err()
            {
                return;
            }
            seq += 1;
            next += valid as u64;
            continue;
        }
        if let Some(exit) = state.exit {
            let _ = sender
                .send(SessionEvent::Exit {
                    exit,
                    wall_time_ms: output.wall_time_ms(),
                })
                .await;
            return;
        }
        tokio::select! {
            _ = output.cancelled() => return,
            changed = changes.changed() => {
                if changed.is_err() {
                    return;
                }
            }
        }
    }
}

async fn send_gap(sender: &mpsc::Sender<SessionEvent>, from_offset: u64, to_offset: u64) -> bool {
    sender
        .send(SessionEvent::Gap {
            from_offset,
            to_offset,
        })
        .await
        .is_ok()
}

#[cfg(test)]
mod tests {
    use std::time::Duration;

    use tokio::sync::mpsc::channel;

    use crate::exec::canonical::TextSanitizer;
    use crate::exec::replay_log::ReplayLog;
    use crate::exec::session::output_pump::{SessionWriter, start_output_pump};

    use super::SessionEvent;

    #[tokio::test]
    async fn tail_replays_then_streams_until_exit() {
        let root = tempfile::tempdir().unwrap();
        let log =
            ReplayLog::open_blocking(root.path(), "daemon", "instance", "session", 1024).unwrap();
        let (sender, receiver) = channel(64);
        let output = start_output_pump(
            receiver,
            SessionWriter::Closed,
            None,
            Some(TextSanitizer::new()),
            log,
            None,
        );
        sender.send("hello".to_string()).await.unwrap();
        output.report_exit(crate::exec::session::SessionExit::Exited(0));
        drop(sender);

        let attachment = output.attach().expect("attach");
        let mut tail = output.tail(attachment, 0);
        assert!(matches!(
            tail.recv().await,
            Some(SessionEvent::ReplayInfo(_))
        ));

        let mut text = String::new();
        let exit = tokio::time::timeout(Duration::from_secs(5), async {
            loop {
                match tail.recv().await.expect("tail event") {
                    SessionEvent::Output { text: chunk, .. } => text.push_str(&chunk),
                    SessionEvent::Exit { exit, .. } => return exit,
                    SessionEvent::ReplayInfo(_) | SessionEvent::Gap { .. } => {}
                }
            }
        })
        .await
        .expect("tail should finish");
        assert_eq!(text, "hello");
        assert_eq!(exit.code(), Some(0));
    }

    #[tokio::test]
    async fn tail_reports_a_late_gap() {
        let root = tempfile::tempdir().unwrap();
        let log =
            ReplayLog::open_blocking(root.path(), "daemon", "instance", "session", 4).unwrap();
        let (sender, receiver) = channel(64);
        let output = start_output_pump(
            receiver,
            SessionWriter::Closed,
            None,
            Some(TextSanitizer::new()),
            log,
            None,
        );
        sender.send("abcdefgh".to_string()).await.unwrap();
        let attachment = output.attach().expect("attach");
        let mut tail = output.tail(attachment, 0);
        assert!(matches!(
            tail.recv().await,
            Some(SessionEvent::ReplayInfo(_))
        ));
        assert_eq!(
            tail.recv().await,
            Some(SessionEvent::Gap {
                from_offset: 0,
                to_offset: 4
            })
        );
    }
}

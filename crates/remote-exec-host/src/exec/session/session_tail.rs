//! Transport-neutral session output tail.
//!
//! A tail turns one attached replay window into a stream of output, gap, and
//! exit events. The daemon maps these to wire frames; a same-process consumer
//! can read them directly.

use remote_exec_proto::error::Error as DomainError;
use remote_exec_proto::rpc::RpcErrorCode;
use remote_exec_proto::wire_contract::{ExecReadFailure, SourceTerminal};
use tokio::sync::mpsc;

use super::output_pump::{ReplaySnapshot, SessionAttachment, SessionOutput};

const TAIL_QUEUE: usize = 64;
const TAIL_CHUNK_BYTES: usize = 64 * 1024;

#[derive(Debug, Clone, PartialEq)]
pub enum SessionEvent {
    /// Initial replay window state.
    ReplayInfo(ReplaySnapshot),
    /// One chunk of canonical output.
    Output { from_offset: u64, text: String },
    /// Bytes that are no longer retained.
    Gap { from_offset: u64, to_offset: u64 },
    /// Terminal event. No event follows it.
    Terminal(SourceTerminal),
    /// Current replay is unavailable; previously committed terminal is retained.
    ReadFailure(ExecReadFailure),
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
                    let error = output
                        .report_capture_failure(
                            RpcErrorCode::FileReadFailed,
                            format!("failed to read exec replay output: {error}"),
                        )
                        .await;
                    send_read_failure(&sender, &output, error).await;
                    return;
                }
            };
            let valid = match std::str::from_utf8(&bytes) {
                Ok(_) => bytes.len(),
                Err(error) => error.valid_up_to(),
            };
            if bytes.is_empty() && next < output.state().earliest_offset {
                // An ACK can trim while this tail waits for the replay mutex.
                continue;
            }
            if valid == 0 {
                let error = output
                    .report_capture_failure(
                        RpcErrorCode::FileReadFailed,
                        "exec replay output is truncated or contains invalid text",
                    )
                    .await;
                send_read_failure(&sender, &output, error).await;
                return;
            }
            let text = match std::str::from_utf8(&bytes[..valid]) {
                Ok(text) => text.to_string(),
                Err(_) => return,
            };
            if sender
                .send(SessionEvent::Output {
                    from_offset: next,
                    text,
                })
                .await
                .is_err()
            {
                return;
            }
            next += valid as u64;
            continue;
        }
        if let Some(terminal) = state.terminal {
            let _ = sender.send(SessionEvent::Terminal(terminal)).await;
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

async fn send_read_failure(
    sender: &mpsc::Sender<SessionEvent>,
    output: &SessionOutput,
    error: DomainError,
) {
    let _ = sender
        .send(SessionEvent::ReadFailure(ExecReadFailure {
            error: super::output_pump::domain_to_wire(error),
            known_terminal: output.state().terminal,
        }))
        .await;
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
    async fn truncated_replay_emits_a_terminal_error_and_stops_capture() {
        let root = tempfile::tempdir().unwrap();
        let log =
            ReplayLog::open_blocking(root.path(), "daemon", "instance", "session", 1024).unwrap();
        let (sender, receiver) = channel(64);
        let output = start_output_pump(receiver, SessionWriter::Closed, None, None, log, None);
        let mut changes = output.subscribe();
        sender.send("persisted".into()).await.unwrap();
        tokio::time::timeout(Duration::from_secs(2), async {
            while output.state().total_bytes == 0 {
                changes.changed().await.unwrap();
            }
        })
        .await
        .unwrap();
        // total_bytes includes a write accepted by Tokio's file buffer. Read
        // through that same handle to finish its pending OS write before
        // truncating; otherwise a late write could undo the injected fault.
        assert_eq!(output.read(0, 64).await.unwrap(), b"persisted");
        std::fs::OpenOptions::new()
            .write(true)
            .open(output.session_dir().join("output.log"))
            .unwrap()
            .set_len(0)
            .unwrap();
        let mut tail = output.tail(output.attach().unwrap(), 0);
        assert!(matches!(
            tail.recv().await,
            Some(SessionEvent::ReplayInfo(_))
        ));
        let Some(SessionEvent::ReadFailure(failure)) = tail.recv().await else {
            panic!("typed capture failure expected");
        };
        assert_eq!(failure.error.code, "file_read_failed");
        assert_eq!(failure.error.operation.as_deref(), Some("exec_capture"));
        assert!(tail.recv().await.is_none());
        tokio::time::timeout(Duration::from_secs(2), output.join_capture())
            .await
            .unwrap();
        assert!(sender.send("stopped".into()).await.is_err());
        drop(tail);
        output.cleanup().await.unwrap();
    }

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
                    SessionEvent::Terminal(terminal) => return terminal,
                    SessionEvent::ReplayInfo(_) | SessionEvent::Gap { .. } => {}
                    SessionEvent::ReadFailure(failure) => {
                        panic!("unexpected replay failure: {failure:?}")
                    }
                }
            }
        })
        .await
        .expect("tail should finish");
        assert_eq!(text, "hello");
        assert_eq!(
            exit.outcome,
            remote_exec_proto::wire_contract::SourceOutcome::Exited(
                remote_exec_proto::wire_contract::ProcessExit::Code(0)
            )
        );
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

    #[tokio::test]
    async fn reattachment_reports_only_the_range_missing_from_its_cursor() {
        let root = tempfile::tempdir().unwrap();
        let log =
            ReplayLog::open_blocking(root.path(), "daemon", "instance", "session", 4).unwrap();
        let (sender, receiver) = channel(64);
        let output = start_output_pump(receiver, SessionWriter::Closed, None, None, log, None);
        sender.send("abcdefgh".into()).await.unwrap();
        output.report_exit(crate::exec::session::SessionExit::Exited(0));
        drop(sender);
        output.join_capture().await;

        for (cursor, expected) in [(2, "efgh"), (6, "gh")] {
            let mut tail = output.tail(output.attach().unwrap(), cursor);
            let Some(SessionEvent::ReplayInfo(snapshot)) = tail.recv().await else {
                panic!("replay window metadata expected");
            };
            assert_eq!((snapshot.earliest_offset, snapshot.total_bytes), (4, 8));
            if cursor < snapshot.earliest_offset {
                assert_eq!(
                    tail.recv().await,
                    Some(SessionEvent::Gap {
                        from_offset: cursor,
                        to_offset: 4,
                    })
                );
            }
            assert_eq!(
                tail.recv().await,
                Some(SessionEvent::Output {
                    from_offset: cursor.max(4),
                    text: expected.into(),
                })
            );
            assert!(matches!(tail.recv().await, Some(SessionEvent::Terminal(_))));
            assert!(tail.recv().await.is_none());
        }
    }
}

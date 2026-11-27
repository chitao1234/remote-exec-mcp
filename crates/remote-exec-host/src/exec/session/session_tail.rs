//! Transport-neutral session output tail.
//!
//! A tail turns one attached replay window into a stream of output, gap, and
//! exit events. The daemon maps these to wire frames; a same-process consumer
//! can read them directly.

use remote_exec_proto::error::Error as DomainError;
use remote_exec_proto::rpc::RpcErrorCode;
use remote_exec_proto::wire_contract::{
    CaptureFailure, ExecReadFailure, ProcessExit, SourceOutcome, SourceTerminal,
};
use tokio::sync::mpsc;

use super::output_pump::{ReplaySnapshot, SessionAttachment, SessionOutput};

// Replay owns the backlog. Reserve this one prefetch slot before reading so a
// blocked consumer never also leaves a producer holding another payload.
const TAIL_QUEUE: usize = 1;
const TAIL_CHUNK_BYTES: usize = 256 * 1024;

#[derive(Debug, Clone, PartialEq)]
pub enum SessionEvent {
    /// Initial replay window state.
    ReplayInfo(ReplaySnapshot),
    /// One chunk of canonical output.
    Output { from_offset: u64, text: String },
    /// Bytes that are no longer retained.
    Gap { from_offset: u64, to_offset: u64 },
    /// Terminal event. No event follows it.
    Terminal(SessionTerminal),
    /// Current replay is unavailable; previously committed terminal is retained.
    ReadFailure(Box<ExecReadFailure>),
}

/// Keep normal exits inline in output queues. The structured failure is much
/// larger than an output event and is allocated only on capture failure.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct SessionTerminal {
    final_offset: u64,
    wall_time_ms: u64,
    outcome: SessionOutcome,
}

#[derive(Debug, Clone, PartialEq, Eq)]
enum SessionOutcome {
    Exited(ProcessExit),
    CaptureFailed(Box<CaptureFailure>),
}

impl From<SourceTerminal> for SessionTerminal {
    fn from(terminal: SourceTerminal) -> Self {
        let outcome = match terminal.outcome {
            SourceOutcome::Exited(exit) => SessionOutcome::Exited(exit),
            SourceOutcome::CaptureFailed(failure) => {
                SessionOutcome::CaptureFailed(Box::new(failure))
            }
        };
        Self {
            final_offset: terminal.final_offset,
            wall_time_ms: terminal.wall_time_ms,
            outcome,
        }
    }
}

impl From<SessionTerminal> for SourceTerminal {
    fn from(terminal: SessionTerminal) -> Self {
        let outcome = match terminal.outcome {
            SessionOutcome::Exited(exit) => SourceOutcome::Exited(exit),
            SessionOutcome::CaptureFailed(failure) => SourceOutcome::CaptureFailed(*failure),
        };
        Self {
            final_offset: terminal.final_offset,
            wall_time_ms: terminal.wall_time_ms,
            outcome,
        }
    }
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
            let Ok(slot) = sender.reserve().await else {
                return;
            };
            let read = match output.read(next, TAIL_CHUNK_BYTES).await {
                Ok(read) => read,
                Err(error) => {
                    drop(slot);
                    tracing::error!(%error, offset = next, "reading exec replay output failed");
                    let error = remote_exec_proto::system_error::with_io(
                        DomainError::internal(RpcErrorCode::FileReadFailed, "")
                            .with_operation("exec_replay"),
                        None,
                        &error,
                    )
                    .with_extension(
                        "phase",
                        remote_exec_proto::id_tlv::extensions::ExtensionValue::string(
                            "replay_read",
                        ),
                    );
                    send_read_failure(&sender, &output, error).await;
                    return;
                }
            };
            if next < read.from_offset {
                slot.send(SessionEvent::Gap {
                    from_offset: next,
                    to_offset: read.from_offset,
                });
                next = read.from_offset;
                continue;
            }
            if read.text.is_empty() {
                continue;
            }
            let through = read.from_offset + read.text.len() as u64;
            slot.send(SessionEvent::Output {
                from_offset: read.from_offset,
                text: read.text,
            });
            next = through;
            continue;
        }
        if let Some(terminal) = state.terminal {
            let _ = sender.send(SessionEvent::Terminal(terminal.into())).await;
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
        .send(SessionEvent::ReadFailure(Box::new(ExecReadFailure {
            error: error.into(),
            known_terminal: output.state().terminal,
        })))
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

    use super::{SessionEvent, SourceTerminal};

    #[test]
    fn output_queue_slots_remain_compact() {
        assert!(std::mem::size_of::<SessionEvent>() <= 64);
    }

    #[tokio::test]
    async fn truncated_replay_only_fails_its_attachment_while_capture_continues() {
        let root = tempfile::tempdir().unwrap();
        let log = ReplayLog::create_blocking(&root.path().join("00000000.bin"), 1024).unwrap();
        let (sender, receiver) = channel(64);
        let output =
            start_output_pump(receiver, SessionWriter::Closed, None, None, log, None, None);
        let mut changes = output.subscribe();
        sender.send(Ok("persisted".into())).await.unwrap();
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
        assert_eq!(
            output.read(0, 64).await.unwrap().text.as_bytes(),
            b"persisted"
        );
        std::fs::OpenOptions::new()
            .write(true)
            .open(output.replay_path().unwrap())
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
        assert_eq!(failure.error.operation.as_deref(), Some("exec_replay"));
        assert!(failure.known_terminal.is_none());
        assert!(tail.recv().await.is_none());
        assert!(output.state().terminal.is_none());
        let before = output.state().total_bytes;
        sender.send(Ok("still running".into())).await.unwrap();
        tokio::time::timeout(Duration::from_secs(2), async {
            while output.state().total_bytes == before {
                changes.changed().await.unwrap();
            }
        })
        .await
        .unwrap();
        assert!(output.state().terminal.is_none());
        output.report_exit(crate::exec::session::SessionExit::Exited(7));
        drop(sender);
        output.join_capture().await;
        assert_eq!(
            output.state().terminal.unwrap().outcome,
            remote_exec_proto::wire_contract::SourceOutcome::Exited(
                remote_exec_proto::wire_contract::ProcessExit::Code(7)
            )
        );
        drop(tail);
        output.cleanup().await.unwrap();
    }

    #[tokio::test]
    async fn tail_replays_then_streams_until_exit() {
        let root = tempfile::tempdir().unwrap();
        let log = ReplayLog::create_blocking(&root.path().join("00000000.bin"), 1024).unwrap();
        let (sender, receiver) = channel(64);
        let output = start_output_pump(
            receiver,
            SessionWriter::Closed,
            None,
            Some(TextSanitizer::new()),
            log,
            None,
            None,
        );
        sender.send(Ok("hello".to_string())).await.unwrap();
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
                    SessionEvent::Terminal(terminal) => return SourceTerminal::from(terminal),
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
    async fn tail_streams_small_live_output_then_drains_a_large_unicode_backlog() {
        let root = tempfile::tempdir().unwrap();
        let log =
            ReplayLog::create_blocking(&root.path().join("00000000.bin"), 8 * 1024 * 1024).unwrap();
        let (sender, receiver) = channel(super::super::output_pump::CAPTURE_QUEUE_CHUNKS);
        let output =
            start_output_pump(receiver, SessionWriter::Closed, None, None, log, None, None);
        let mut tail = output.tail(output.attach().unwrap(), 0);
        assert!(matches!(
            tail.recv().await,
            Some(SessionEvent::ReplayInfo(_))
        ));

        let mut expected = String::from("ready🙂");
        sender.send(Ok(expected.clone())).await.unwrap();
        // The producer remains open: a short live write must not wait for a
        // full replay block, another write, or EOF.
        assert_eq!(
            tokio::time::timeout(Duration::from_secs(2), tail.recv())
                .await
                .expect("short live output should be delivered"),
            Some(SessionEvent::Output {
                from_offset: 0,
                text: expected.clone(),
            })
        );
        let mut next = expected.len() as u64;

        tokio::time::timeout(Duration::from_secs(10), async {
            // More than the entire tail queue can hold, with multibyte text
            // crossing replay-read boundaries. Delay the consumer until capture
            // finishes to exercise backpressure without relying on sleeps.
            let chunk = format!("{}🙂中", "x".repeat(32 * 1024 - 1));
            for _ in 0..192 {
                sender.send(Ok(chunk.clone())).await.unwrap();
                expected.push_str(&chunk);
            }
            output.report_exit(crate::exec::session::SessionExit::Exited(0));
            drop(sender);
            output.join_capture().await;

            let mut received = String::from("ready🙂");
            loop {
                match tail.recv().await.expect("tail event before terminal") {
                    SessionEvent::Output { from_offset, text } => {
                        assert_eq!(from_offset, next);
                        next += text.len() as u64;
                        received.push_str(&text);
                    }
                    SessionEvent::Terminal(terminal) => {
                        assert_eq!(
                            SourceTerminal::from(terminal).outcome,
                            remote_exec_proto::wire_contract::SourceOutcome::Exited(
                                remote_exec_proto::wire_contract::ProcessExit::Code(0)
                            )
                        );
                        break;
                    }
                    other => panic!("unexpected tail event: {other:?}"),
                }
            }
            assert_eq!(received, expected);
            assert_eq!(next, expected.len() as u64);
            assert!(tail.recv().await.is_none());
        })
        .await
        .expect("backpressured tail should drain and terminate");
        drop(tail);
        output.cleanup().await.unwrap();
    }

    #[tokio::test]
    async fn tail_reports_a_late_gap() {
        let root = tempfile::tempdir().unwrap();
        let log = ReplayLog::create_blocking(&root.path().join("00000000.bin"), 4).unwrap();
        let (sender, receiver) = channel(64);
        let output = start_output_pump(
            receiver,
            SessionWriter::Closed,
            None,
            Some(TextSanitizer::new()),
            log,
            None,
            None,
        );
        sender.send(Ok("abcdefgh".to_string())).await.unwrap();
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
        let log = ReplayLog::create_blocking(&root.path().join("00000000.bin"), 4).unwrap();
        let (sender, receiver) = channel(64);
        let output =
            start_output_pump(receiver, SessionWriter::Closed, None, None, log, None, None);
        sender.send(Ok("abcdefgh".into())).await.unwrap();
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

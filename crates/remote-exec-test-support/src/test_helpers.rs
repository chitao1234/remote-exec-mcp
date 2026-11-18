use std::future::Future;
use std::time::Duration;

pub const DEFAULT_TEST_TARGET: &str = "builder-a";
pub const XP_TEST_TARGET: &str = "builder-xp";

/// Bound an entire test operation, including all of its I/O and retry waits.
#[track_caller]
pub fn within<T>(
    timeout: Duration,
    context: &str,
    operation: impl Future<Output = T>,
) -> impl Future<Output = T> {
    let caller = std::panic::Location::caller();
    async move {
        tokio::time::timeout(timeout, operation)
            .await
            .unwrap_or_else(|_| panic!("{context} did not finish within {timeout:?} ({caller})"))
    }
}

pub fn toml_string(value: &str) -> String {
    toml::Value::String(value.to_string()).to_string()
}

pub fn utf16le_bom_bytes(text: &str) -> Vec<u8> {
    let mut bytes = vec![0xFF, 0xFE];
    bytes.extend(text.encode_utf16().flat_map(|unit| unit.to_le_bytes()));
    bytes
}

#[cfg(windows)]
pub fn windows_drive_prefix_and_rest(path: &std::path::Path) -> (char, String) {
    let text = path.display().to_string().replace('\\', "/");
    let bytes = text.as_bytes();
    assert!(
        bytes.len() >= 2 && bytes[1] == b':' && bytes[0].is_ascii_alphabetic(),
        "expected drive-qualified Windows path, got {text}"
    );

    let drive = bytes[0] as char;
    let rest = text[2..].trim_start_matches('/').to_string();
    (drive, rest)
}

#[cfg(windows)]
pub fn msys_style_path(path: &std::path::Path) -> String {
    let (drive, rest) = windows_drive_prefix_and_rest(path);
    if rest.is_empty() {
        format!("/{}", drive.to_ascii_lowercase())
    } else {
        format!("/{}/{}", drive.to_ascii_lowercase(), rest)
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[allow(dead_code)]
pub enum ReadinessWaitOutcome {
    Ready,
    Finished,
    TimedOut,
}

#[allow(dead_code)]
/// Poll within a total timeout, including the probe's own work and retry delays.
pub async fn poll_until_ready<Probe, ProbeFuture, Finished>(
    timeout: Duration,
    interval: Duration,
    mut probe: Probe,
    finished: Finished,
) -> ReadinessWaitOutcome
where
    Probe: FnMut() -> ProbeFuture,
    ProbeFuture: Future<Output = bool>,
    Finished: Fn() -> bool,
{
    if timeout.is_zero() {
        return if finished() {
            ReadinessWaitOutcome::Finished
        } else {
            ReadinessWaitOutcome::TimedOut
        };
    }
    let deadline = tokio::time::Instant::now() + timeout;
    let polling = async {
        loop {
            if probe().await {
                return ReadinessWaitOutcome::Ready;
            }
            if finished() {
                return ReadinessWaitOutcome::Finished;
            }
            tokio::time::sleep(interval).await;
        }
    };

    match tokio::time::timeout_at(deadline, polling).await {
        Ok(outcome) => outcome,
        Err(_) if finished() => ReadinessWaitOutcome::Finished,
        Err(_) => ReadinessWaitOutcome::TimedOut,
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::cell::Cell;

    #[tokio::test]
    async fn operation_deadline_cancels_stalled_work_and_reports_its_context() {
        let (cancelled, observed) = tokio::sync::oneshot::channel::<()>();
        let task = tokio::spawn(within(
            Duration::from_millis(20),
            "stalled relay scenario",
            async move {
                let _cancelled_when_dropped = cancelled;
                std::future::pending::<()>().await;
            },
        ));
        let panic = tokio::time::timeout(Duration::from_secs(3), task)
            .await
            .expect("scenario guard must end stalled I/O")
            .expect_err("a stalled scenario must fail");
        let message = panic.into_panic();
        let message = message.downcast_ref::<String>().unwrap();
        assert!(message.contains("stalled relay scenario"), "{message}");
        assert!(observed.await.is_err(), "timed-out work must be dropped");
    }

    #[tokio::test]
    async fn readiness_deadline_cancels_a_probe_that_never_completes() {
        let outcome = tokio::time::timeout(
            Duration::from_secs(3),
            poll_until_ready(
                Duration::from_millis(20),
                Duration::from_millis(10),
                std::future::pending,
                || false,
            ),
        )
        .await
        .expect("the helper's budget must include a stalled probe");
        assert_eq!(outcome, ReadinessWaitOutcome::TimedOut);
    }

    #[tokio::test]
    async fn readiness_success_precedes_finished_and_stops_polling() {
        let probes = Cell::new(0);
        let outcome = poll_until_ready(
            Duration::from_secs(5),
            Duration::from_secs(1),
            || {
                probes.set(probes.get() + 1);
                std::future::ready(true)
            },
            || true,
        )
        .await;
        assert_eq!(outcome, ReadinessWaitOutcome::Ready);
        assert_eq!(probes.get(), 1);
    }

    #[tokio::test]
    async fn readiness_reports_completion_after_failed_or_timed_out_probe() {
        assert_eq!(
            poll_until_ready(
                Duration::from_secs(5),
                Duration::from_secs(1),
                || async { false },
                || true
            )
            .await,
            ReadinessWaitOutcome::Finished
        );
        let finished = Cell::new(false);
        let outcome = poll_until_ready(
            Duration::from_millis(20),
            Duration::from_millis(10),
            || {
                finished.set(true);
                std::future::pending()
            },
            || finished.get(),
        );
        assert_eq!(
            tokio::time::timeout(Duration::from_secs(3), outcome)
                .await
                .expect("a stalled probe cannot hide a finished owner indefinitely"),
            ReadinessWaitOutcome::Finished
        );
        assert_eq!(
            poll_until_ready(
                Duration::from_secs(0),
                Duration::from_secs(1),
                || async { true },
                || true
            )
            .await,
            ReadinessWaitOutcome::Finished
        );
    }
}

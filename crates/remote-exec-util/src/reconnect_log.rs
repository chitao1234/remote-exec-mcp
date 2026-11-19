//! Diagnostics for fixed, ordered connection candidates. Retry and health state
//! stay with the caller; repeated failures never produce periodic reminders.

use std::time::{Duration, Instant};

const CHANGE_INTERVAL: Duration = Duration::from_secs(30);

pub struct ReconnectLog {
    candidates: Vec<Candidate>,
    selected: Option<usize>,
}

#[derive(Default)]
struct Candidate {
    failure: Option<Failure>,
}

struct Failure {
    since: Instant,
    reported_at: Instant,
    reported_reason: String,
    reported_rejected: bool,
    rejection_reported: bool,
    suppressed: u64,
}

pub struct FailureReport {
    pub visible: bool,
    pub suppressed_attempts: u64,
}

pub struct ConnectedReport {
    pub recovered: bool,
    pub changed_address: bool,
    pub unavailable_for: Duration,
    pub suppressed_attempts: u64,
}

impl Candidate {
    fn failed(&mut self, now: Instant, reason: String, rejected: bool) -> bool {
        let Some(failure) = &mut self.failure else {
            self.failure = Some(Failure {
                since: now,
                reported_at: now,
                reported_reason: reason,
                reported_rejected: rejected,
                rejection_reported: rejected,
                suppressed: 0,
            });
            return true;
        };
        let changed = failure.reported_reason != reason || failure.reported_rejected != rejected;
        let escalation = rejected && !failure.rejection_reported;
        if escalation || (changed && now.duration_since(failure.reported_at) >= CHANGE_INTERVAL) {
            failure.reported_at = now;
            failure.reported_reason = reason;
            failure.reported_rejected = rejected;
            failure.rejection_reported |= rejected;
            true
        } else {
            failure.suppressed = failure.suppressed.saturating_add(1);
            false
        }
    }
}

impl ReconnectLog {
    pub fn new(candidate_count: usize) -> Self {
        Self {
            candidates: (0..candidate_count).map(|_| Candidate::default()).collect(),
            selected: None,
        }
    }

    // Callers emit at their own tracing target so existing component log
    // filters keep working. This owner only decides when a report is useful.
    pub fn failed(&mut self, index: usize, reason: String, rejected: bool) -> FailureReport {
        let candidate = &mut self.candidates[index];
        let visible = candidate.failed(Instant::now(), reason, rejected);
        FailureReport {
            visible,
            suppressed_attempts: candidate.failure.as_ref().unwrap().suppressed,
        }
    }

    /// Call only after peer validation and activation. A healthy alternative
    /// must not reset the failure history of an earlier candidate.
    pub fn connected(&mut self, index: usize) -> ConnectedReport {
        let failure = self.candidates[index].failure.take();
        let report = ConnectedReport {
            recovered: failure.is_some(),
            changed_address: self.selected != Some(index),
            unavailable_for: failure
                .as_ref()
                .map(|f| f.since.elapsed())
                .unwrap_or_default(),
            suppressed_attempts: failure.map(|f| f.suppressed).unwrap_or_default(),
        };
        self.selected = Some(index);
        report
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn candidate() -> Candidate {
        Candidate { failure: None }
    }

    #[test]
    fn unchanged_failures_stay_silent_even_after_hours() {
        let mut candidate = candidate();
        let now = Instant::now();
        assert!(candidate.failed(now, "refused".into(), false));
        for seconds in [1, 10, 30, 300, 3600, 86_400] {
            assert!(!candidate.failed(now + Duration::from_secs(seconds), "refused".into(), false));
        }
        assert_eq!(candidate.failure.as_ref().unwrap().suppressed, 6);
    }

    #[test]
    fn changed_failures_are_cooled_down_and_compared_to_the_last_report() {
        let mut candidate = candidate();
        let now = Instant::now();
        assert!(candidate.failed(now, "refused".into(), false));
        assert!(!candidate.failed(now + Duration::from_secs(1), "timeout".into(), false));
        assert!(candidate.failed(now + CHANGE_INTERVAL, "timeout".into(), false));
        assert!(!candidate.failed(
            now + CHANGE_INTERVAL + Duration::from_secs(1),
            "refused".into(),
            false
        ));
        assert!(!candidate.failed(now + CHANGE_INTERVAL * 2, "timeout".into(), false));
    }

    #[test]
    fn first_rejection_is_immediate_but_alternation_cannot_bypass_cooldown() {
        let mut candidate = candidate();
        let now = Instant::now();
        assert!(candidate.failed(now, "network".into(), false));
        assert!(candidate.failed(now, "identity".into(), true));
        for second in 1..30 {
            assert!(!candidate.failed(now + Duration::from_secs(second), "network".into(), false));
            assert!(!candidate.failed(now + Duration::from_secs(second), "identity".into(), true));
        }
        assert!(!candidate.failed(now + Duration::from_secs(3600), "identity".into(), true));
    }

    #[test]
    fn alternative_success_keeps_primary_history_and_recovery_rearms_only_itself() {
        let now = Instant::now();
        let mut log = ReconnectLog::new(2);
        assert!(log.candidates[0].failed(now, "identity".into(), true));
        for _ in 0..4 {
            log.connected(1);
            assert!(!log.candidates[0].failed(now, "identity".into(), true));
        }
        assert_eq!(log.candidates[0].failure.as_ref().unwrap().suppressed, 4);
        log.connected(0);
        assert!(log.candidates[0].failure.is_none());
        assert!(log.candidates[0].failed(now, "identity".into(), true));
    }
}

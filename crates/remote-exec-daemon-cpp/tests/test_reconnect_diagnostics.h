#pragma once

#include "core/reconnect_diagnostics.h"
#include "test_assert.h"

inline void test_reconnect_diagnostic_episodes_and_candidate_isolation() {
    ReconnectDiagnostics primary, fallback;
    TEST_ASSERT_EQ((primary.failed(0U, "connection refused", false)), (LOG_WARN));
    // Exact repeats never become periodic warnings, even after a long outage.
    TEST_ASSERT_EQ((primary.failed(300000U, "connection refused", false)), (LOG_DEBUG));
    TEST_ASSERT_EQ((primary.failed(300001U, "DNS failed", false)), (LOG_WARN));
    TEST_ASSERT_EQ((primary.failed(300002U, "TLS rejected", true)), (LOG_ERROR));
    TEST_ASSERT_EQ((primary.failed(300003U, "connection refused", false)), (LOG_DEBUG));
    // Only the first rejection in this continuous episode bypasses cooldown.
    TEST_ASSERT_EQ((primary.failed(300004U, "different rejection", true)), (LOG_DEBUG));
    TEST_ASSERT_EQ((primary.failed(330001U, "different rejection", true)), (LOG_DEBUG));
    TEST_ASSERT_EQ((primary.failed(330002U, "different rejection", true)), (LOG_ERROR));
    TEST_ASSERT_EQ((primary.failed(990000U, "different rejection", true)), (LOG_DEBUG));
    // A working fallback cannot clear the primary's diagnostic episode.
    TEST_ASSERT(!fallback.activated(990001U).recovered);
    TEST_ASSERT_EQ((primary.failed(990002U, "different rejection", true)), (LOG_DEBUG));
    TEST_ASSERT_EQ((fallback.failed(990003U, "broker rejected registration", true)), (LOG_ERROR));
    const auto fallback_recovery = fallback.activated(990005U);
    TEST_ASSERT(fallback_recovery.recovered && fallback_recovery.duration_ms == 2U);
    const auto recovery = primary.activated(990006U);
    TEST_ASSERT(recovery.recovered && recovery.duration_ms == 990006U);
    TEST_ASSERT_EQ((recovery.suppressed), (6U));
    TEST_ASSERT(!primary.activated(990007U).recovered);
    // Genuine activation starts a new episode, including its one escalation.
    TEST_ASSERT_EQ((primary.failed(990008U, "connection refused", false)), (LOG_WARN));
    TEST_ASSERT_EQ((primary.failed(990009U, "TLS rejected", true)), (LOG_ERROR));
}

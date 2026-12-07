#include <string.h>

#include "rex/rex_time_raw.h"
#include "reverse_internal.h"

int reverse_exec_state_has_terminal(const reverse_exec_state *state)
{
    return state->source_phase == EXEC_SOURCE_TERMINAL;
}

int reverse_exec_state_is_retiring(const reverse_exec_state *state)
{
    return state->retire.phase == EXEC_RETIRE_ABANDONING;
}

void reverse_exec_state_init(reverse_exec_state *state, rex_u32 stream_id)
{
    memset(state, 0, sizeof(*state));
    state->attachment.stream_id = stream_id;
    state->source_phase = EXEC_SOURCE_RUNNING;
    state->retire.phase = EXEC_RETIRE_NONE;
}

void reverse_exec_state_reset_attachment(reverse_exec_state *state, rex_u32 stream_id)
{
    state->attachment.stream_id = stream_id;
    state->attachment.opened = 0;
    state->attachment.takeover = 0;
    state->attachment.replay_sent = 0;
    state->attachment.terminal_sent = 0;
    /* Keep sent_offset on detach: source backpressure follows the last reader. */
}

void reverse_exec_state_takeover(reverse_exec_state *state, rex_u32 stream_id, rex_u64 from_offset)
{
    reverse_exec_state_reset_attachment(state, stream_id);
    state->attachment.takeover = 1;
    state->detached_since = rex_time_from_ms(0U);
    state->attachment.sent_offset = from_offset;
}

void reverse_exec_state_mark_takeover(reverse_exec_state *state)
{
    state->attachment.takeover = 1;
    state->detached_since = rex_time_from_ms(0U);
}

void reverse_exec_state_mark_detached(reverse_exec_state *state, rex_time now)
{
    if (reverse_exec_state_is_retiring(state))
        return;
    reverse_exec_state_reset_attachment(state, 0U);
    if (rex_time_is_unset(state->detached_since))
        state->detached_since = now;
}

void reverse_exec_state_mark_reattached(reverse_exec_state *state)
{
    if (!rex_time_is_unset(state->detached_since))
        state->detached_since = rex_time_from_ms(0U);
}

void reverse_exec_state_mark_stopping(reverse_exec_state *state)
{
    if (state->source_phase == EXEC_SOURCE_RUNNING)
        state->source_phase = EXEC_SOURCE_STOPPING;
}

void reverse_exec_state_begin_retire(
    reverse_exec_state *state,
    rex_time now,
    rex_u32 timeout_ms,
    int process_running
)
{
    state->retire.phase = EXEC_RETIRE_ABANDONING;
    state->detached_since = rex_time_from_ms(0U);
    state->retire.deadline = rex_time_add(now, rex_duration_ms(timeout_ms));
    if (!process_running)
        state->retire.deadline = now;
    state->drain_deadline = rex_time_from_ms(0U);
}

void reverse_exec_state_mark_exited(reverse_exec_state *state, rex_time now, int capture_open)
{
    if (reverse_exec_state_is_retiring(state))
        return;
    if (state->source_phase != EXEC_SOURCE_RUNNING && state->source_phase != EXEC_SOURCE_STOPPING)
        return;
    state->source_phase = EXEC_SOURCE_EXITED;
    state->drain_deadline = capture_open
                                ? rex_time_add(now, rex_duration_ms(REVERSE_OUTPUT_DRAIN_MS))
                                : rex_time_from_ms(0U);
}

void reverse_exec_state_capture_closed(reverse_exec_state *state)
{
    state->drain_deadline = rex_time_from_ms(0U);
}

void reverse_exec_state_mark_terminal(reverse_exec_state *state)
{
    state->attachment.terminal_sent = 0;
    state->drain_deadline = rex_time_from_ms(0U);
    state->source_phase = EXEC_SOURCE_TERMINAL;
}

#include "rex/rex_source.h"
#include "rex/rex_loop.h"

#include <assert.h>
#include <stdlib.h>
#include <string.h>

#if defined(REX_PORT_TEST)
static int source_test_fail_alloc;

void rex_source_test_fail_alloc(int stage)
{
    source_test_fail_alloc = stage;
}
#endif

struct rex_source {
    rex_mutex *mutex;
    rex_condition *space_changed;
    rex_loop *loop;
    rex_source_queue *queue;
    rex_source *ready_next;
    rex_bool queued;
    rex_bool waiting_for_text_space;
    unsigned refs;
    rex_u64 token;
    rex_u8 *data;
    rex_size capacity;
    rex_size start;
    rex_size used;
    rex_u64 submitted_offset;
    rex_source_view view;
};

/* A live source/queue owns a valid mutex. Failure here is an invalid native
   synchronization object, not temporary capacity or an output failure. */
static void lock_source(rex_mutex *mutex)
{
    if (rex_mutex_lock(mutex) != REX_OK)
        abort();
}

static void unlock_source(rex_mutex *mutex)
{
    if (rex_mutex_unlock(mutex) != REX_OK)
        abort();
}

rex_result rex_source_queue_init(rex_source_queue *queue, rex_error *err)
{
    rex_result result;

    memset(queue, 0, sizeof(*queue));
    result = rex_mutex_init(&queue->mutex, err);
    return result;
}

void rex_source_queue_free(rex_source_queue *queue)
{
    lock_source(queue->mutex);
    assert(queue->head == NULL);
    assert(queue->sources == 0U);
    unlock_source(queue->mutex);
    rex_mutex_destroy(queue->mutex);
    memset(queue, 0, sizeof(*queue));
}

/* Called with the source lock held, so state publication precedes its ready
   notification. Poll never takes a source lock while holding the queue lock. */
static void notify_source(rex_source *source)
{
    rex_source_queue *queue = source->queue;
    rex_bool wake = REX_FALSE;

    /* Teardown owns no loop work: a discarded source is never polled again,
       so publishing it would only leave an unconsumed ready node. */
    if (source->data == NULL)
        return;
    lock_source(queue->mutex);
    if (!source->queued) {
        source->ready_next = NULL;
        if (queue->tail != NULL)
            queue->tail->ready_next = source;
        else
            queue->head = source;
        queue->tail = source;
        source->queued = REX_TRUE;
        wake = REX_TRUE;
    }
    unlock_source(queue->mutex);
    if (wake)
        rex_loop_wake(source->loop);
}

int rex_source_queue_poll(rex_source_queue *queue, rex_source **out, rex_u64 *token)
{
    rex_source *source;

    lock_source(queue->mutex);
    source = queue->head;
    if (source != NULL) {
        queue->head = source->ready_next;
        if (queue->head == NULL)
            queue->tail = NULL;
        source->ready_next = NULL;
        source->queued = REX_FALSE;
        *out = source;
        *token = source->token;
    }
    unlock_source(queue->mutex);
    return source != NULL;
}

rex_result
rex_source_open(rex_source **out, rex_loop *loop, rex_u64 token, rex_size capacity, rex_error *err)
{
    rex_source *source;
    rex_result result;

    if (out == NULL || loop == NULL || capacity == 0U) {
        rex_error_set(err, REX_ERR_INVALID, "invalid execution source");
        return REX_ERR_INVALID;
    }
    *out = NULL;
#if defined(REX_PORT_TEST)
    if (source_test_fail_alloc == 1) {
        rex_error_set(err, REX_ERR_NOMEM, "execution source allocation failed");
        return REX_ERR_NOMEM;
    }
#endif
    source = (rex_source *)calloc(1U, sizeof(*source));
    if (source == NULL) {
        rex_error_set(err, REX_ERR_NOMEM, "execution source allocation failed");
        return REX_ERR_NOMEM;
    }
#if defined(REX_PORT_TEST)
    if (source_test_fail_alloc == 2) {
        free(source);
        rex_error_set(err, REX_ERR_NOMEM, "execution replay allocation failed");
        return REX_ERR_NOMEM;
    }
#endif
    source->data = (rex_u8 *)malloc(capacity);
    if (source->data == NULL) {
        free(source);
        rex_error_set(err, REX_ERR_NOMEM, "execution replay allocation failed");
        return REX_ERR_NOMEM;
    }
#if defined(REX_PORT_TEST)
    if (source_test_fail_alloc == 3) {
        result = REX_ERR_NOMEM;
    } else {
        result = rex_mutex_init(&source->mutex, err);
    }
#else
    result = rex_mutex_init(&source->mutex, err);
#endif
    if (result != REX_OK) {
        free(source->data);
        free(source);
        return result;
    }
#if defined(REX_PORT_TEST)
    if (source_test_fail_alloc == 4) {
        result = REX_ERR_NOMEM;
    } else {
        result = rex_condition_init(&source->space_changed, err);
    }
#else
    result = rex_condition_init(&source->space_changed, err);
#endif
    if (result != REX_OK) {
        rex_mutex_destroy(source->mutex);
        free(source->data);
        free(source);
        return result;
    }
    source->refs = 1U;
    source->loop = loop;
    source->queue = rex_loop_sources(loop);
    source->token = token;
    source->capacity = capacity;
    lock_source(source->queue->mutex);
    ++source->queue->sources;
    unlock_source(source->queue->mutex);
    *out = source;
    return REX_OK;
}

void rex_source_retain(rex_source *source)
{
    if (source == NULL)
        return;
    lock_source(source->mutex);
    ++source->refs;
    unlock_source(source->mutex);
}

void rex_source_release(rex_source *source)
{
    rex_source_queue *queue;
    rex_source **entry;
    rex_source *previous = NULL;
    unsigned refs;

    if (source == NULL)
        return;
    lock_source(source->mutex);
    assert(source->refs != 0U);
    refs = --source->refs;
    unlock_source(source->mutex);
    if (refs != 0U)
        return;
    /* Last references are released by source owners on the event loop after
       native workers have relinquished their reference. Remove stale ready
       work before releasing its embedded node. */
    queue = source->queue;
    lock_source(queue->mutex);
    entry = &queue->head;
    while (*entry != NULL && *entry != source) {
        previous = *entry;
        entry = &(*entry)->ready_next;
    }
    if (*entry == source) {
        *entry = source->ready_next;
        if (queue->tail == source)
            queue->tail = previous;
    }
    assert(queue->sources != 0U);
    --queue->sources;
    unlock_source(queue->mutex);
    rex_condition_destroy(source->space_changed);
    rex_mutex_destroy(source->mutex);
    free(source->data);
    free(source);
}

static rex_size write_capacity(const rex_source *source)
{
    rex_u64 unsent;

    if (source->view.capture != REX_CAPTURE_OPEN || source->data == NULL)
        return 0U;
    unsent = source->view.next_offset - source->submitted_offset;
    assert(unsent <= source->capacity);
    return source->capacity - (rex_size)unsent;
}

rex_result
rex_source_writable(rex_source *source, rex_size maximum, rex_size *capacity, rex_u32 timeout_ms)
{
    rex_size available;
    rex_result result = REX_OK;

    if (source == NULL || capacity == NULL)
        return REX_ERR_INVALID;
    lock_source(source->mutex);
    available = write_capacity(source);
    if (available == 0U && source->view.capture == REX_CAPTURE_OPEN && timeout_ms != 0U) {
        result = rex_condition_wait(source->space_changed, source->mutex, timeout_ms);
        if (result == REX_ERR_TIMEOUT)
            result = REX_OK;
        available = write_capacity(source);
    }
    *capacity = available < maximum ? available : maximum;
    if (result == REX_OK)
        result = source->view.capture != REX_CAPTURE_OPEN
                     ? REX_ERR_CLOSED
                     : (*capacity == 0U ? REX_ERR_AGAIN : REX_OK);
    unlock_source(source->mutex);
    return result;
}

/* Each delta is at most one ring, so one conditional wrap is sufficient. */
static rex_size ring_index(rex_size start, rex_size delta, rex_size capacity)
{
    return delta >= capacity - start ? delta - (capacity - start) : start + delta;
}

rex_result rex_source_write(rex_source *source, const void *data, rex_size len, rex_size *written)
{
    rex_size available;
    rex_size drop;
    rex_size index;
    rex_size first;

    if (written == NULL || source == NULL || (len != 0U && data == NULL))
        return REX_ERR_INVALID;
    *written = 0U;
    lock_source(source->mutex);
    if (source->view.capture != REX_CAPTURE_OPEN) {
        unlock_source(source->mutex);
        return REX_ERR_CLOSED;
    }
    if (len == 0U) {
        unlock_source(source->mutex);
        return REX_OK;
    }
    available = write_capacity(source);
    if (len > available)
        len = available;
    if (len == 0U) {
        unlock_source(source->mutex);
        return REX_ERR_AGAIN;
    }
    if (len > source->capacity - source->used) {
        drop = len - (source->capacity - source->used);
        source->start = ring_index(source->start, drop, source->capacity);
        source->used -= drop;
        source->view.earliest_offset += drop;
    }
    index = ring_index(source->start, source->used, source->capacity);
    first = source->capacity - index;
    if (first > len)
        first = len;
    memcpy(source->data + index, data, first);
    if (len > first)
        memcpy(source->data, (const rex_u8 *)data + first, len - first);
    source->used += len;
    source->view.next_offset += len;
    *written = len;
    notify_source(source);
    unlock_source(source->mutex);
    return REX_OK;
}

static rex_size source_utf8_sequence_length(rex_u8 lead)
{
    if (lead < 0x80U)
        return 1U;
    if (lead >= 0xC2U && lead <= 0xDFU)
        return 2U;
    if (lead >= 0xE0U && lead <= 0xEFU)
        return 3U;
    if (lead >= 0xF0U && lead <= 0xF4U)
        return 4U;
    return 1U;
}

static rex_size source_utf8_prefix(const rex_u8 *data, rex_size len, rex_size total)
{
    rex_size end = len;

    if (end == 0U)
        return 0U;
    while (end > 0U && end < total && (data[end] & 0xC0U) == 0x80U)
        --end;
    return end;
}

rex_result rex_source_write_text(
    rex_source *source,
    const void *data,
    rex_size len,
    rex_size *written,
    rex_u32 timeout_ms
)
{
    const rex_u8 *text = (const rex_u8 *)data;
    rex_result result = REX_OK;

    if (written == NULL || source == NULL || (len != 0U && data == NULL))
        return REX_ERR_INVALID;
    *written = 0U;
    if (len == 0U)
        return REX_OK;
    lock_source(source->mutex);
    for (;;) {
        rex_size available;
        rex_size accepted;

        if (source->view.capture != REX_CAPTURE_OPEN) {
            result = REX_ERR_CLOSED;
            break;
        }
        available = write_capacity(source);
        accepted = available < len ? available : len;
        accepted = source_utf8_prefix(text, accepted, len);
        if (accepted != 0U) {
            unlock_source(source->mutex);
            return rex_source_write(source, text, accepted, written);
        }
        {
            rex_size sequence = source_utf8_sequence_length(text[0]);

            if (sequence > source->capacity) {
                result = REX_ERR_INVALID;
                break;
            }
            if (timeout_ms == 0U) {
                result = REX_ERR_AGAIN;
                break;
            }
            source->waiting_for_text_space = REX_TRUE;
            result = rex_condition_wait(source->space_changed, source->mutex, timeout_ms);
            source->waiting_for_text_space = REX_FALSE;
            if (result == REX_ERR_TIMEOUT) {
                result = REX_ERR_AGAIN;
                break;
            }
            if (result != REX_OK)
                break;
        }
    }
    unlock_source(source->mutex);
    return result;
}

rex_result rex_source_submit(rex_source *source, rex_u64 offset)
{
    rex_result result = REX_OK;

    if (source == NULL)
        return REX_ERR_INVALID;
    lock_source(source->mutex);
    if (offset > source->view.next_offset)
        result = REX_ERR_INVALID;
    else if (offset > source->submitted_offset) {
        rex_bool full = write_capacity(source) == 0U;

        source->submitted_offset = offset;
        if (full || source->waiting_for_text_space)
            rex_condition_signal(source->space_changed);
    }
    unlock_source(source->mutex);
    return result;
}

rex_size rex_source_read(
    rex_source *source,
    rex_u64 offset,
    void *out,
    rex_size capacity,
    rex_source_view *view
)
{
    rex_size index;
    rex_size first;
    rex_size length = 0U;
    rex_u64 available;

    if (source == NULL || (capacity != 0U && out == NULL))
        return 0U;
    lock_source(source->mutex);
    if (view != NULL)
        *view = source->view;
    if (source->data != NULL && capacity != 0U && offset >= source->view.earliest_offset
        && offset < source->view.next_offset) {
        available = source->view.next_offset - offset;
        length = available < capacity ? (rex_size)available : capacity;
        index = ring_index(
            source->start,
            (rex_size)(offset - source->view.earliest_offset),
            source->capacity
        );
        first = source->capacity - index;
        if (first > length)
            first = length;
        memcpy(out, source->data + index, first);
        if (length > first)
            memcpy((rex_u8 *)out + first, source->data, length - first);
    }
    unlock_source(source->mutex);
    return length;
}

static void fail_source(
    rex_source *source,
    rex_result result,
    rex_source_error_stage stage,
    unsigned long native_error
)
{
    if (source->view.result == REX_OK) {
        source->view.result = result;
        source->view.error_stage = stage;
        source->view.native_error = native_error;
    }
}

void rex_source_finish(
    rex_source *source,
    rex_result result,
    rex_source_error_stage stage,
    unsigned long native_error
)
{
    lock_source(source->mutex);
    if (source->view.capture == REX_CAPTURE_OPEN) {
        source->view.capture = result == REX_OK ? REX_CAPTURE_EOF : REX_CAPTURE_FAILED;
        if (result != REX_OK)
            fail_source(source, result, stage, native_error);
        rex_condition_signal(source->space_changed);
        notify_source(source);
    }
    unlock_source(source->mutex);
}

void rex_source_exited(
    rex_source *source,
    int code,
    int signal_number,
    rex_result wait_result,
    unsigned long native_error
)
{
    lock_source(source->mutex);
    if (source->view.process == REX_PROCESS_RUNNING) {
        if (wait_result == REX_OK) {
            source->view.process = REX_PROCESS_EXITED;
            source->view.exit_code = code;
            source->view.exit_signal = signal_number;
        } else {
            source->view.process = REX_PROCESS_WAIT_FAILED;
            fail_source(source, wait_result, REX_SOURCE_ERROR_WAIT, native_error);
            if (source->view.capture == REX_CAPTURE_OPEN)
                source->view.capture = REX_CAPTURE_FAILED;
            rex_condition_signal(source->space_changed);
        }
        notify_source(source);
    }
    unlock_source(source->mutex);
}

void rex_source_started(rex_source *source)
{
    lock_source(source->mutex);
    if (source->view.start == REX_START_PENDING) {
        source->view.start = REX_START_OK;
        notify_source(source);
    }
    unlock_source(source->mutex);
}

void rex_source_start_failed(rex_source *source, rex_result result, unsigned long native_error)
{
    lock_source(source->mutex);
    if (source->view.start == REX_START_PENDING) {
        source->view.start = REX_START_FAILED;
        source->view.start_result = result;
        source->view.start_native = native_error;
        notify_source(source);
    }
    unlock_source(source->mutex);
}

void rex_source_cancel(rex_source *source)
{
    lock_source(source->mutex);
    if (source->view.capture == REX_CAPTURE_OPEN) {
        source->view.capture = REX_CAPTURE_CANCELLED;
        rex_condition_signal(source->space_changed);
        notify_source(source);
    }
    unlock_source(source->mutex);
}

void rex_source_discard(rex_source *source)
{
    lock_source(source->mutex);
    if (source->data == NULL) {
        unlock_source(source->mutex);
        return;
    }
    if (source->view.capture == REX_CAPTURE_OPEN)
        source->view.capture = REX_CAPTURE_CANCELLED;
    free(source->data);
    source->data = NULL;
    source->used = 0U;
    source->view.earliest_offset = source->view.next_offset;
    rex_condition_signal(source->space_changed);
    notify_source(source);
    unlock_source(source->mutex);
}

#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <limits.h>

#include "rex/rex_block.h"
#include "rex/rex_build_version.h"
#include "rex/rex_config.h"
#include "rex/rex_config_test.h"
#include "rex/rex_core.h"
#include "rex/rex_fs.h"
#include "rex/rex_fs_test.h"
#include "rex/rex_log.h"
#include "rex/rex_platform.h"
#include "rex/rex_runtime.h"
#include "rex/rex_time_raw.h"
#include "rex/rex_time_test.h"
#include "rex/rex_spawn.h"
#include "rex/rex_text.h"
#include "rex/rex_wire.h"
#include "support/test_case.h"

#if defined(REX_PLATFORM_OS2)
#define INCL_DOSERRORS
#include <os2.h>
#endif

#if defined(REX_PLATFORM_POSIX)
#include <unistd.h>
#endif

#define TEST_UUID_A "00000000-0000-4000-8000-0000000000a1"
#define TEST_UUID_B "00000000-0000-4000-8000-0000000000a2"
#define TEST_UUID_UPPER "00000000-0000-4000-8000-0000000000AA"
#define TEST_UUID_UPPER_LOWER "00000000-0000-4000-8000-0000000000aa"
#if defined(REX_PLATFORM_OS2)
#define FS_TEST_SEPARATOR "\\"
#else
#define FS_TEST_SEPARATOR "/"
#endif

#define CHECK(cond) \
    do { \
        if (!(cond)) { \
            test_case_fail(__FILE__, __LINE__, #cond); \
        } \
    } while (0)

static void test_block_pool(void)
{
    rex_block_pool pool;
    rex_block *blocks[4];
    unsigned index;

    CHECK(rex_block_data(NULL) == NULL);
    rex_block_pool_free(NULL);
    CHECK(rex_block_pool_init(&pool, 100U, 4U, NULL) == REX_OK);
    for (index = 0U; index < 4U; ++index) {
        blocks[index] = rex_block_acquire(&pool);
        CHECK(blocks[index] != NULL);
        CHECK(blocks[index] != NULL && ((rex_size)(void *)blocks[index] % 8U) == 0U);
        CHECK(blocks[index] != NULL && blocks[index]->cap == 100U);
        CHECK(blocks[index] != NULL && blocks[index]->len == 0U);
        CHECK(blocks[index] != NULL && rex_block_data(blocks[index]) == blocks[index]->data);
    }
    CHECK(rex_block_acquire(&pool) == NULL);
    for (index = 0U; index < 4U; ++index)
        rex_block_release(&pool, blocks[index]);
    rex_block_pool_free(&pool);
}

static void test_fault_allocation(void)
{
    rex_buf buf;
    rex_block_pool pool;
    rex_loop *loop = NULL;
    rex_source *source = NULL;
    rex_error err;
    int stage;

    rex_error_clear(&err);
    rex_buf_init(&buf);
    rex_buf_test_fail_alloc(1);
    CHECK(rex_buf_append(&buf, "x", 1U, &err) == REX_ERR_NOMEM);
    CHECK(buf.base == NULL && buf.len == 0U);
    rex_buf_test_fail_alloc(0);
    CHECK(rex_buf_append(&buf, "x", 1U, &err) == REX_OK);
    CHECK(buf.len == 1U);
    rex_buf_free(&buf);

    rex_block_pool_test_fail_alloc(1);
    CHECK(rex_block_pool_init(&pool, 64U, 2U, &err) == REX_ERR_NOMEM);
    CHECK(pool.memory == NULL && pool.mutex == NULL);
    rex_block_pool_test_fail_alloc(0);
    CHECK(rex_block_pool_init(&pool, 64U, 2U, &err) == REX_OK);
    rex_block_pool_free(&pool);

    CHECK(rex_loop_open(&loop, &err) == REX_OK);
    for (stage = 1; stage <= 4; ++stage) {
        source = (rex_source *)1;
        rex_source_test_fail_alloc(stage);
        CHECK(rex_source_open(&source, loop, 1U, 4U, &err) == REX_ERR_NOMEM);
        CHECK(source == NULL);
    }
    rex_source_test_fail_alloc(0);
    CHECK(rex_source_open(&source, loop, 1U, 4U, &err) == REX_OK);
    CHECK(source != NULL);
    rex_source_release(source);
    rex_loop_close(loop);
}

static void test_arena(void)
{
    rex_arena arena;
    void *first;
    void *second;

    rex_arena_init(&arena);
    first = rex_arena_alloc(&arena, 1U, 1U, NULL);
    second = rex_arena_alloc(&arena, 32U, 8U, NULL);
    CHECK(first != NULL);
    CHECK(second != NULL);
    CHECK(second != NULL && ((rex_size)(void *)second % 8U) == 0U);
    rex_arena_reset(&arena);
}

static void test_buf_reuse(void)
{
    rex_buf buf;
    rex_u8 data[1024];
    unsigned index;

    memset(data, 0x5A, sizeof(data));
    rex_buf_init(&buf);
    for (index = 0U; index < 1000U; ++index) {
        CHECK(rex_buf_append(&buf, data, sizeof(data), NULL) == REX_OK);
        rex_buf_consume(&buf, sizeof(data));
    }
    CHECK(buf.len == 0U);
    CHECK(buf.cap <= 2048U);
    rex_buf_free(&buf);
}

static void test_buf_consume(void)
{
    rex_buf buf;

    rex_buf_init(&buf);
    CHECK(rex_buf_reserve(&buf, 8U, NULL) == REX_OK);
    CHECK(rex_buf_append(&buf, "abcdef", 6U, NULL) == REX_OK);
    rex_buf_consume(&buf, 2U);
    CHECK(buf.len == 4U);
    CHECK(memcmp(buf.data, "cdef", 4U) == 0);
    CHECK(rex_buf_append(&buf, "gh", 2U, NULL) == REX_OK);
    CHECK(buf.len == 6U);
    CHECK(memcmp(buf.data, "cdefgh", 6U) == 0);
    rex_buf_consume(&buf, 6U);
    CHECK(buf.len == 0U);
    CHECK(rex_buf_append(&buf, "xy", 2U, NULL) == REX_OK);
    CHECK(buf.len == 2U);
    CHECK(memcmp(buf.data, "xy", 2U) == 0);
    rex_buf_free(&buf);
}

static void test_buf_edges(void)
{
    rex_buf buf;
    char one[1];
    char truncated[4];

    rex_buf_init(&buf);
    CHECK(rex_buf_reserve(NULL, 0U, NULL) == REX_ERR_INVALID);
    CHECK(rex_buf_reserve(&buf, 0U, NULL) == REX_OK);
    CHECK(rex_buf_append(&buf, NULL, 0U, NULL) == REX_OK);
    CHECK(rex_buf_append(NULL, NULL, 0U, NULL) == REX_ERR_INVALID);
    CHECK(rex_buf_append(&buf, NULL, 1U, NULL) == REX_ERR_INVALID);
    CHECK(rex_buf_append(&buf, "a", 1U, NULL) == REX_OK);
    CHECK(rex_buf_append(&buf, "x", REX_SIZE_MAX, NULL) == REX_ERR_NOMEM);
    CHECK(buf.len == 1U && buf.data[0] == 'a');
    CHECK(rex_buf_append_u8(&buf, 0x5AU, NULL) == REX_OK);
    rex_buf_consume(&buf, REX_SIZE_MAX);
    CHECK(buf.len == 0U && buf.data == buf.base);
    rex_buf_clear(&buf);
    rex_buf_clear(NULL);
    rex_buf_consume(NULL, 1U);
    rex_buf_free(NULL);

    one[0] = 'x';
    CHECK(rex_strlcpy(one, "abc", 0U) == 3U);
    CHECK(one[0] == 'x');
    CHECK(rex_strlcpy(truncated, "abcdef", sizeof(truncated)) == 6U);
    CHECK(strcmp(truncated, "abc") == 0);
    CHECK(rex_strlcpy(truncated, NULL, sizeof(truncated)) == 0U);
    CHECK(truncated[0] == '\0');
    rex_buf_free(&buf);
}

static void test_text_builder(void)
{
    rex_text text;
    char exact[7];
    char too_small[5];
    char numbers[128];
    char expected[128];
    const char *long_min_text;
    rex_text expected_text;
    const char embedded_nul[] = {'x', '\0', 'y'};

    rex_text_init(&text, exact, sizeof(exact));
    CHECK(!text.failed && text.length == 0U && strcmp(exact, "") == 0);
    CHECK(rex_text_append(&text, "abc"));
    CHECK(rex_text_append_char(&text, '/'));
    CHECK(rex_text_append_n(&text, "de!", 2U));
    CHECK(text.length == sizeof(exact) - 1U && strcmp(exact, "abc/de") == 0);
    CHECK(!rex_text_append_char(&text, 'x'));
    CHECK(text.failed && strcmp(exact, "abc/de") == 0);
    CHECK(!rex_text_append(&text, "ignored"));

    rex_text_init(&text, too_small, sizeof(too_small));
    CHECK(rex_text_append(&text, "abc"));
    CHECK(!rex_text_append(&text, "de"));
    CHECK(text.failed && strcmp(too_small, "abc") == 0);

    rex_text_init(&text, exact, sizeof(exact));
    CHECK(!rex_text_append_n(&text, NULL, 1U));
    CHECK(text.failed && exact[0] == '\0');
    CHECK(!rex_text_append(&text, NULL));
    rex_text_init(&text, exact, sizeof(exact));
    CHECK(rex_text_append(&text, "a"));
    CHECK(!rex_text_append_n(&text, embedded_nul, sizeof(embedded_nul)));
    CHECK(text.failed && strcmp(exact, "a") == 0);

    rex_text_init(&text, numbers, sizeof(numbers));
    CHECK(rex_text_append_ulong(&text, 0UL));
    CHECK(rex_text_append_char(&text, ','));
    CHECK(rex_text_append_ulong_padded(&text, 42UL, 5U));
    CHECK(rex_text_append_char(&text, ','));
    CHECK(rex_text_append_long(&text, LONG_MIN));
    CHECK(rex_text_append_char(&text, ','));
    CHECK(rex_text_append_hex_ulong(&text, 0xA5UL, 4U, REX_TRUE));
    CHECK(rex_text_append_char(&text, ','));
    CHECK(rex_text_append_hex_ulong(&text, 0xA5UL, 4U, REX_FALSE));
    long_min_text = sizeof(long) == 4U ? "-2147483648" : "-9223372036854775808";
    rex_text_init(&expected_text, expected, sizeof(expected));
    CHECK(rex_text_append(&expected_text, "0,00042,"));
    CHECK(rex_text_append(&expected_text, long_min_text));
    CHECK(rex_text_append(&expected_text, ",00A5,00a5"));
    CHECK(strcmp(numbers, expected) == 0);
}

static void test_endian_helpers(void)
{
    rex_u8 bytes[8];

    memset(bytes, 0, sizeof(bytes));
    rex_write_be16(bytes, 0x1234U);
    CHECK(bytes[0] == 0x12U && bytes[1] == 0x34U);
    CHECK(rex_read_be16(bytes) == 0x1234U);
    rex_write_be32(bytes, 0x89ABCDEFU);
    CHECK(bytes[0] == 0x89U && bytes[1] == 0xABU && bytes[2] == 0xCDU && bytes[3] == 0xEFU);
    CHECK(rex_read_be32(bytes) == 0x89ABCDEFU);
    rex_write_be64(bytes, REX_U64_C(0x0123456789ABCDEF));
    CHECK(bytes[0] == 0x01U && bytes[1] == 0x23U && bytes[2] == 0x45U && bytes[3] == 0x67U);
    CHECK(bytes[4] == 0x89U && bytes[5] == 0xABU && bytes[6] == 0xCDU && bytes[7] == 0xEFU);
    CHECK(rex_read_be64(bytes) == REX_U64_C(0x0123456789ABCDEF));
}

static void test_result_names_and_error_edges(void)
{
    static const char *const names[] = {
        "ok",
        "invalid",
        "no-memory",
        "io",
        "timeout",
        "closed",
        "again",
        "unsupported",
        "internal",
        "interrupted"
    };
    unsigned index;
    rex_error error;

    for (index = 0U; index < REX_ARRAY_SIZE(names); ++index)
        CHECK(strcmp(rex_result_name((rex_result)index), names[index]) == 0);
    CHECK(strcmp(rex_result_name((rex_result)-1), "unknown") == 0);
    CHECK(strcmp(rex_result_name((rex_result)99), "unknown") == 0);
    rex_error_clear(&error);
    CHECK(error.code == REX_OK && error.message[0] == '\0');
    rex_error_clear(NULL);
    rex_error_set(&error, REX_ERR_TIMEOUT, NULL);
    CHECK(error.code == REX_ERR_TIMEOUT);
    CHECK(strcmp(error.message, "timeout") == 0);
    rex_error_set(NULL, REX_ERR_IO, "ignored");
    rex_error_set(&error, REX_ERR_INVALID, "");
    CHECK(error.code == REX_ERR_INVALID && error.message[0] == '\0');
}

static void test_log_level_and_fields(void)
{
    static const char *const names[] = {"off", "error", "warn", "info", "debug", "trace"};
    rex_log_line line;
    rex_log_level level;
    unsigned index;
    char oversized[sizeof(line.data) + 1U];

    for (index = 0U; index < REX_ARRAY_SIZE(names); ++index) {
        level = (rex_log_level)99;
        CHECK(rex_log_level_parse(names[index], &level));
        CHECK(level == (rex_log_level)index);
        CHECK(strcmp(rex_log_level_name(level), names[index]) == 0);
    }
    CHECK(!rex_log_level_parse(NULL, &level));
    CHECK(!rex_log_level_parse("INFO", &level));
    CHECK(!rex_log_level_parse("unknown", &level));
    CHECK(!rex_log_level_parse("info", NULL));
    CHECK(strcmp(rex_log_level_name((rex_log_level)99), "unknown") == 0);
    level = rex_log_get_level();
    rex_log_set_level(REX_LOG_DEBUG);
    CHECK(rex_log_get_level() == REX_LOG_DEBUG);
    rex_log_set_level(level);

    rex_log_begin(&line, REX_LOG_INFO, "core", "sample");
    rex_log_str(&line, "text", "value");
    rex_log_uint(&line, "unsigned", 42UL);
    rex_log_int(&line, "signed", -7L);
    rex_log_result(&line, REX_ERR_AGAIN);
    rex_log_errno(&line, 5);
    rex_log_apiret(&line, 123UL);
    CHECK(!line.failed);
    CHECK(
        strcmp(line.data, " text=`value` unsigned=42 signed=-7 result=`again` errno=5 apiret=123")
        == 0
    );
    memset(oversized, 'x', sizeof(oversized) - 1U);
    oversized[sizeof(oversized) - 1U] = '\0';
    rex_log_str(&line, "overflow", oversized);
    CHECK(line.failed);
    rex_log_str(&line, "ignored", "after-overflow");
    CHECK(strstr(line.data, "after-overflow") == NULL);
    rex_log_begin(NULL, REX_LOG_INFO, "core", "ignored");
    rex_log_str(NULL, "key", "value");
    rex_log_uint(NULL, "key", 1UL);
    rex_log_int(NULL, "key", 1L);
    rex_log_result(NULL, REX_OK);
    rex_log_errno(NULL, 0);
    rex_log_apiret(NULL, 0UL);
}

static void test_fake_backend_contract(void)
{
    rex_loop *loop = NULL;
    rex_spawner *spawner = NULL;
    rex_source *source = NULL;
    rex_block_pool pool;
    rex_spawn_req request;
    rex_proc *proc = (rex_proc *)1;
    rex_error error;
    char path[32];

    rex_error_clear(&error);
    CHECK(strcmp(rex_platform_name(), "fake") == 0);
    memset(path, 'x', sizeof(path));
    CHECK(rex_platform_self_path(path, sizeof(path), &error) == REX_ERR_UNSUPPORTED);
    CHECK(path[0] == 'x');
    CHECK(rex_spawn_helper(0, NULL) == 1);
    rex_proc_finish_output(NULL);
    rex_proc_release_retired(NULL);
    rex_proc_release(NULL);
    rex_proc_interrupt(NULL);
    rex_proc_kill(NULL);

    CHECK(rex_loop_open(&loop, &error) == REX_OK);
    CHECK(rex_spawner_open(&spawner, &error) == REX_OK);
    CHECK(rex_block_pool_init(&pool, 16U, 2U, &error) == REX_OK);
    CHECK(rex_source_open(&source, loop, 1U, 16U, &error) == REX_OK);
    if (loop != NULL && spawner != NULL && pool.memory != NULL && source != NULL) {
        memset(&request, 0, sizeof(request));
        request.source = source;
        CHECK(rex_spawn(spawner, &pool, &request, 1U, &proc, &error) == REX_ERR_UNSUPPORTED);
        CHECK(proc == NULL);
        CHECK(strcmp(error.message, "fake runtime cannot spawn") == 0);
    }
    rex_source_release(source);
    rex_block_pool_free(&pool);
    rex_spawner_close(spawner);
    rex_loop_close(loop);

    rex_time_test_set(rex_time_from_ms(100U));
    CHECK(rex_time_ms(rex_time_now()) == 100U);
    rex_time_test_advance(rex_duration_ms(7U));
    CHECK(rex_time_ms(rex_time_now()) == 107U);
}

static void test_build_version(void)
{
    CHECK(REX_BUILD_VERSION[0] != '\0');
    CHECK(strstr(REX_BUILD_VERSION, "+c89.") != NULL);
}

static void test_time(void)
{
    rex_u32 last = 0U;
    rex_u64 epoch = 0U;
    rex_time start;
    rex_time now;
    rex_time deadline;

    start = rex_time_from_ms(1000U);
    now = rex_time_from_ms(1600U);
    CHECK(rex_time_ms(start) == 1000U);
    CHECK(rex_duration_value(rex_time_since(start, now)) == 600U);
    CHECK(rex_duration_value(rex_time_since(now, start)) == 0U);
    deadline = rex_time_add(start, rex_duration_ms(500U));
    CHECK(rex_time_reached(now, deadline));
    CHECK(!rex_time_before(now, deadline));
    CHECK(rex_duration_value(rex_time_remaining(now, deadline)) == 0U);
    deadline = rex_time_add(now, rex_duration_ms(500U));
    CHECK(rex_time_before(now, deadline));
    CHECK(!rex_time_reached(now, deadline));
    CHECK(rex_duration_value(rex_time_remaining(now, deadline)) == 500U);
    CHECK(rex_time_is_unset(rex_time_from_ms(0U)));
    CHECK(!rex_time_is_unset(start));
    CHECK(rex_duration_timeout_ms(rex_duration_ms(1234U)) == 1234U);
    CHECK(
        rex_duration_timeout_ms(rex_duration_ms(REX_U64_C(0x100000000)))
        == (rex_u32)REX_U64_C(0xFFFFFFFF)
    );

    /* 32-bit counter extension: growth, wrap, then a backward glitch. */
    CHECK(rex_time_ms(rex_time_extend_u32(0xFFFFFF00U, &last, &epoch)) == 0xFFFFFF00U);
    CHECK(rex_time_ms(rex_time_extend_u32(0x00000010U, &last, &epoch)) == 0x100000010U);
    CHECK(rex_time_ms(rex_time_extend_u32(0x00000100U, &last, &epoch)) == 0x100000100U);
    CHECK(rex_time_ms(rex_time_extend_u32(0x000000FFU, &last, &epoch)) == 0x100000100U);

    /* A decrease of exactly 0x80000000 is clamped, not wrapped. */
    last = 0x90000000U;
    epoch = 0U;
    CHECK(rex_time_ms(rex_time_extend_u32(0x10000000U, &last, &epoch)) == 0x90000000U);
    CHECK(last == 0x90000000U);
    last = 0x90000000U;
    epoch = 0U;
    CHECK(
        rex_time_ms(rex_time_extend_u32(0x0FFFFFFFU, &last, &epoch))
        == REX_U64_C(0x100000000) + 0x0FFFFFFFU
    );
    CHECK(
        rex_time_ms(rex_time_sub(rex_time_from_ms(1U), rex_duration_ms(2U)))
        == REX_U64_C(0xFFFFFFFFFFFFFFFF)
    );
    start = rex_time_from_ms(REX_U64_C(0xFFFFFFFFFFFFFFFF) - 2U);
    deadline = rex_time_add(start, rex_duration_ms(4U));
    CHECK(rex_time_ms(deadline) == 1U);
    CHECK(rex_time_before(start, deadline));
    CHECK(!rex_time_reached(start, deadline));
    CHECK(rex_time_reached(rex_time_from_ms(2U), deadline));
}

static void test_stop_reason_names(void)
{
    CHECK(strcmp(rex_stop_reason_name(REX_STOP_NONE), "none") == 0);
    CHECK(strcmp(rex_stop_reason_name(REX_STOP_SIGNAL), "signal") == 0);
    CHECK(strcmp(rex_stop_reason_name(REX_STOP_SHUTDOWN), "shutdown") == 0);
    CHECK(strcmp(rex_stop_reason_name(REX_STOP_COMPLETED), "completed") == 0);
    CHECK(strcmp(rex_stop_reason_name(REX_STOP_ERROR), "error") == 0);
    CHECK(strcmp(rex_stop_reason_name((rex_stop_reason)99), "invalid") == 0);
}

static void test_stop_state(void)
{
    rex_loop *loop = NULL;
    rex_error err;

    rex_error_clear(&err);
    rex_stop_reset();
    CHECK(rex_stop_install(&err) == REX_OK);
    CHECK(rex_stop_requested() == 0);
    rex_stop_request();
    CHECK(rex_stop_requested() == 1);
    CHECK(rex_stop_install(&err) == REX_OK);
    CHECK(rex_stop_requested() == 1);
    /* Opening a loop must not reset process-global stop state. */
    CHECK(rex_loop_open(&loop, &err) == REX_OK);
    CHECK(rex_stop_requested() == 1);
    rex_loop_close(loop);
    rex_stop_reset();
    CHECK(rex_stop_requested() == 0);
    CHECK(strcmp(rex_result_name(REX_ERR_INTERRUPTED), "interrupted") == 0);
}

static void test_source_error_paths(void)
{
    rex_loop *loop = NULL;
    rex_source *source = NULL;
    rex_source *closed = NULL;
    rex_source_view view;
    rex_error err;
    rex_size written = 1U;
    rex_size capacity = 1U;
    rex_u8 output[4];
    static const rex_u8 euro[] = {0xE2U, 0x82U, 0xACU};

    rex_error_clear(&err);
    rex_source_release(NULL);
    rex_source_retain(NULL);
    CHECK(rex_loop_open(&loop, &err) == REX_OK);
    CHECK(rex_source_open(NULL, loop, 1U, 4U, &err) == REX_ERR_INVALID);
    CHECK(rex_source_open(&source, NULL, 1U, 4U, &err) == REX_ERR_INVALID);
    CHECK(rex_source_open(&source, loop, 1U, 0U, &err) == REX_ERR_INVALID);

    CHECK(rex_source_open(&source, loop, 1U, 2U, &err) == REX_OK);
    CHECK(rex_source_write_text(NULL, "x", 1U, &written, 0U) == REX_ERR_INVALID);
    CHECK(rex_source_write_text(source, NULL, 1U, &written, 0U) == REX_ERR_INVALID);
    CHECK(rex_source_write_text(source, "x", 1U, NULL, 0U) == REX_ERR_INVALID);
    CHECK(rex_source_write_text(source, euro, sizeof(euro), &written, 0U) == REX_ERR_INVALID);
    CHECK(rex_source_write(source, "ab", 2U, &written) == REX_OK);
    CHECK(written == 2U);
    CHECK(rex_source_write_text(source, "x", 1U, &written, 0U) == REX_ERR_AGAIN);
    CHECK(rex_source_write_text(source, "x", 1U, &written, 10U) == REX_ERR_AGAIN);
    CHECK(rex_source_writable(source, 4U, &capacity, 0U) == REX_ERR_AGAIN);
    CHECK(capacity == 0U);
    CHECK(rex_source_writable(NULL, 4U, &capacity, 0U) == REX_ERR_INVALID);
    CHECK(rex_source_writable(source, 4U, NULL, 0U) == REX_ERR_INVALID);
    CHECK(rex_source_submit(NULL, 0U) == REX_ERR_INVALID);
    CHECK(rex_source_submit(source, 3U) == REX_ERR_INVALID);
    CHECK(rex_source_read(NULL, 0U, NULL, 0U, &view) == 0U);
    CHECK(rex_source_read(source, 0U, NULL, 1U, &view) == 0U);
    CHECK(rex_source_read(source, 3U, output, sizeof(euro), &view) == 0U);
    CHECK(view.next_offset == 2U);
    rex_source_retain(NULL);

    CHECK(rex_source_open(&closed, loop, 2U, 4U, &err) == REX_OK);
    rex_source_finish(closed, REX_OK, REX_SOURCE_ERROR_NONE, 0U);
    CHECK(rex_source_write_text(closed, "x", 1U, &written, 0U) == REX_ERR_CLOSED);
    CHECK(rex_source_writable(closed, 4U, &capacity, 0U) == REX_ERR_CLOSED);
    rex_source_release(source);
    rex_source_release(closed);
    rex_loop_close(loop);
}

static void test_source_write_edges_and_cancel(void)
{
    static const rex_u8 two_byte[] = {0xC2U, 0xA2U};
    static const rex_u8 four_byte[] = {0xF0U, 0x9FU, 0x98U, 0x80U};
    rex_loop *loop = NULL;
    rex_source *source = NULL;
    rex_source *small = NULL;
    rex_source *cancelled = NULL;
    rex_source_view view;
    rex_error err;
    rex_size written = 1U;
    rex_size available = 1U;
    rex_u8 output[4];

    rex_error_clear(&err);
    CHECK(rex_loop_open(&loop, &err) == REX_OK);
    if (loop == NULL)
        return;
    CHECK(rex_source_open(&source, loop, 1U, sizeof(output), &err) == REX_OK);
    if (source == NULL) {
        rex_loop_close(loop);
        return;
    }

    CHECK(rex_source_write(NULL, "x", 1U, &written) == REX_ERR_INVALID);
    CHECK(rex_source_write(source, NULL, 0U, &written) == REX_OK);
    CHECK(written == 0U);
    CHECK(rex_source_write(source, NULL, 1U, &written) == REX_ERR_INVALID);
    CHECK(rex_source_write(source, "x", 0U, &written) == REX_OK);
    CHECK(written == 0U);

    CHECK(rex_source_write_text(source, two_byte, sizeof(two_byte), &written, 0U) == REX_OK);
    CHECK(written == sizeof(two_byte));
    CHECK(
        rex_source_write_text(source, four_byte, sizeof(four_byte), &written, 0U) == REX_ERR_AGAIN
    );
    CHECK(written == 0U);
    CHECK(rex_source_submit(source, sizeof(two_byte)) == REX_OK);
    CHECK(rex_source_writable(source, sizeof(output), &available, 0U) == REX_OK);
    CHECK(available == sizeof(output));
    CHECK(rex_source_write_text(source, four_byte, sizeof(four_byte), &written, 0U) == REX_OK);
    CHECK(written == sizeof(four_byte));
    CHECK(
        rex_source_read(source, sizeof(two_byte), output, sizeof(output), &view) == sizeof(output)
    );
    CHECK(memcmp(output, four_byte, sizeof(output)) == 0);
    CHECK(
        view.earliest_offset == sizeof(two_byte)
        && view.next_offset == sizeof(two_byte) + sizeof(four_byte)
    );
    rex_source_release(source);

    CHECK(rex_source_open(&small, loop, 2U, 3U, &err) == REX_OK);
    if (small != NULL) {
        CHECK(
            rex_source_write_text(small, four_byte, sizeof(four_byte), &written, 0U)
            == REX_ERR_INVALID
        );
        CHECK(written == 0U);
        rex_source_release(small);
    }

    CHECK(rex_source_open(&cancelled, loop, 3U, 4U, &err) == REX_OK);
    if (cancelled != NULL) {
        rex_source_cancel(cancelled);
        CHECK(rex_source_write(cancelled, "x", 1U, &written) == REX_ERR_CLOSED);
        CHECK(rex_source_writable(cancelled, 4U, &available, 0U) == REX_ERR_CLOSED);
        rex_source_finish(cancelled, REX_OK, REX_SOURCE_ERROR_NONE, 0UL);
        rex_source_exited(cancelled, 0, 0, REX_OK, 0UL);
        (void)rex_source_read(cancelled, 0U, NULL, 0U, &view);
        CHECK(view.capture == REX_CAPTURE_CANCELLED);
        CHECK(view.process == REX_PROCESS_EXITED);
        rex_source_release(cancelled);
    }
    rex_loop_close(loop);
}

static void test_sources(void)
{
    rex_loop *loop = NULL;
    rex_source *source = NULL;
    rex_source *other = NULL;
    rex_source *queued = NULL;
    rex_source_view view;
    rex_event event;
    rex_error err;
    rex_size written = 0U;
    rex_size available = 0U;
    char bytes[16];
    rex_bool has_event;
    unsigned index;

    CHECK(rex_loop_open(&loop, &err) == REX_OK);
    if (loop == NULL)
        return;
    CHECK(rex_source_open(&source, loop, 7U, 8U, &err) == REX_OK);
    CHECK(rex_source_open(&other, loop, 9U, 8U, &err) == REX_OK);
    CHECK(rex_source_open(&queued, loop, 11U, 8U, &err) == REX_OK);
    if (source == NULL || other == NULL || queued == NULL) {
        rex_source_release(source);
        rex_source_release(other);
        rex_source_release(queued);
        rex_loop_close(loop);
        return;
    }
    /* Output, capture failure and exit can share one notice. The accepted
       prefix and true process result remain available after that notice. */
    CHECK(rex_source_write(source, "prefix", 6U, &written) == REX_OK);
    CHECK(written == 6U);
    rex_source_finish(source, REX_ERR_IO, REX_SOURCE_ERROR_READ, 23UL);
    rex_source_exited(source, 17, 0, REX_OK, 0UL);
    CHECK(rex_loop_wait_event(loop, &event, 0U, &has_event) == REX_OK && has_event);
    CHECK(event.source == source && event.token == 7U);
    CHECK(rex_loop_poll_event(loop, &event, &has_event) == REX_OK && !has_event);
    CHECK(rex_source_read(source, 0U, bytes, sizeof(bytes), &view) == 6U);
    CHECK(memcmp(bytes, "prefix", 6U) == 0);
    CHECK(view.next_offset == 6U && view.earliest_offset == 0U);
    CHECK(view.capture == REX_CAPTURE_FAILED);
    CHECK(view.error_stage == REX_SOURCE_ERROR_READ && view.native_error == 23UL);
    CHECK(view.result == REX_ERR_IO);
    CHECK(view.process == REX_PROCESS_EXITED && view.exit_code == 17);
    CHECK(rex_source_writable(source, 8U, &available, 0U) == REX_ERR_CLOSED);
    CHECK(available == 0U);
    CHECK(rex_source_write(source, "ignored", 7U, &written) == REX_ERR_CLOSED);
    CHECK(written == 0U);
    rex_source_finish(source, REX_OK, REX_SOURCE_ERROR_NONE, 0UL);
    rex_source_exited(source, 0, 0, REX_OK, 0UL);
    (void)rex_source_read(source, 0U, NULL, 0U, &view);
    CHECK(view.capture == REX_CAPTURE_FAILED && view.exit_code == 17);
    CHECK(rex_source_read(source, 0U, bytes, sizeof(bytes), &view) == 6U);
    CHECK(memcmp(bytes, "prefix", 6U) == 0);

    /* Reads do not return capture credit, and an older submitted offset
       cannot grant the same space twice. */
    CHECK(rex_source_write(other, "abcdefgh", 8U, &written) == REX_OK);
    CHECK(written == 8U);
    CHECK(rex_source_read(other, 0U, bytes, sizeof(bytes), &view) == 8U);
    CHECK(rex_source_write(other, "i", 1U, &written) == REX_ERR_AGAIN);
    CHECK(written == 0U);
    CHECK(rex_source_writable(other, 8U, &available, 0U) == REX_ERR_AGAIN);
    CHECK(available == 0U);
    CHECK(rex_source_submit(other, 4U) == REX_OK);
    CHECK(rex_source_write(other, "ijkl", 4U, &written) == REX_OK);
    CHECK(written == 4U);
    CHECK(rex_source_submit(other, 0U) == REX_OK);
    CHECK(rex_source_writable(other, 8U, &available, 0U) == REX_ERR_AGAIN);
    CHECK(available == 0U);
    CHECK(rex_source_read(other, 4U, bytes, sizeof(bytes), &view) == 8U);
    CHECK(memcmp(bytes, "efghijkl", 8U) == 0);
    CHECK(view.earliest_offset == 4U && view.next_offset == 12U);
    CHECK(rex_loop_poll_event(loop, &event, &has_event) == REX_OK && has_event);
    CHECK(event.source == other && event.token == 9U);
    CHECK(rex_loop_poll_event(loop, &event, &has_event) == REX_OK && !has_event);

    /* Repeated updates coalesce per source, and a polled source can queue
       its next update without retaining an old event allocation. */
    for (index = 0U; index < 1000U; ++index) {
        CHECK(rex_source_submit(other, 12U + index) == REX_OK);
        CHECK(rex_source_write(other, "x", 1U, &written) == REX_OK);
        CHECK(written == 1U);
    }
    CHECK(rex_source_write(queued, "tail", 4U, &written) == REX_OK);
    CHECK(written == 4U);
    rex_source_finish(queued, REX_OK, REX_SOURCE_ERROR_NONE, 0UL);
    rex_source_exited(queued, 0, 0, REX_OK, 0UL);
    rex_source_finish(other, REX_OK, REX_SOURCE_ERROR_NONE, 0UL);
    rex_source_exited(other, 0, 0, REX_OK, 0UL);
    CHECK(rex_loop_poll_event(loop, &event, &has_event) == REX_OK && has_event);
    CHECK(event.source == other && event.token == 9U);
    CHECK(rex_loop_poll_event(loop, &event, &has_event) == REX_OK && has_event);
    CHECK(event.source == queued && event.token == 11U);
    CHECK(rex_loop_poll_event(loop, &event, &has_event) == REX_OK && !has_event);
    (void)rex_source_read(other, 0U, NULL, 0U, &view);
    CHECK(view.capture == REX_CAPTURE_EOF && view.process == REX_PROCESS_EXITED);
    rex_source_release(source);
    rex_source_release(other);
    rex_source_release(queued);
    rex_loop_close(loop);
}

static int config_load_fails(const char *contents)
{
    static const char *path = "c89-test-config-bad.ini";
    rex_config config;
    rex_error err;
    rex_result result;
    FILE *file;

    file = fopen(path, "w");
    if (file == NULL)
        return 0;
    fputs(contents, file);
    if (fclose(file) != 0)
        return 0;
    rex_config_defaults(&config);
    rex_error_clear(&err);
    result = rex_config_load(&config, path, &err);
    remove(path);
    return result != REX_OK;
}

static void test_config_string_limits(void)
{
    static const struct {
        const char *key;
        unsigned capacity;
    } cases[] = {
        {"target", 64U},
        {"daemon_id", 64U},
        {"reverse_route", 64U},
        {"default_shell", 256U},
        {"workdir", 512U},
        {"reverse_broker_host", 128U},
        {"listen_host", 128U},
        {"expected_broker_id", 64U},
        {"allowed_brokers", 256U}
    };
    char line[600];
    unsigned index;

    for (index = 0U; index < REX_ARRAY_SIZE(cases); ++index) {
        int prefix = snprintf(line, sizeof(line), "%s = ", cases[index].key);

        CHECK(prefix > 0 && (unsigned)prefix + cases[index].capacity + 2U < sizeof(line));
        if (prefix <= 0 || (unsigned)prefix + cases[index].capacity + 2U >= sizeof(line))
            continue;
        memset(line + prefix, 'x', cases[index].capacity);
        line[prefix + cases[index].capacity] = '\n';
        line[prefix + cases[index].capacity + 1U] = '\0';
        CHECK(config_load_fails(line));
    }
}

static void test_config(void)
{
    static const char *path = "c89-test-config.ini";
    rex_config config;
    rex_error err;
    FILE *file;
    char boundary_line[512];

    rex_config_defaults(&config);
    CHECK(strcmp(config.target, "c89-daemon") == 0);
    CHECK(config.reverse_route[0] == '\0');
    CHECK(!config.reverse_route_set);
    CHECK(strcmp(config.default_shell, "") == 0);
    CHECK(strcmp(config.workdir, "") == 0);
    CHECK(strcmp(config.allowed_brokers, "") == 0);
    CHECK(!config.allowed_brokers_set);
    CHECK(config.log_level == REX_LOG_INFO);

    file = fopen(path, "w");
    CHECK(file != NULL);
    if (file == NULL)
        return;
    fprintf(file, "daemon_id = " TEST_UUID_A "\n");
    fprintf(file, "workdir = .\n");
    fprintf(file, "default_shell = /bin/sh\n");
    fprintf(file, "log_level = trace\n");
    fprintf(file, "broker_disconnect_ttl_seconds = 120\n");
    fprintf(file, "liveness_interval_ms = 2500\n");
    fprintf(file, "liveness_timeout_ms = 3000\n");
    fprintf(file, "liveness_missed_pongs = 4\n");
    fprintf(file, "expected_broker_id = " TEST_UUID_A "\n");
    fprintf(file, "allowed_brokers = " TEST_UUID_A ", " TEST_UUID_B "\n");
    fprintf(file, "transfer_max_archive_bytes = 1048576\n");
    fprintf(file, "transfer_max_entry_bytes = 524288\n");
    fprintf(file, "transfer_max_entries = 12345\n");
    fprintf(file, "transfer_max_path_bytes = 4096\n");
    CHECK(fclose(file) == 0);

    rex_error_clear(&err);
    CHECK(rex_config_load(&config, path, &err) == REX_OK);
    CHECK(rex_config_load(&config, path, NULL) == REX_OK);
    CHECK(strcmp(config.daemon_id, TEST_UUID_A) == 0);
    CHECK(strcmp(config.workdir, ".") == 0);
    CHECK(strcmp(config.default_shell, "/bin/sh") == 0);
    CHECK(config.log_level == REX_LOG_TRACE);
    CHECK(config.broker_disconnect_ttl_seconds == 120U);
    CHECK(config.liveness_interval_ms == 2500U);
    CHECK(config.liveness_timeout_ms == 3000U);
    CHECK(config.liveness_missed_pongs == 4U);
    CHECK(strcmp(config.expected_broker_id, TEST_UUID_A) == 0);
    CHECK(strcmp(config.allowed_brokers, TEST_UUID_A "," TEST_UUID_B) == 0);
    CHECK(config.allowed_brokers_set);
    CHECK(config.transfer_max_archive_bytes == 1048576U);
    CHECK(config.transfer_max_entry_bytes == 524288U);
    CHECK(config.transfer_max_entries == 12345U);
    CHECK(config.transfer_max_path_bytes == 4096U);

    remove("c89-test-missing-workdir");
    CHECK(config_load_fails("workdir = c89-test-missing-workdir\n"));
    {
        FILE *missing = fopen("c89-test-config.ini", "w");

        CHECK(missing != NULL);
        if (missing != NULL) {
            fprintf(missing, "workdir = c89-test-config.ini\n");
            CHECK(fclose(missing) == 0);
            CHECK(rex_config_load(&config, "c89-test-config.ini", &err) == REX_ERR_INVALID);
            CHECK(strstr(err.message, "is not a directory") != NULL);
            CHECK(rex_config_load(&config, "c89-test-config.ini", NULL) == REX_ERR_INVALID);
        }
    }

    file = fopen(path, "w");
    CHECK(file != NULL);
    if (file != NULL) {
        fprintf(file, "workdir =\n");
        fprintf(file, "default_shell =\n");
        CHECK(fclose(file) == 0);
        CHECK(rex_config_load(&config, path, &err) == REX_OK);
        CHECK(strcmp(config.workdir, "") == 0);
        CHECK(strcmp(config.default_shell, "") == 0);
    }

    file = fopen(path, "w");
    CHECK(file != NULL);
    if (file != NULL) {
        fprintf(file, "reverse_allow_insecure_http = false\n");
        fprintf(file, "reverse_allow_insecure_http = 0\n");
        fprintf(file, "allowed_brokers =\n");
        CHECK(fclose(file) == 0);
        rex_config_defaults(&config);
        CHECK(rex_config_load(&config, path, &err) == REX_OK);
        CHECK(!config.reverse_allow_insecure_http);
        CHECK(config.allowed_brokers_set);
        CHECK(config.allowed_brokers[0] == '\0');
    }

    file = fopen(path, "w");
    CHECK(file != NULL);
    if (file != NULL) {
        fprintf(file, "reverse_allow_insecure_http = true\n");
        CHECK(fclose(file) == 0);
        rex_config_defaults(&config);
        CHECK(rex_config_load(&config, path, &err) == REX_OK);
        CHECK(config.reverse_allow_insecure_http);
    }
    file = fopen(path, "w");
    CHECK(file != NULL);
    if (file != NULL) {
        fprintf(file, "reverse_allow_insecure_http = 1\n");
        CHECK(fclose(file) == 0);
        rex_config_defaults(&config);
        CHECK(rex_config_load(&config, path, &err) == REX_OK);
        CHECK(config.reverse_allow_insecure_http);
    }

    file = fopen(path, "w");
    CHECK(file != NULL);
    if (file != NULL) {
        fprintf(file, "allowed_brokers = , \n");
        CHECK(fclose(file) == 0);
        rex_config_defaults(&config);
        CHECK(rex_config_load(&config, path, &err) == REX_OK);
        CHECK(config.allowed_brokers_set);
        CHECK(config.allowed_brokers[0] == '\0');
    }

    file = fopen(path, "w");
    CHECK(file != NULL);
    if (file != NULL) {
        fprintf(file, "expected_broker_id = " TEST_UUID_UPPER "\n");
        fprintf(file, "allowed_brokers = " TEST_UUID_UPPER "\n");
        CHECK(fclose(file) == 0);
        rex_config_defaults(&config);
        CHECK(rex_config_load(&config, path, &err) == REX_OK);
        CHECK(strcmp(config.expected_broker_id, TEST_UUID_UPPER_LOWER) == 0);
        CHECK(strcmp(config.allowed_brokers, TEST_UUID_UPPER_LOWER) == 0);
    }
    remove(path);

    CHECK(config_load_fails("connection_mode = forward\n"));
    CHECK(config_load_fails("reverse_transport = tls\n"));
    CHECK(config_load_fails("reverse_broker_port = 0\n"));
    CHECK(config_load_fails("reverse_broker_port = 70000\n"));
    CHECK(config_load_fails("max_open_sessions = -1\n"));
    CHECK(config_load_fails("max_open_sessions = +1\n"));
    CHECK(config_load_fails("max_open_sessions =\n"));
    CHECK(config_load_fails("max_open_sessions = 4294967296\n"));
    CHECK(config_load_fails("request_timeout_ms = 0\n"));
    CHECK(config_load_fails("max_open_sessions = 0\n"));
    CHECK(config_load_fails("broker_disconnect_ttl_seconds = 0\n"));
    CHECK(config_load_fails("liveness_interval_ms = 0\n"));
    CHECK(config_load_fails("liveness_timeout_ms = 0\n"));
    CHECK(config_load_fails("liveness_missed_pongs = 0\n"));
    CHECK(config_load_fails("transfer_max_entries = 0\n"));
    CHECK(config_load_fails("transfer_max_archive_bytes = 0\n"));
    CHECK(config_load_fails("transfer_max_archive_bytes = -1\n"));
    CHECK(config_load_fails("transfer_max_archive_bytes = +1\n"));
    CHECK(config_load_fails("transfer_max_archive_bytes =\n"));
    CHECK(config_load_fails("transfer_max_archive_bytes = 18446744073709551616\n"));
    CHECK(
        config_load_fails("transfer_max_archive_bytes = 1024\ntransfer_max_entry_bytes = 2048\n")
    );
    CHECK(config_load_fails("max_envelope_bytes = 4095\n"));
    CHECK(config_load_fails("log_level = loud\n"));
    CHECK(config_load_fails("reverse_allow_insecure_http = maybe\n"));
    CHECK(config_load_fails("reverse_route =\n"));
    CHECK(config_load_fails("daemon_id = broker-a\n"));
    CHECK(config_load_fails("daemon_id = " TEST_UUID_UPPER "\n"));
    CHECK(config_load_fails("daemon_id = 000000000000400080000000000000a1\n"));
    CHECK(config_load_fails("expected_broker_id = broker-a\n"));
    CHECK(config_load_fails("expected_broker_id =\n"));
    CHECK(config_load_fails("expected_broker_id = 000000000000400080000000000000a1\n"));
    CHECK(config_load_fails("expected_broker_id = 00000000-0000-4000-8000-0000000000ag\n"));
    CHECK(config_load_fails("allowed_brokers = broker-a\n"));
    CHECK(config_load_fails("allowed_brokers = " TEST_UUID_A ", broker-b\n"));
    CHECK(config_load_fails(
        "expected_broker_id = 0000000000000000000000000000000000000000000000000000000000000000\n"
    ));
    {
        char long_value[320];
        rex_size offset = (rex_size)snprintf(long_value, sizeof(long_value), "allowed_brokers = ");

        memset(long_value + offset, 'a', 260U);
        long_value[offset + 260U] = '\n';
        long_value[offset + 261U] = '\0';
        CHECK(config_load_fails(long_value));
    }
    {
        char long_line[600];

        memset(long_line, 'x', sizeof(long_line) - 2U);
        long_line[sizeof(long_line) - 2U] = '\n';
        long_line[sizeof(long_line) - 1U] = '\0';
        CHECK(config_load_fails(long_line));
    }
    test_config_string_limits();
    CHECK(!config_load_fails("unknown_key = value\n"));

    memset(boundary_line, '#', sizeof(boundary_line) - 1U);
    boundary_line[sizeof(boundary_line) - 1U] = '\0';
    CHECK(!config_load_fails(boundary_line));

    rex_config_defaults(&config);
    file = fopen(path, "w");
    CHECK(file != NULL);
    if (file != NULL) {
        fprintf(file, "target = \"quoted-target\"\n");
        fprintf(file, "default_shell = '/bin/sh'\n");
        CHECK(fclose(file) == 0);
        CHECK(rex_config_load(&config, path, &err) == REX_OK);
        CHECK(strcmp(config.target, "quoted-target") == 0);
        CHECK(strcmp(config.reverse_route, "quoted-target") == 0);
        CHECK(!config.reverse_route_set);
        CHECK(strcmp(config.default_shell, "/bin/sh") == 0);
    }

    file = fopen(path, "w");
    CHECK(file != NULL);
    if (file != NULL) {
        fprintf(file, "target = advertised-name\n");
        fprintf(file, "reverse_route = public-route\n");
        CHECK(fclose(file) == 0);
        rex_config_defaults(&config);
        CHECK(rex_config_load(&config, path, &err) == REX_OK);
        CHECK(strcmp(config.target, "advertised-name") == 0);
        CHECK(strcmp(config.reverse_route, "public-route") == 0);
        CHECK(config.reverse_route_set);
    }
    remove(path);

    file = fopen(path, "w");
    CHECK(file != NULL);
    if (file != NULL) {
        fprintf(file, "# stdio failure injection fixture\n");
        CHECK(fclose(file) == 0);
        rex_config_defaults(&config);
        rex_config_test_force_io_failures(1, 0);
        CHECK(rex_config_load(&config, path, &err) == REX_ERR_IO);
        CHECK(strstr(err.message, "config read failed") != NULL);

        rex_config_test_force_io_failures(0, 1);
        CHECK(rex_config_load(&config, path, &err) == REX_ERR_IO);
        CHECK(strstr(err.message, "config close failed") != NULL);
        rex_config_test_force_io_failures(0, 0);
    }
    remove(path);
}

static void test_workdir_error_bounds(void)
{
    static const char *path = "c89-test-config-bounds.ini";
    static const char prefix[] = "c89-test-missing-workdir/";
    static const unsigned lengths[] = {32U, 180U, 240U, 511U, 511U};
    struct {
        unsigned char before[16];
        rex_error error;
        unsigned char after[16];
    } guarded;
    rex_config config;
    rex_fs_meta metadata;
    rex_fs_error fs_error;
    unsigned char canary[16];
    char native_error[64];
    FILE *file;
    unsigned index;
    rex_size i;

    file = fopen(path, "w");
    CHECK(file != NULL);
    if (file == NULL)
        return;
    CHECK(fclose(file) == 0);
    memset(canary, 0xA5, sizeof(canary));
    for (index = 0U; index < REX_ARRAY_SIZE(lengths); ++index) {
        rex_config_defaults(&config);
        memset(config.workdir, 'x', lengths[index]);
        /* The last case uses one overlong component for a native path error. */
        if (index + 1U < REX_ARRAY_SIZE(lengths)) {
            memcpy(config.workdir, prefix, sizeof(prefix) - 1U);
            for (i = sizeof(prefix); i + 1U < lengths[index]; i += 2U)
                config.workdir[i] = '/';
        }
        config.workdir[lengths[index]] = '\0';
        CHECK(rex_fs_stat(config.workdir, &metadata, &fs_error) != REX_OK);
        memset(&guarded, 0xA5, sizeof(guarded));
        CHECK(rex_config_load(&config, path, &guarded.error) == REX_ERR_INVALID);
        CHECK(rex_config_load(&config, path, NULL) == REX_ERR_INVALID);
        CHECK(guarded.error.code == REX_ERR_INVALID);
        CHECK(memcmp(guarded.before, canary, sizeof(canary)) == 0);
        CHECK(memcmp(guarded.after, canary, sizeof(canary)) == 0);
        CHECK(memchr(guarded.error.message, '\0', sizeof(guarded.error.message)) != NULL);
        CHECK(strlen(config.workdir) == lengths[index]);
        if (memchr(guarded.error.message, '\0', sizeof(guarded.error.message)) == NULL)
            continue;
        if (fs_error.reason == REX_FS_REASON_NOT_FOUND) {
            CHECK(strstr(guarded.error.message, "' does not exist") != NULL);
        } else {
            snprintf(native_error, sizeof(native_error), "(filesystem error %d)", fs_error.native);
            CHECK(strstr(guarded.error.message, native_error) != NULL);
        }
        if (lengths[index] < 128U) {
            CHECK(strstr(guarded.error.message, config.workdir) != NULL);
            CHECK(strstr(guarded.error.message, "...") == NULL);
        } else if (lengths[index] >= sizeof(guarded.error.message)) {
            CHECK(strstr(guarded.error.message, "...'") != NULL);
        }
    }
    remove(path);
}

static void check_fs_native_error(const rex_fs_error *error)
{
#if defined(REX_PLATFORM_OS2)
    CHECK(error->domain == REX_FS_NATIVE_OS2);
#else
    CHECK(error->domain == REX_FS_NATIVE_ERRNO);
#endif
    CHECK(error->native != 0);
}

static void test_fs_errors(void)
{
    rex_fs_error fs_err;
    rex_fs_meta meta;
    rex_fs_file *file = NULL;
    rex_size written = 0U;
    char buffer[64];

    rex_fs_error_clear(&fs_err);
    CHECK(fs_err.reason == REX_FS_REASON_NONE);
    CHECK(fs_err.domain == REX_FS_NATIVE_NONE && fs_err.native == 0);
    (void)rex_fs_unlink("rex-fs-test-core/file", &fs_err);
    (void)rex_fs_unlink("rex-fs-test-core/link", &fs_err);
    (void)rex_fs_rmdir("rex-fs-test-core", &fs_err);

    CHECK(rex_fs_mkdir("rex-fs-test-core", 0755U, &fs_err) == REX_OK);
    CHECK(rex_fs_mkdir("rex-fs-test-core", 0755U, &fs_err) == REX_ERR_IO);
    CHECK(fs_err.reason == REX_FS_REASON_EXISTS);
    check_fs_native_error(&fs_err);
    CHECK(rex_fs_open_write("rex-fs-test-core/file", &file, &fs_err) == REX_OK);
    CHECK(file != NULL);
    CHECK(rex_fs_write(file, "x", 1U, &written, &fs_err) == REX_OK);
    CHECK(written == 1U);
    CHECK(rex_fs_close_file(file, &fs_err) == REX_OK);

    CHECK(rex_fs_stat("rex-fs-test-core/missing", &meta, &fs_err) == REX_ERR_IO);
    CHECK(fs_err.reason == REX_FS_REASON_NOT_FOUND);
    check_fs_native_error(&fs_err);
    CHECK(rex_fs_unlink("rex-fs-test-core/missing", &fs_err) == REX_ERR_IO);
    CHECK(fs_err.reason == REX_FS_REASON_NOT_FOUND);
    check_fs_native_error(&fs_err);
    CHECK(rex_fs_rmdir("rex-fs-test-core", &fs_err) == REX_ERR_IO);
    CHECK(fs_err.reason == REX_FS_REASON_OTHER);
    check_fs_native_error(&fs_err);

    CHECK(rex_fs_stat("rex-fs-test-core/file", &meta, &fs_err) == REX_OK);
    CHECK(meta.kind == REX_FS_KIND_FILE);
    CHECK(rex_fs_stat("rex-fs-test-core", &meta, &fs_err) == REX_OK);
    CHECK(meta.kind == REX_FS_KIND_DIRECTORY);

#if defined(REX_PLATFORM_POSIX)
    CHECK(rex_fs_symlink("file", "rex-fs-test-core/link", &fs_err) == REX_OK);
    CHECK(rex_fs_lstat("rex-fs-test-core/link", &meta, &fs_err) == REX_OK);
    CHECK(meta.kind == REX_FS_KIND_SYMLINK);
    CHECK(rex_fs_readlink("rex-fs-test-core/link", buffer, sizeof(buffer), &fs_err) == REX_OK);
    CHECK(strcmp(buffer, "file") == 0);
    CHECK(
        rex_fs_readlink("rex-fs-test-core/file", buffer, sizeof(buffer), &fs_err) == REX_ERR_INVALID
    );
    CHECK(fs_err.reason == REX_FS_REASON_INVALID);
    CHECK(rex_fs_unlink("rex-fs-test-core/link", &fs_err) == REX_OK);
    if (geteuid() != 0) {
        CHECK(rex_fs_chmod("rex-fs-test-core/file", 0U, &fs_err) == REX_OK);
        CHECK(rex_fs_open_read("rex-fs-test-core/file", &file, &fs_err) == REX_ERR_IO);
        CHECK(fs_err.reason == REX_FS_REASON_DENIED);
        CHECK(rex_fs_chmod("rex-fs-test-core/file", 0644U, &fs_err) == REX_OK);
    }
#else
    CHECK(rex_fs_symlink("file", "rex-fs-test-core/link", &fs_err) == REX_ERR_UNSUPPORTED);
    CHECK(fs_err.reason == REX_FS_REASON_UNSUPPORTED);
    CHECK(fs_err.domain == REX_FS_NATIVE_NONE && fs_err.native == 0);
    CHECK(
        rex_fs_readlink("rex-fs-test-core/link", buffer, sizeof(buffer), &fs_err)
        == REX_ERR_UNSUPPORTED
    );
    CHECK(fs_err.reason == REX_FS_REASON_UNSUPPORTED);
    CHECK(rex_fs_chmod("rex-fs-test-core/file", 0600U, &fs_err) == REX_OK);
#endif

    {
        rex_fs_dir *dir = NULL;

        CHECK(rex_fs_opendir("rex-fs-test-core/file", &dir, &fs_err) == REX_ERR_IO);
        CHECK(fs_err.reason == REX_FS_REASON_NOT_DIRECTORY);
        if (dir != NULL)
            CHECK(rex_fs_close_dir(dir, NULL) == REX_OK);
    }
    CHECK(rex_fs_close_file(NULL, &fs_err) == REX_OK);

    CHECK(rex_fs_unlink("rex-fs-test-core/file", &fs_err) == REX_OK);
    CHECK(rex_fs_rmdir("rex-fs-test-core", &fs_err) == REX_OK);
}

static void test_fs_native_reason_mapping(void)
{
    typedef struct {
        int native;
        rex_fs_reason reason;
    } mapping_case;
    static const mapping_case errno_cases[] = {
        {ENOENT, REX_FS_REASON_NOT_FOUND},
        {EEXIST, REX_FS_REASON_EXISTS},
        {EACCES, REX_FS_REASON_DENIED},
        {EPERM, REX_FS_REASON_DENIED},
        {ENOTDIR, REX_FS_REASON_NOT_DIRECTORY},
        {EISDIR, REX_FS_REASON_IS_DIRECTORY},
        {ENAMETOOLONG, REX_FS_REASON_NAME_TOO_LONG},
        {ENOSPC, REX_FS_REASON_NO_SPACE},
        {ENOMEM, REX_FS_REASON_NOMEM},
        {EINVAL, REX_FS_REASON_INVALID},
        {0x7FFF, REX_FS_REASON_OTHER}
    };
    unsigned index;

    for (index = 0U; index < REX_ARRAY_SIZE(errno_cases); ++index)
        CHECK(
            rex_fs_test_reason_from_native(REX_FS_NATIVE_ERRNO, errno_cases[index].native)
            == errno_cases[index].reason
        );

#if defined(REX_PLATFORM_OS2)
    {
        static const mapping_case os2_cases[] = {
            {ERROR_FILE_NOT_FOUND, REX_FS_REASON_NOT_FOUND},
            {ERROR_PATH_NOT_FOUND, REX_FS_REASON_NOT_FOUND},
            {ERROR_ACCESS_DENIED, REX_FS_REASON_DENIED},
            {ERROR_SHARING_VIOLATION, REX_FS_REASON_DENIED},
            {ERROR_INVALID_ACCESS, REX_FS_REASON_DENIED},
            {ERROR_FILE_EXISTS, REX_FS_REASON_EXISTS},
            {ERROR_ALREADY_EXISTS, REX_FS_REASON_EXISTS},
            {ERROR_BUFFER_OVERFLOW, REX_FS_REASON_NAME_TOO_LONG},
            {ERROR_FILENAME_EXCED_RANGE, REX_FS_REASON_NAME_TOO_LONG},
            {ERROR_NOT_ENOUGH_MEMORY, REX_FS_REASON_NOMEM},
            {ERROR_INVALID_NAME, REX_FS_REASON_INVALID},
            {ERROR_DIR_NOT_EMPTY, REX_FS_REASON_OTHER},
            {0x7FFF, REX_FS_REASON_OTHER}
        };

        for (index = 0U; index < REX_ARRAY_SIZE(os2_cases); ++index)
            CHECK(
                rex_fs_test_reason_from_native(REX_FS_NATIVE_OS2, os2_cases[index].native)
                == os2_cases[index].reason
            );
    }
#endif
}

static void test_fs_directory_and_path_helpers(void)
{
    rex_fs_dir *dir = NULL;
    rex_fs_file *file = NULL;
    rex_fs_meta meta;
    rex_fs_error error;
    rex_size written = 0U;
    char base[512];
    char absolute[512];
    char entry[512];
    char resolved[512];
    char short_resolved[2];
    char name[128];
    int has_entry = 0;
    unsigned count = 0U;
    rex_result result;
    rex_fs_dir *missing_dir = NULL;

    rex_fs_error_clear(&error);
    (void)rex_fs_unlink("rex-fs-walk-core/file", &error);
    (void)rex_fs_rmdir("rex-fs-walk-core", &error);
    (void)rex_fs_unlink("rex-fs-walk-missing/file", &error);
    (void)rex_fs_rmdir("rex-fs-walk-missing", &error);

    result = rex_fs_opendir("rex-fs-walk-missing", &missing_dir, &error);
    if (result == REX_OK) {
        CHECK(missing_dir != NULL);
        result = rex_fs_readdir(missing_dir, name, sizeof(name), &meta, &has_entry, &error);
        CHECK(result == REX_ERR_IO);
        CHECK(error.reason == REX_FS_REASON_NOT_FOUND);
        CHECK(rex_fs_close_dir(missing_dir, NULL) == REX_OK);
        missing_dir = NULL;
    } else {
        CHECK(result == REX_ERR_IO);
        CHECK(error.reason == REX_FS_REASON_NOT_FOUND);
        CHECK(missing_dir == NULL);
    }
    CHECK(rex_fs_readdir(NULL, name, sizeof(name), &meta, &has_entry, &error) == REX_ERR_INVALID);
    CHECK(error.reason == REX_FS_REASON_INVALID);

    CHECK(rex_fs_mkdir("rex-fs-walk-core", 0755U, &error) == REX_OK);
    CHECK(rex_fs_open_write("rex-fs-walk-core/file", &file, &error) == REX_OK);
    CHECK(file != NULL);
    if (file != NULL) {
        CHECK(rex_fs_write(file, "x", 1U, &written, &error) == REX_OK);
        CHECK(written == 1U);
        CHECK(rex_fs_close_file(file, &error) == REX_OK);
    }

#if defined(REX_PLATFORM_OS2)
    dir = (rex_fs_dir *)1;
    rex_fs_test_fail_opendir_alloc(1);
    CHECK(rex_fs_opendir("rex-fs-walk-core", &dir, &error) == REX_ERR_NOMEM);
    CHECK(dir == NULL);
    CHECK(error.reason == REX_FS_REASON_NOMEM && error.domain == REX_FS_NATIVE_NONE);

    dir = (rex_fs_dir *)1;
    rex_fs_test_fail_opendir_alloc(2);
    CHECK(rex_fs_opendir("rex-fs-walk-core", &dir, &error) == REX_ERR_NOMEM);
    CHECK(dir == NULL);
    CHECK(error.reason == REX_FS_REASON_NOMEM && error.domain == REX_FS_NATIVE_NONE);
#endif

    CHECK(rex_fs_opendir("rex-fs-walk-core", &dir, &error) == REX_OK);
    CHECK(dir != NULL);
#if defined(REX_PLATFORM_OS2)
    rex_fs_test_fail_readdir(REX_FS_TEST_READDIR_FIRST, ERROR_ACCESS_DENIED);
    has_entry = 1;
    CHECK(rex_fs_readdir(dir, name, sizeof(name), &meta, &has_entry, &error) == REX_ERR_IO);
    CHECK(!has_entry);
    CHECK(
        error.reason == REX_FS_REASON_DENIED && error.domain == REX_FS_NATIVE_OS2
        && error.native == ERROR_ACCESS_DENIED
    );
#endif
    has_entry = 1;
    CHECK(rex_fs_readdir(dir, name, 1U, &meta, &has_entry, &error) == REX_ERR_IO);
    CHECK(error.reason == REX_FS_REASON_NAME_TOO_LONG);
    CHECK(has_entry == 0);
    CHECK(rex_fs_close_dir(dir, NULL) == REX_OK);
    dir = NULL;
    CHECK(rex_fs_opendir("rex-fs-walk-core", &dir, &error) == REX_OK);
    CHECK(dir != NULL);
    while (dir != NULL
           && rex_fs_readdir(dir, name, sizeof(name), &meta, &has_entry, &error) == REX_OK
           && has_entry) {
        CHECK(name[0] != '\0');
        CHECK(meta.kind == REX_FS_KIND_FILE || meta.kind == REX_FS_KIND_DIRECTORY);
        ++count;
    }
    CHECK(count == 1U);
    CHECK(rex_fs_close_dir(dir, NULL) == REX_OK);

#if defined(REX_PLATFORM_OS2)
    dir = NULL;
    CHECK(rex_fs_opendir("rex-fs-walk-core", &dir, &error) == REX_OK);
    CHECK(rex_fs_readdir(dir, name, sizeof(name), &meta, &has_entry, &error) == REX_OK);
    CHECK(has_entry);
    rex_fs_test_fail_readdir(REX_FS_TEST_READDIR_NEXT, ERROR_FILENAME_EXCED_RANGE);
    CHECK(rex_fs_readdir(dir, name, sizeof(name), &meta, &has_entry, &error) == REX_ERR_IO);
    CHECK(!has_entry);
    CHECK(
        error.reason == REX_FS_REASON_NAME_TOO_LONG && error.domain == REX_FS_NATIVE_OS2
        && error.native == ERROR_FILENAME_EXCED_RANGE
    );
    CHECK(rex_fs_close_dir(dir, NULL) == REX_OK);
#endif

    dir = NULL;
    CHECK(rex_fs_opendir("rex-fs-walk-core", &dir, &error) == REX_OK);
    CHECK(rex_fs_readdir(dir, name, sizeof(name), &meta, &has_entry, &error) == REX_OK);
    rex_fs_test_fail_close_dir(1);
    CHECK(rex_fs_close_dir(dir, &error) == REX_ERR_IO);
    rex_fs_test_fail_close_dir(0);
    dir = NULL;
#if defined(REX_PLATFORM_OS2)
    CHECK(error.reason == REX_FS_REASON_DENIED);
    CHECK(error.domain == REX_FS_NATIVE_OS2 && error.native == ERROR_ACCESS_DENIED);
#else
    CHECK(error.reason == REX_FS_REASON_OTHER);
    CHECK(error.domain == REX_FS_NATIVE_ERRNO && error.native == EIO);
#endif
    CHECK(rex_fs_opendir("rex-fs-walk-core", &dir, &error) == REX_OK);
    CHECK(rex_fs_close_dir(dir, &error) == REX_OK);
    CHECK(error.reason == REX_FS_REASON_NONE && error.domain == REX_FS_NATIVE_NONE);

    CHECK(rex_fs_realpath(".", base, sizeof(base), &error) == REX_OK);
    {
        char short_path[2];

        CHECK(rex_fs_realpath(".", short_path, sizeof(short_path), &error) == REX_ERR_IO);
        CHECK(error.reason == REX_FS_REASON_NAME_TOO_LONG);
        CHECK(rex_fs_resolve_absolute(base, short_path, sizeof(short_path), &error) == REX_ERR_IO);
        CHECK(error.reason == REX_FS_REASON_NAME_TOO_LONG);
    }
    CHECK(rex_fs_resolve_absolute(base, absolute, sizeof(absolute), &error) == REX_OK);
    CHECK(rex_fs_name_equal(base, absolute));
    CHECK(
        snprintf(entry, sizeof(entry), "%s%srex-fs-resolve-missing", base, FS_TEST_SEPARATOR) > 0
    );
    CHECK(rex_fs_resolve_entry(entry, resolved, sizeof(resolved), &error) == REX_OK);
    CHECK(strlen(resolved) > strlen(base));
    result = rex_fs_resolve_entry(entry, short_resolved, sizeof(short_resolved), &error);
    CHECK(result == REX_ERR_IO);
    CHECK(error.reason == REX_FS_REASON_NAME_TOO_LONG);

    CHECK(rex_fs_name_equal("MiXeD", "MiXeD"));
#if defined(REX_PLATFORM_OS2)
    CHECK(rex_fs_name_equal("MiXeD", "mixed"));
#else
    CHECK(!rex_fs_name_equal("MiXeD", "mixed"));
#endif
    CHECK(rex_fs_path_overlap("root", "root/child"));
    CHECK(!rex_fs_path_overlap("root", "other"));

    CHECK(rex_fs_unlink("rex-fs-walk-core/file", &error) == REX_OK);
    CHECK(rex_fs_rmdir("rex-fs-walk-core", &error) == REX_OK);
    CHECK(rex_fs_close_dir(NULL, &error) == REX_OK);
    CHECK(error.reason == REX_FS_REASON_NONE && error.domain == REX_FS_NATIVE_NONE);
}

static void test_fs_resolve_destination_entry(void)
{
#if defined(REX_PLATFORM_OS2)
    test_case_skip("native backend has no symlink support");
#else
    static const char *fixture = "rex-fs-resolve-core";
    char directory[512];
    char target[768];
    char parent[768];
    char link[768];
    char path[1024];
    char resolved[1024];
    char expected[1024];

    CHECK(rex_fs_mkdir(fixture, 0755U, NULL) == REX_OK);
    if (rex_fs_realpath(fixture, directory, sizeof(directory), NULL) != REX_OK) {
        CHECK(0);
        return;
    }
    snprintf(parent, sizeof(parent), "%s/actual", directory);
    CHECK(rex_fs_mkdir(parent, 0755U, NULL) == REX_OK);
    snprintf(target, sizeof(target), "%s/actual/nested", directory);
    CHECK(rex_fs_mkdir(target, 0755U, NULL) == REX_OK);
    snprintf(link, sizeof(link), "%s/link", directory);
    CHECK(rex_fs_symlink("actual/nested", link, NULL) == REX_OK);
    snprintf(path, sizeof(path), "%s/link/../missing", directory);
    snprintf(expected, sizeof(expected), "%s/missing", parent);
    CHECK(rex_fs_resolve_entry(path, resolved, sizeof(resolved), NULL) == REX_OK);
    CHECK(strcmp(resolved, expected) == 0);
    snprintf(path, sizeof(path), "%s/link/missing/../leaf", directory);
    snprintf(expected, sizeof(expected), "%s/leaf", target);
    CHECK(rex_fs_resolve_entry(path, resolved, sizeof(resolved), NULL) == REX_OK);
    CHECK(strcmp(resolved, expected) == 0);
    snprintf(path, sizeof(path), "%s/missing/../link/leaf", directory);
    CHECK(rex_fs_resolve_entry(path, resolved, sizeof(resolved), NULL) == REX_OK);
    CHECK(strcmp(resolved, expected) == 0);
    CHECK(rex_fs_resolve_absolute(path, resolved, sizeof(resolved), NULL) == REX_OK);
    CHECK(strcmp(resolved, expected) == 0);
    strcpy(resolved, path);
    CHECK(rex_fs_resolve_entry(resolved, resolved, sizeof(resolved), NULL) == REX_OK);
    CHECK(strcmp(resolved, expected) == 0);
    CHECK(rex_fs_resolve_entry(link, resolved, sizeof(resolved), NULL) == REX_OK);
    CHECK(strcmp(resolved, link) == 0);
    CHECK(rex_fs_resolve_absolute("/", resolved, 2U, NULL) == REX_OK);
    CHECK(strcmp(resolved, "/") == 0);
    CHECK(rex_fs_resolve_absolute("/.", resolved, 3U, NULL) == REX_OK);
    CHECK(rex_fs_resolve_entry("/.", resolved, 3U, NULL) == REX_OK);
    CHECK(rex_fs_resolve_absolute("/a", resolved, 3U, NULL) == REX_OK);
    CHECK(strcmp(resolved, "/a") == 0);
    CHECK(rex_fs_resolve_entry("/a", resolved, 3U, NULL) == REX_OK);
    CHECK(strcmp(resolved, "/a") == 0);
    CHECK(rex_fs_resolve_entry("/a", resolved, 2U, NULL) != REX_OK);
    CHECK(rex_fs_unlink(link, NULL) == REX_OK);
    CHECK(rex_fs_rmdir(target, NULL) == REX_OK);
    CHECK(rex_fs_rmdir(parent, NULL) == REX_OK);
    CHECK(rex_fs_rmdir(directory, NULL) == REX_OK);
#endif
}

static const test_case core_cases[] = {
    {"block-pool", test_block_pool},
    {"fault-allocation", test_fault_allocation},
    {"arena", test_arena},
    {"buf-reuse", test_buf_reuse},
    {"buf-consume", test_buf_consume},
    {"buf-edges", test_buf_edges},
    {"text-builder", test_text_builder},
    {"endian-helpers", test_endian_helpers},
    {"result-names-and-error-edges", test_result_names_and_error_edges},
    {"log-level-and-fields", test_log_level_and_fields},
    {"build-version", test_build_version},
    {"stop-reason-names", test_stop_reason_names},
    {"stop-state", test_stop_state},
    {"time", test_time},
    {"sources", test_sources},
    {"source-error-paths", test_source_error_paths},
    {"source-write-edges-and-cancel", test_source_write_edges_and_cancel},
    {"config", test_config},
    {"workdir-error-bounds", test_workdir_error_bounds},
    {"fs-errors", test_fs_errors},
    {"fs-native-reason-mapping", test_fs_native_reason_mapping},
    {"fs-directory-and-path-helpers", test_fs_directory_and_path_helpers},
    {"fake-backend-contract", test_fake_backend_contract},
    {"fs-resolve-destination-entry", test_fs_resolve_destination_entry},
};

static const test_case_group core_group = {core_cases, REX_ARRAY_SIZE(core_cases)};

int main(int argc, char **argv)
{
    const test_case_group *groups[] = {&core_group};

    return test_cases_main(argc, argv, groups, REX_ARRAY_SIZE(groups));
}

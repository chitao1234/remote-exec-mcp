#include <stdio.h>
#include <string.h>

#include "rex/rex_block.h"
#include "rex/rex_build_version.h"
#include "rex/rex_config.h"
#include "rex/rex_core.h"
#include "rex/rex_port.h"
#include "rex/rex_wire.h"

static int failures;

#define CHECK(cond)                                                                  \
    do {                                                                             \
        if (!(cond)) {                                                               \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);          \
            ++failures;                                                              \
        }                                                                            \
    } while (0)

static void test_block_pool(void)
{
    rex_block_pool pool;
    rex_block *blocks[4];
    unsigned index;

    CHECK(rex_block_pool_init(&pool, 100U, 4U, NULL) == REX_OK);
    for (index = 0U; index < 4U; ++index) {
        blocks[index] = rex_block_acquire(&pool);
        CHECK(blocks[index] != NULL);
        CHECK(blocks[index] != NULL && ((rex_size)(void *)blocks[index] % 8U) == 0U);
        CHECK(blocks[index] != NULL && blocks[index]->cap == 100U);
        CHECK(blocks[index] != NULL && blocks[index]->len == 0U);
    }
    CHECK(rex_block_acquire(&pool) == NULL);
    for (index = 0U; index < 4U; ++index)
        rex_block_release(&pool, blocks[index]);
    rex_block_pool_free(&pool);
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

static void test_build_version(void)
{
    CHECK(REX_BUILD_VERSION[0] != '\0');
    CHECK(strstr(REX_BUILD_VERSION, "+c89.") != NULL);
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

static void test_fake_events(void)
{
    rex_port *port;
    rex_event event;
    rex_error err;

    CHECK(rex_port_open(&port, &err) == REX_OK);
    memset(&event, 0, sizeof(event));
    event.type = REX_EVENT_SPAWNED;
    event.token = 7U;
    CHECK(rex_port_post_event(port, &event, &err) == REX_OK);
    memset(&event, 0, sizeof(event));
    CHECK(rex_port_poll_event(port, &event) == 1);
    CHECK(event.type == REX_EVENT_SPAWNED);
    CHECK(event.token == 7U);

    memset(&event, 0, sizeof(event));
    event.type = REX_EVENT_EXIT;
    event.token = 9U;
    CHECK(rex_port_post_event(port, &event, &err) == REX_OK);
    memset(&event, 0, sizeof(event));
    CHECK(rex_port_wait_event(port, &event, 0U) == 1);
    CHECK(event.type == REX_EVENT_EXIT);
    CHECK(event.token == 9U);

    /* Fill the ring, consume part of it, then post again: the next post
       must compact the unconsumed tail instead of growing or dropping it. */
    {
        rex_u64 token;

        for (token = 0U; token < 8U; ++token) {
            memset(&event, 0, sizeof(event));
            event.token = token;
            CHECK(rex_port_post_event(port, &event, &err) == REX_OK);
        }
        for (token = 0U; token < 2U; ++token) {
            memset(&event, 0, sizeof(event));
            CHECK(rex_port_poll_event(port, &event) == 1);
            CHECK(event.token == token);
        }
        memset(&event, 0, sizeof(event));
        event.token = 8U;
        CHECK(rex_port_post_event(port, &event, &err) == REX_OK);
        for (token = 2U; token <= 8U; ++token) {
            memset(&event, 0, sizeof(event));
            CHECK(rex_port_poll_event(port, &event) == 1);
            CHECK(event.token == token);
        }
        CHECK(rex_port_poll_event(port, &event) == 0);
    }

    /* Keeping a small live tail while posting must not grow the ring. */
    {
        rex_u64 token;

        for (token = 0U; token < 3U; ++token) {
            memset(&event, 0, sizeof(event));
            event.token = token;
            CHECK(rex_port_post_event(port, &event, &err) == REX_OK);
        }
        for (token = 3U; token < 1003U; ++token) {
            memset(&event, 0, sizeof(event));
            event.token = token;
            CHECK(rex_port_post_event(port, &event, &err) == REX_OK);
            CHECK(rex_port_poll_event(port, &event) == 1);
            CHECK(event.token == token - 3U);
        }
        CHECK(rex_port_test_event_capacity(port) <= 8U);
        for (token = 1000U; token < 1003U; ++token) {
            CHECK(rex_port_poll_event(port, &event) == 1);
            CHECK(event.token == token);
        }
        CHECK(rex_port_poll_event(port, &event) == 0);
    }
    rex_port_close(port);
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

static void test_config(void)
{
    static const char *path = "c89-test-config.ini";
    rex_config config;
    rex_error err;
    FILE *file;

    rex_config_defaults(&config);
    CHECK(strcmp(config.target, "c89-daemon") == 0);
    CHECK(strcmp(config.default_shell, "") == 0);
    CHECK(strcmp(config.workdir, "") == 0);
    CHECK(config.log_level == REX_LOG_INFO);

    file = fopen(path, "w");
    CHECK(file != NULL);
    if (file == NULL)
        return;
    fprintf(file, "workdir = /peer/work\n");
    fprintf(file, "default_shell = /bin/sh\n");
    fprintf(file, "log_level = trace\n");
    fprintf(file, "broker_disconnect_ttl_seconds = 120\n");
    fprintf(file, "expected_broker_id = broker-a\n");
    fprintf(file, "allowed_brokers = broker-a, broker-b\n");
    fprintf(file, "transfer_max_archive_bytes = 1048576\n");
    fprintf(file, "transfer_max_entry_bytes = 524288\n");
    fprintf(file, "transfer_max_entries = 12345\n");
    fprintf(file, "transfer_max_path_bytes = 4096\n");
    CHECK(fclose(file) == 0);

    rex_error_clear(&err);
    CHECK(rex_config_load(&config, path, &err) == REX_OK);
    CHECK(strcmp(config.workdir, "/peer/work") == 0);
    CHECK(strcmp(config.default_shell, "/bin/sh") == 0);
    CHECK(config.log_level == REX_LOG_TRACE);
    CHECK(config.broker_disconnect_ttl_seconds == 120U);
    CHECK(strcmp(config.expected_broker_id, "broker-a") == 0);
    CHECK(strcmp(config.allowed_brokers, "broker-a, broker-b") == 0);
    CHECK(config.transfer_max_archive_bytes == 1048576U);
    CHECK(config.transfer_max_entry_bytes == 524288U);
    CHECK(config.transfer_max_entries == 12345U);
    CHECK(config.transfer_max_path_bytes == 4096U);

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
    remove(path);

    CHECK(config_load_fails("connection_mode = forward\n"));
    CHECK(config_load_fails("reverse_transport = tls\n"));
    CHECK(config_load_fails("reverse_broker_port = 0\n"));
    CHECK(config_load_fails("reverse_broker_port = 70000\n"));
    CHECK(config_load_fails("request_timeout_ms = 0\n"));
    CHECK(config_load_fails("max_open_sessions = 0\n"));
    CHECK(config_load_fails("broker_disconnect_ttl_seconds = 0\n"));
    CHECK(config_load_fails("transfer_max_entries = 0\n"));
    CHECK(config_load_fails(
        "transfer_max_archive_bytes = 1024\ntransfer_max_entry_bytes = 2048\n"
    ));
    CHECK(config_load_fails("max_envelope_bytes = 4095\n"));
    CHECK(config_load_fails("log_level = loud\n"));
    CHECK(config_load_fails("reverse_allow_insecure_http = maybe\n"));
    CHECK(!config_load_fails("unknown_key = value\n"));
}

int main(void)
{
    test_block_pool();
    test_arena();
    test_buf_reuse();
    test_buf_consume();
    test_build_version();
    test_stop_reason_names();
    test_fake_events();
    test_config();
    if (failures != 0) {
        fprintf(stderr, "%d core test failure(s)\n", failures);
        return 1;
    }
    printf("core tests passed\n");
    return 0;
}

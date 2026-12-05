#include "rex/rex_block.h"
#include "rex/rex_log.h"

#include <stdlib.h>
#include <string.h>

#if defined(REX_PORT_TEST)
static int block_test_fail_alloc;

void rex_block_pool_test_fail_alloc(int enabled)
{
    block_test_fail_alloc = enabled;
}
#endif

static void block_log_failure(const char *operation)
{
    rex_log_line log;

    rex_log_begin(&log, REX_LOG_WARN, "block", "mutex operation failed");
    rex_log_str(&log, "operation", operation);
    rex_log_flush(&log);
}

rex_result
rex_block_pool_init(rex_block_pool *pool, rex_size block_size, rex_u32 count, rex_error *err)
{
    rex_size align;
    rex_size stride;
    rex_size total;
    rex_u32 i;

    if (pool == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "block pool is null");
        return REX_ERR_INVALID;
    }
    memset(pool, 0, sizeof(*pool));
    if (block_size == 0U || count == 0U) {
        rex_error_set(err, REX_ERR_INVALID, "invalid block pool size");
        return REX_ERR_INVALID;
    }
    align = 8U;
    stride = sizeof(rex_block) + block_size - 1U;
    if (stride < block_size) {
        rex_error_set(err, REX_ERR_NOMEM, "block stride overflow");
        return REX_ERR_NOMEM;
    }
    if (stride > REX_SIZE_MAX - (align - 1U)) {
        rex_error_set(err, REX_ERR_NOMEM, "block stride overflow");
        return REX_ERR_NOMEM;
    }
    stride = (stride + align - 1U) & ~(align - 1U);
    if ((rex_size)count > REX_SIZE_MAX / stride) {
        rex_error_set(err, REX_ERR_NOMEM, "block pool size overflow");
        return REX_ERR_NOMEM;
    }
    total = stride * (rex_size)count;
    if (total > REX_SIZE_MAX - (align - 1U)) {
        rex_error_set(err, REX_ERR_NOMEM, "block pool size overflow");
        return REX_ERR_NOMEM;
    }
    {
        rex_result result = rex_mutex_init(&pool->mutex, err);
        if (result != REX_OK) {
            memset(pool, 0, sizeof(*pool));
            return result;
        }
    }
#if defined(REX_PORT_TEST)
    if (block_test_fail_alloc) {
        rex_mutex_destroy(pool->mutex);
        memset(pool, 0, sizeof(*pool));
        rex_error_set(err, REX_ERR_NOMEM, "block pool allocation failed");
        return REX_ERR_NOMEM;
    }
#endif
    pool->memory = (rex_u8 *)malloc(total + (align - 1U));
    if (pool->memory == NULL) {
        rex_mutex_destroy(pool->mutex);
        memset(pool, 0, sizeof(*pool));
        rex_error_set(err, REX_ERR_NOMEM, "block pool allocation failed");
        return REX_ERR_NOMEM;
    }
    pool->stride = stride;
    pool->count = count;
    {
        rex_u8 *base =
            (rex_u8 *)(void *)(((rex_size)(void *)pool->memory + (align - 1U)) & ~(align - 1U));
        for (i = 0U; i < count; ++i) {
            rex_block *block = (rex_block *)(void *)(base + (rex_size)i * stride);
            block->next = pool->free_list;
            block->len = 0U;
            block->cap = block_size;
            pool->free_list = block;
        }
    }
    return REX_OK;
}

void rex_block_pool_free(rex_block_pool *pool)
{
    if (pool == NULL)
        return;
    free(pool->memory);
    if (pool->mutex != NULL)
        rex_mutex_destroy(pool->mutex);
    memset(pool, 0, sizeof(*pool));
}

rex_block *rex_block_acquire(rex_block_pool *pool)
{
    rex_block *block;

    if (pool == NULL)
        return NULL;
    if (rex_mutex_lock(pool->mutex) != REX_OK) {
        block_log_failure("acquire lock");
        return NULL;
    }
    block = pool->free_list;
    if (block != NULL) {
        pool->free_list = block->next;
        block->next = NULL;
        block->len = 0U;
    }
    if (rex_mutex_unlock(pool->mutex) != REX_OK) {
        block_log_failure("acquire unlock");
        return NULL;
    }
    return block;
}

void rex_block_release(rex_block_pool *pool, rex_block *block)
{
    if (pool == NULL || block == NULL)
        return;
    if (rex_mutex_lock(pool->mutex) != REX_OK) {
        block_log_failure("release lock");
        return;
    }
    block->len = 0U;
    block->next = pool->free_list;
    pool->free_list = block;
    if (rex_mutex_unlock(pool->mutex) != REX_OK)
        block_log_failure("release unlock");
}

rex_u8 *rex_block_data(rex_block *block)
{
    if (block == NULL)
        return NULL;
    return block->data;
}

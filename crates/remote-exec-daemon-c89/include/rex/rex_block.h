#ifndef REX_BLOCK_H
#define REX_BLOCK_H

#include "rex/rex_error.h"
#include "rex/rex_mutex.h"

typedef struct rex_block rex_block;

struct rex_block {
    rex_block *next;
    rex_size len;
    rex_size cap;
    rex_u8 data[1];
};

typedef struct {
    rex_u8 *memory;
    rex_size stride;
    rex_u32 count;
    rex_block *free_list;
    rex_mutex *mutex;
} rex_block_pool;

rex_result
rex_block_pool_init(rex_block_pool *pool, rex_size block_size, rex_u32 count, rex_error *err);
void rex_block_pool_free(rex_block_pool *pool);
rex_block *rex_block_acquire(rex_block_pool *pool);
void rex_block_release(rex_block_pool *pool, rex_block *block);
rex_u8 *rex_block_data(rex_block *block);

#if defined(REX_PORT_TEST)
void rex_block_pool_test_fail_alloc(int enabled);
#endif

#endif

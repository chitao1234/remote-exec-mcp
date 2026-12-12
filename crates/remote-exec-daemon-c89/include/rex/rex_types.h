#ifndef REX_TYPES_H
#define REX_TYPES_H

#include <stddef.h>

#include "rex/rex_platform.h"

typedef unsigned char rex_u8;
typedef unsigned short rex_u16;
typedef unsigned int rex_u32;
typedef signed int rex_i32;
typedef size_t rex_size;

#if defined(__WATCOMC__)
typedef unsigned __int64 rex_u64;
typedef signed __int64 rex_i64;
#else
typedef unsigned long long rex_u64;
typedef signed long long rex_i64;
#endif

typedef int rex_bool;

#define REX_TRUE 1
#define REX_FALSE 0

#define REX_U64_C(x) ((rex_u64)(x##ULL))
#define REX_UNUSED(x) ((void)(x))
#define REX_ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))

/* Header-local helpers: static inline where the compiler supports it. */
#if defined(__WATCOMC__) || defined(__GNUC__) || defined(__clang__) || defined(_MSC_VER)
#define REX_INLINE static __inline
#else
#define REX_INLINE static
#endif
#define REX_SIZE_MAX ((rex_size) - 1)
#define REX_MIN(a, b) ((a) < (b) ? (a) : (b))
#define REX_MAX(a, b) ((a) > (b) ? (a) : (b))

/* File-scope assertion: expands to a typedef that fails on a zero length. */
#define REX_STATIC_ASSERT(cond, name) typedef char rex_static_assert_##name[(cond) ? 1 : -1]

#endif

#include "rex/rex_encoding.h"
#include "rex/rex_encoding_test.h"
#include "rex/rex_log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define INCL_DOS
#define INCL_DOSERRORS
#include <os2.h>
#include <types.h>
#define _ULS_CALLCONV_
#define CALLCONV _System
#include <uconv.h>

#define REX_CP_UTF8 1208UL
#define REX_PLAN_MAX_CODEPAGES 32U
#define REX_POOL_PER_CODEPAGE 8U
#define REX_POOL_TOTAL 32U

static void log_uconv_failure(const char *operation, APIRET rc)
{
    rex_log_line log;

    rex_log_begin(&log, REX_LOG_WARN, "encoding", operation);
    rex_log_apiret(&log, (unsigned long)rc);
    rex_log_flush(&log);
}

static void free_uconv_object(UconvObject object)
{
    APIRET rc;

    if (object == NULL)
        return;
    rc = UniFreeUconvObject(object);
    if (rc != NO_ERROR)
        log_uconv_failure("UniFreeUconvObject failed", rc);
}

typedef struct {
    ULONG *fallbacks;
    unsigned fallback_count;
    ULONG primary;
    int primary_utf8;
} rex_encoding_plan;

typedef struct {
    UconvObject object;
    int poolable;
} rex_encoding_object;

typedef struct rex_pool_entry {
    struct rex_pool_entry *next;
    ULONG codepage;
    UconvObject object;
    int poolable;
} rex_pool_entry;

struct rex_encoding {
    const rex_encoding_plan *plan;
    rex_encoding_object primary;
    rex_encoding_object *fallbacks;
    unsigned prepared;
    int identity;
    int utf8_fallback;
};

static rex_encoding_plan *encoding_plan;
static rex_pool_entry *pool_free;
static unsigned pool_free_count;
static HMTX pool_mutex;
static int pool_mutex_ready;

#if defined(REX_OS2_ENCODING_TEST)
static ULONG test_codepages[REX_PLAN_MAX_CODEPAGES];
static unsigned test_codepage_count;
static int test_codepages_set;
static int test_fail_query;
static int test_fail_plan_alloc;

void rex_encoding_test_set_codepages(const unsigned long *codepages, unsigned count)
{
    unsigned index;

    if (codepages == NULL)
        count = 0U;
    if (count > REX_PLAN_MAX_CODEPAGES)
        count = REX_PLAN_MAX_CODEPAGES;
    test_codepage_count = count;
    test_codepages_set = codepages != NULL;
    for (index = 0U; index < count; ++index)
        test_codepages[index] = (ULONG)codepages[index];
}

void rex_encoding_test_fail_query(int enabled)
{
    test_fail_query = enabled;
}

void rex_encoding_test_fail_plan_alloc(int stage)
{
    test_fail_plan_alloc = stage;
}

void rex_encoding_test_reset_plan(void)
{
    if (encoding_plan != NULL) {
        free(encoding_plan->fallbacks);
        free(encoding_plan);
        encoding_plan = NULL;
    }
}

unsigned long rex_encoding_test_primary_codepage(void)
{
    return encoding_plan != NULL ? (unsigned long)encoding_plan->primary : 0UL;
}

unsigned rex_encoding_test_fallback_count(void)
{
    return encoding_plan != NULL ? encoding_plan->fallback_count : 0U;
}

unsigned long rex_encoding_test_fallback_codepage(unsigned index)
{
    if (encoding_plan == NULL || index >= encoding_plan->fallback_count)
        return 0UL;
    return (unsigned long)encoding_plan->fallbacks[index];
}
#endif

static rex_bool all_ascii(const rex_u8 *data, rex_size len)
{
    rex_size index;

    for (index = 0U; index < len; ++index) {
        if (data[index] >= 0x80U)
            return REX_FALSE;
    }
    return REX_TRUE;
}

static rex_result append_utf8_codepoint(rex_buf *out, rex_u32 value)
{
    rex_u8 bytes[4];
    rex_size length;

    if (value <= 0x7FU) {
        bytes[0] = (rex_u8)value;
        length = 1U;
    } else if (value <= 0x7FFU) {
        bytes[0] = (rex_u8)(0xC0U | (value >> 6U));
        bytes[1] = (rex_u8)(0x80U | (value & 0x3FU));
        length = 2U;
    } else if (value <= 0xFFFFU) {
        bytes[0] = (rex_u8)(0xE0U | (value >> 12U));
        bytes[1] = (rex_u8)(0x80U | ((value >> 6U) & 0x3FU));
        bytes[2] = (rex_u8)(0x80U | (value & 0x3FU));
        length = 3U;
    } else if (value <= 0x10FFFFU) {
        bytes[0] = (rex_u8)(0xF0U | (value >> 18U));
        bytes[1] = (rex_u8)(0x80U | ((value >> 12U) & 0x3FU));
        bytes[2] = (rex_u8)(0x80U | ((value >> 6U) & 0x3FU));
        bytes[3] = (rex_u8)(0x80U | (value & 0x3FU));
        length = 4U;
    } else {
        bytes[0] = 0xEFU;
        bytes[1] = 0xBFU;
        bytes[2] = 0xBDU;
        length = 3U;
    }
    return rex_buf_append(out, bytes, length, NULL);
}

static rex_result append_ucs(rex_buf *out, const UniChar *text, size_t count)
{
    size_t index;

    for (index = 0U; index < count; ++index) {
        rex_u32 value = (rex_u32)text[index];
        if (value >= 0xD800U && value <= 0xDBFFU) {
            if (index + 1U < count && text[index + 1U] >= 0xDC00U && text[index + 1U] <= 0xDFFFU) {
                value =
                    0x10000U + (((value - 0xD800U) << 10U) | ((rex_u32)text[index + 1U] - 0xDC00U));
                ++index;
            } else {
                value = 0xFFFDU;
            }
        } else if (value >= 0xDC00U && value <= 0xDFFFU) {
            value = 0xFFFDU;
        }
        if (append_utf8_codepoint(out, value) != REX_OK)
            return REX_ERR_NOMEM;
    }
    return REX_OK;
}

static void codepage_name(ULONG codepage, UniChar *name)
{
    char text[24];
    int length;
    int index;

    length = snprintf(text, sizeof(text), "IBM-%lu", (unsigned long)codepage);
    if (length < 0)
        length = 0;
    if (length >= (int)sizeof(text))
        length = (int)sizeof(text) - 1;
    for (index = 0; index < length; ++index)
        name[index] = (UniChar)(unsigned char)text[index];
    name[length] = 0U;
}

static int poolable_esid(unsigned short esid)
{
    switch (esid) {
    case ESID_sbcs_data:
    case ESID_sbcs_pc:
    case ESID_sbcs_ebcdic:
    case ESID_sbcs_iso:
    case ESID_sbcs_windows:
    case ESID_sbcs_alt:
    case ESID_dbcs_data:
    case ESID_dbcs_pc:
    case ESID_dbcs_ebcdic:
    case ESID_utf_8:
        return 1;
    default:
        return 0;
    }
}

static UconvObject create_conversion_object(ULONG codepage, int *poolable)
{
    UconvObject object = NULL;
    UniChar name[24];
    uconv_attribute_t attributes;
    char first[256];
    char other[256];
    udcrange_t ranges[32];

    *poolable = 0;
    codepage_name(codepage, name);
    if (UniCreateUconvObject(name, &object) != ULS_SUCCESS)
        return NULL;
    memset(&attributes, 0, sizeof(attributes));
    memset(first, 0, sizeof(first));
    memset(other, 0, sizeof(other));
    memset(ranges, 0, sizeof(ranges));
    if (UniQueryUconvObject(object, &attributes, (size_t)sizeof(attributes), first, other, ranges)
        == ULS_SUCCESS) {
        *poolable = poolable_esid(attributes.esid);
        attributes.version = 0U;
        attributes.options = 0;
        if (UniSetUconvObject(object, &attributes) != ULS_SUCCESS) {
            free_uconv_object(object);
            return NULL;
        }
    }
    return object;
}

static UconvObject pool_take(ULONG codepage, int *poolable)
{
    rex_pool_entry *entry;
    rex_pool_entry **link;
    UconvObject object;
    APIRET release_rc;

    *poolable = 0;
    if (pool_mutex_ready && DosRequestMutexSem(pool_mutex, SEM_INDEFINITE_WAIT) == NO_ERROR) {
        link = &pool_free;
        while (*link != NULL) {
            entry = *link;
            if (entry->codepage == codepage) {
                *link = entry->next;
                --pool_free_count;
                object = entry->object;
                *poolable = entry->poolable;
                release_rc = DosReleaseMutexSem(pool_mutex);
                if (release_rc != NO_ERROR) {
                    pool_mutex_ready = 0;
                    log_uconv_failure("DosReleaseMutexSem failed", release_rc);
                }
                free(entry);
                return object;
            }
            link = &entry->next;
        }
        release_rc = DosReleaseMutexSem(pool_mutex);
        if (release_rc != NO_ERROR) {
            pool_mutex_ready = 0;
            log_uconv_failure("DosReleaseMutexSem failed", release_rc);
        }
    }
    return create_conversion_object(codepage, poolable);
}

static void pool_put(ULONG codepage, UconvObject object, int poolable)
{
    rex_pool_entry *entry;
    unsigned per_codepage = 0U;
    int keep = 0;
    APIRET request_rc;
    APIRET release_rc;

    if (object == NULL)
        return;
    if (!poolable || !pool_mutex_ready) {
        free_uconv_object(object);
        return;
    }
    request_rc = DosRequestMutexSem(pool_mutex, SEM_INDEFINITE_WAIT);
    if (request_rc != NO_ERROR) {
        log_uconv_failure("DosRequestMutexSem failed", request_rc);
        free_uconv_object(object);
        return;
    }
    if (pool_free_count < REX_POOL_TOTAL) {
        for (entry = pool_free; entry != NULL; entry = entry->next) {
            if (entry->codepage == codepage)
                ++per_codepage;
        }
        if (per_codepage < REX_POOL_PER_CODEPAGE) {
            entry = (rex_pool_entry *)malloc(sizeof(*entry));
            if (entry != NULL) {
                entry->next = pool_free;
                entry->codepage = codepage;
                entry->object = object;
                entry->poolable = poolable;
                pool_free = entry;
                ++pool_free_count;
                keep = 1;
            }
        }
    }
    release_rc = DosReleaseMutexSem(pool_mutex);
    if (release_rc != NO_ERROR) {
        pool_mutex_ready = 0;
        log_uconv_failure("DosReleaseMutexSem failed", release_rc);
    }
    if (!keep)
        free_uconv_object(object);
}

static ULONG *query_codepages(ULONG *count)
{
    ULONG capacity = 4UL;
    ULONG *list;

#if defined(REX_OS2_ENCODING_TEST)
    if (test_fail_query) {
        *count = 0UL;
        return NULL;
    }
    if (test_codepages_set) {
        list = NULL;

        if (test_codepage_count != 0U) {
            list = (ULONG *)malloc((rex_size)test_codepage_count * sizeof(ULONG));
            if (list != NULL)
                memcpy(list, test_codepages, (rex_size)test_codepage_count * sizeof(ULONG));
        }
        *count = list != NULL ? (ULONG)test_codepage_count : 0UL;
        return list;
    }
#endif
    list = (ULONG *)malloc(capacity * sizeof(ULONG));

    if (list == NULL) {
        *count = 0UL;
        return NULL;
    }
    for (;;) {
        ULONG returned = capacity * (ULONG)sizeof(ULONG);
        APIRET rc;
        memset(list, 0, capacity * sizeof(ULONG));
        rc = DosQueryCp(capacity * (ULONG)sizeof(ULONG), list, &returned);
        if (rc == NO_ERROR) {
            *count = returned / (ULONG)sizeof(ULONG);
            if (*count > capacity)
                *count = capacity;
            return list;
        }
        if (rc == ERROR_CPLIST_TOO_SMALL) {
            ULONG needed = returned / (ULONG)sizeof(ULONG);
            ULONG *grown;
            if (needed > capacity)
                capacity = needed;
            else
                capacity *= 2UL;
            if (capacity > REX_PLAN_MAX_CODEPAGES)
                capacity = REX_PLAN_MAX_CODEPAGES;
            if (capacity >= REX_PLAN_MAX_CODEPAGES && needed > REX_PLAN_MAX_CODEPAGES) {
                /* The system returned more entries than the local cap; do
                   not return an incomplete list as if it were complete. */
                free(list);
                *count = 0UL;
                return NULL;
            }
            grown = (ULONG *)realloc(list, capacity * sizeof(ULONG));
            if (grown == NULL) {
                free(list);
                *count = 0UL;
                return NULL;
            }
            list = grown;
            continue;
        }
        free(list);
        *count = 0UL;
        return NULL;
    }
}

static int ensure_plan(rex_error *err)
{
    ULONG *codepages;
    ULONG count = 0UL;
    ULONG index;
    ULONG primary = 850UL;
    rex_encoding_plan *plan;
    unsigned fallback_count = 0U;
    unsigned fallback_index;

    if (encoding_plan != NULL)
        return 1;
    if (!pool_mutex_ready) {
        APIRET rc = DosCreateMutexSem(NULL, &pool_mutex, 0UL, FALSE);
        pool_mutex_ready = (rc == NO_ERROR);
    }
    codepages = query_codepages(&count);
    if (codepages != NULL && count != 0UL)
        primary = codepages[0];
#if defined(REX_OS2_ENCODING_TEST)
    if (test_fail_plan_alloc == 1) {
        test_fail_plan_alloc = 0;
        plan = NULL;
    } else
#endif
        plan = (rex_encoding_plan *)calloc(1U, sizeof(*plan));
    if (plan == NULL) {
        free(codepages);
        rex_error_set(err, REX_ERR_NOMEM, "encoding plan allocation failed");
        return 0;
    }
    plan->primary = primary;
    plan->primary_utf8 = (primary == REX_CP_UTF8) ? 1 : 0;
    if (count > 1UL) {
#if defined(REX_OS2_ENCODING_TEST)
        if (test_fail_plan_alloc == 2) {
            test_fail_plan_alloc = 0;
            plan->fallbacks = NULL;
        } else
#endif
            plan->fallbacks = (ULONG *)calloc((rex_size)(count - 1UL), sizeof(ULONG));
        if (plan->fallbacks == NULL) {
            free(codepages);
            free(plan);
            rex_error_set(err, REX_ERR_NOMEM, "encoding plan allocation failed");
            return 0;
        }
    }
    for (index = 1UL; index < count; ++index) {
        ULONG candidate = codepages[index];
        int duplicate = 0;
        if (candidate == 0UL || candidate == primary)
            continue;
        for (fallback_index = 0U; fallback_index < fallback_count; ++fallback_index) {
            if (plan->fallbacks[fallback_index] == candidate) {
                duplicate = 1;
                break;
            }
        }
        if (!duplicate)
            plan->fallbacks[fallback_count++] = candidate;
    }
    plan->fallback_count = fallback_count;
    free(codepages);
    encoding_plan = plan;
    return 1;
}

static void prepare_encoding(rex_encoding *encoding)
{
    if (encoding->prepared)
        return;
    encoding->prepared = 1U;
    if (encoding->identity)
        return;
    encoding->primary.object = pool_take(encoding->plan->primary, &encoding->primary.poolable);
}

typedef enum {
    REX_CONVERT_OK = 0,
    REX_CONVERT_INCOMPLETE,
    REX_CONVERT_FAILED
} rex_convert_status;

/* UCONV allocates conversion state on the caller stack; keep a single
   conversion well below the observed overflow point.  A partial sequence
   stuck at the end of a block is at most a few bytes, not a whole block. */
#define REX_CONVERT_MAX_INPUT (64U * 1024U)
#define REX_CONVERT_MAX_CARRY 16U

static rex_convert_status convert_with_object(
    UconvObject object,
    const rex_u8 *data,
    rex_size len,
    rex_buf *out,
    rex_bool allow_partial,
    rex_size *consumed
)
{
    UniChar *ucs;
    UniChar *ucs_out;
    void *input;
    size_t capacity;
    size_t inbytes;
    size_t outchars;
    size_t substitutions = 0U;
    int rc;

    *consumed = 0U;
    if (len > REX_CONVERT_MAX_INPUT)
        return REX_CONVERT_FAILED;
    capacity = len + 1U;
    ucs = (UniChar *)malloc(capacity * sizeof(UniChar));
    if (ucs == NULL)
        return REX_CONVERT_FAILED;
    input = (void *)data;
    inbytes = len;
    ucs_out = ucs;
    outchars = capacity;
    rc = UniUconvToUcs(object, &input, &inbytes, &ucs_out, &outchars, &substitutions);
    {
        size_t written = capacity - outchars;
        if (rc == ULS_SUCCESS && substitutions == 0U) {
            if (append_ucs(out, ucs, written) != REX_OK) {
                free(ucs);
                return REX_CONVERT_FAILED;
            }
            *consumed = len;
            free(ucs);
            return REX_CONVERT_OK;
        }
        if (rc == UCONV_EINVAL && allow_partial) {
            /* UCONV reports the number of unconsumed input bytes in
               inbytes, not the number consumed. */
            size_t tail = (inbytes <= len) ? inbytes : len;

            /* No progress, or a tail larger than a real partial sequence,
               must not enter the carry: retry through the sanitizer. */
            if (tail == 0U || tail > REX_CONVERT_MAX_CARRY) {
                free(ucs);
                return REX_CONVERT_FAILED;
            }
            if (append_ucs(out, ucs, written) != REX_OK) {
                free(ucs);
                return REX_CONVERT_FAILED;
            }
            *consumed = len - tail;
            free(ucs);
            return REX_CONVERT_INCOMPLETE;
        }
    }
    free(ucs);
    return REX_CONVERT_FAILED;
}

static rex_result
sanitize_utf8(const rex_u8 *data, rex_size len, rex_buf *carry, rex_buf *out, rex_bool flush)
{
    rex_size offset = 0U;

    while (offset < len) {
        rex_u8 first = data[offset];
        rex_size length = 0U;
        rex_size index;
        rex_bool valid = REX_TRUE;

        if (first < 0x80U) {
            if (rex_buf_append_u8(out, first, NULL) != REX_OK)
                return REX_ERR_NOMEM;
            ++offset;
            continue;
        }
        if (first >= 0xC2U && first <= 0xDFU)
            length = 2U;
        else if (first >= 0xE0U && first <= 0xEFU)
            length = 3U;
        else if (first >= 0xF0U && first <= 0xF4U)
            length = 4U;
        else {
            if (append_utf8_codepoint(out, 0xFFFDU) != REX_OK)
                return REX_ERR_NOMEM;
            ++offset;
            continue;
        }
        if (len - offset < length) {
            if (!flush) {
                if (rex_buf_append(carry, data + offset, len - offset, NULL) != REX_OK)
                    return REX_ERR_NOMEM;
                return REX_OK;
            }
            if (append_utf8_codepoint(out, 0xFFFDU) != REX_OK)
                return REX_ERR_NOMEM;
            return REX_OK;
        }
        for (index = 1U; index < length; ++index) {
            if ((data[offset + index] & 0xC0U) != 0x80U)
                valid = REX_FALSE;
        }
        if (length == 3U) {
            if (first == 0xE0U && data[offset + 1U] < 0xA0U)
                valid = REX_FALSE;
            if (first == 0xEDU && data[offset + 1U] >= 0xA0U)
                valid = REX_FALSE;
        } else if (length == 4U) {
            if (first == 0xF0U && data[offset + 1U] < 0x90U)
                valid = REX_FALSE;
            if (first == 0xF4U && data[offset + 1U] > 0x8FU)
                valid = REX_FALSE;
        }
        if (!valid) {
            if (append_utf8_codepoint(out, 0xFFFDU) != REX_OK)
                return REX_ERR_NOMEM;
            ++offset;
            continue;
        }
        if (rex_buf_append(out, data + offset, length, NULL) != REX_OK)
            return REX_ERR_NOMEM;
        offset += length;
    }
    return REX_OK;
}

static rex_result
sanitize_utf8_stream(const rex_u8 *data, rex_size len, rex_buf *carry, rex_buf *out, rex_bool flush)
{
    rex_buf raw;
    rex_result result;

    if (carry->len == 0U)
        return sanitize_utf8(data, len, carry, out, flush);
    rex_buf_init(&raw);
    result = rex_buf_append(&raw, carry->data, carry->len, NULL);
    rex_buf_clear(carry);
    if (result == REX_OK)
        result = rex_buf_append(&raw, data, len, NULL);
    if (result == REX_OK)
        result = sanitize_utf8(raw.data, raw.len, carry, out, flush);
    rex_buf_free(&raw);
    return result;
}

static rex_result fallback_utf8(
    rex_encoding *encoding,
    const rex_u8 *data,
    rex_size len,
    rex_buf *carry,
    rex_buf *out,
    rex_bool flush,
    rex_bool *used_fallback
)
{
    encoding->utf8_fallback = 1;
    if (used_fallback != NULL)
        *used_fallback = REX_TRUE;
    return sanitize_utf8_stream(data, len, carry, out, flush);
}

rex_result rex_encoding_create(rex_encoding **out, rex_error *err)
{
    rex_encoding *encoding;

    if (out == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid encoding output");
        return REX_ERR_INVALID;
    }
    *out = NULL;
    if (!ensure_plan(err))
        return REX_ERR_NOMEM;
    encoding = (rex_encoding *)calloc(1U, sizeof(*encoding));
    if (encoding == NULL) {
        rex_error_set(err, REX_ERR_NOMEM, "encoding allocation failed");
        return REX_ERR_NOMEM;
    }
    encoding->plan = encoding_plan;
    encoding->identity = encoding_plan->primary_utf8;
    if (encoding_plan->fallback_count != 0U) {
        encoding->fallbacks = (rex_encoding_object *)
            calloc(encoding_plan->fallback_count, sizeof(rex_encoding_object));
    }
    *out = encoding;
    return REX_OK;
}

void rex_encoding_destroy(rex_encoding *encoding)
{
    unsigned index;

    if (encoding == NULL)
        return;
    if (encoding->primary.object != NULL) {
        pool_put(encoding->plan->primary, encoding->primary.object, encoding->primary.poolable);
    }
    for (index = 0U; index < encoding->plan->fallback_count; ++index) {
        if (encoding->fallbacks != NULL && encoding->fallbacks[index].object != NULL) {
            pool_put(
                encoding->plan->fallbacks[index],
                encoding->fallbacks[index].object,
                encoding->fallbacks[index].poolable
            );
        }
    }
    free(encoding->fallbacks);
    free(encoding);
}

rex_bool rex_encoding_is_identity(const rex_encoding *encoding)
{
    return (encoding != NULL && encoding->identity) ? REX_TRUE : REX_FALSE;
}

rex_result rex_encoding_output(
    rex_encoding *encoding,
    const void *data,
    rex_size len,
    rex_buf *carry,
    rex_buf *out,
    rex_bool flush,
    rex_bool *used_fallback,
    rex_error *err
)
{
    const rex_u8 *bytes = (const rex_u8 *)data;
    rex_buf raw;
    rex_result result;
    rex_size consumed = 0U;
    unsigned index;

    if (used_fallback != NULL)
        *used_fallback = REX_FALSE;
    if (encoding == NULL || carry == NULL || out == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid encoding request");
        return REX_ERR_INVALID;
    }
    if (encoding->identity)
        return sanitize_utf8_stream(bytes, len, carry, out, flush);
    if (encoding->utf8_fallback)
        return fallback_utf8(encoding, bytes, len, carry, out, flush, used_fallback);
    if (carry->len == 0U && all_ascii(bytes, len))
        return rex_buf_append(out, data, len, err);

    prepare_encoding(encoding);
    if (encoding->utf8_fallback)
        return fallback_utf8(encoding, bytes, len, carry, out, flush, used_fallback);

    rex_buf_init(&raw);
    result = rex_buf_append(&raw, carry->data, carry->len, err);
    rex_buf_clear(carry);
    if (result == REX_OK)
        result = rex_buf_append(&raw, data, len, err);
    if (result != REX_OK) {
        rex_buf_free(&raw);
        return result;
    }
    if (raw.len == 0U) {
        rex_buf_free(&raw);
        return REX_OK;
    }

    if (encoding->primary.object != NULL) {
        rex_convert_status status = convert_with_object(
            encoding->primary.object,
            raw.data,
            raw.len,
            out,
            REX_TRUE,
            &consumed
        );
        if (status == REX_CONVERT_OK) {
            rex_buf_free(&raw);
            return REX_OK;
        }
        if (status == REX_CONVERT_INCOMPLETE) {
            if (flush) {
                result = append_utf8_codepoint(out, 0xFFFDU);
                rex_buf_free(&raw);
                return result;
            }
            if (consumed > raw.len || raw.len - consumed > REX_CONVERT_MAX_CARRY) {
                /* Never let a stuck conversion turn the carry into an
                   unbounded copy of the input. */
                result =
                    fallback_utf8(encoding, raw.data, raw.len, carry, out, flush, used_fallback);
                rex_buf_free(&raw);
                return result;
            }
            result = rex_buf_append(carry, raw.data + consumed, raw.len - consumed, err);
            rex_buf_free(&raw);
            return result;
        }
    }

    for (index = 0U; index < encoding->plan->fallback_count; ++index) {
        ULONG codepage = encoding->plan->fallbacks[index];
        rex_encoding_object *fallback;
        rex_buf fallback_output;
        rex_convert_status status;

        if (codepage == REX_CP_UTF8)
            break;
        if (encoding->fallbacks == NULL)
            break;
        fallback = &encoding->fallbacks[index];
        if (fallback->object == NULL)
            fallback->object = pool_take(codepage, &fallback->poolable);
        if (fallback->object == NULL)
            continue;
        rex_buf_init(&fallback_output);
        status = convert_with_object(
            fallback->object,
            raw.data,
            raw.len,
            &fallback_output,
            REX_FALSE,
            &consumed
        );
        if (status == REX_CONVERT_OK) {
            result = rex_buf_append(out, fallback_output.data, fallback_output.len, err);
            if (result == REX_OK && used_fallback != NULL)
                *used_fallback = REX_TRUE;
            rex_buf_free(&fallback_output);
            rex_buf_free(&raw);
            return result;
        }
        rex_buf_free(&fallback_output);
    }

    result = fallback_utf8(encoding, raw.data, raw.len, carry, out, flush, used_fallback);
    rex_buf_free(&raw);
    return result;
}

static char *copy_input_string(const char *text)
{
    rex_size length = strlen(text);
    char *copy = (char *)malloc(length + 1U);

    if (copy == NULL)
        return NULL;
    memcpy(copy, text, length + 1U);
    return copy;
}

rex_result rex_encoding_input(const char *text, char **out, rex_error *err)
{
    UconvObject utf8_object = NULL;
    UconvObject target_object = NULL;
    char *result = NULL;
    UniChar *ucs = NULL;
    UniChar *ucs_input;
    UniChar *ucs_output;
    void *input;
    void *output;
    size_t bytes;
    size_t capacity;
    size_t inbytes;
    size_t inchars;
    size_t outchars;
    size_t outbytes;
    size_t written;
    size_t encoded;
    size_t substitutions = 0U;
    int utf8_poolable = 0;
    int target_poolable = 0;
    int rc;

    if (out == NULL || text == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "invalid input conversion");
        return REX_ERR_INVALID;
    }
    *out = NULL;
    if (!ensure_plan(err))
        return REX_ERR_NOMEM;
    bytes = strlen(text);
    if (encoding_plan->primary == REX_CP_UTF8 || all_ascii((const rex_u8 *)text, bytes)) {
        result = copy_input_string(text);
        if (result == NULL) {
            rex_error_set(err, REX_ERR_NOMEM, "input conversion allocation failed");
            return REX_ERR_NOMEM;
        }
        *out = result;
        return REX_OK;
    }
    utf8_object = pool_take(REX_CP_UTF8, &utf8_poolable);
    if (utf8_object == NULL) {
        rex_error_set(err, REX_ERR_UNSUPPORTED, "cannot create UTF-8 conversion");
        return REX_ERR_UNSUPPORTED;
    }
    target_object = pool_take(encoding_plan->primary, &target_poolable);
    if (target_object == NULL) {
        pool_put(REX_CP_UTF8, utf8_object, utf8_poolable);
        rex_error_set(err, REX_ERR_UNSUPPORTED, "cannot create codepage conversion");
        return REX_ERR_UNSUPPORTED;
    }

    capacity = bytes + 1U;
    ucs = (UniChar *)malloc(capacity * sizeof(UniChar));
    if (ucs == NULL) {
        pool_put(REX_CP_UTF8, utf8_object, utf8_poolable);
        pool_put(encoding_plan->primary, target_object, target_poolable);
        rex_error_set(err, REX_ERR_NOMEM, "input conversion allocation failed");
        return REX_ERR_NOMEM;
    }
    input = (void *)text;
    inbytes = bytes;
    ucs_output = ucs;
    outchars = capacity;
    rc = UniUconvToUcs(utf8_object, &input, &inbytes, &ucs_output, &outchars, &substitutions);
    written = capacity - outchars;
    if (rc != ULS_SUCCESS || inbytes != 0U || substitutions != 0U) {
        pool_put(REX_CP_UTF8, utf8_object, utf8_poolable);
        pool_put(encoding_plan->primary, target_object, target_poolable);
        free(ucs);
        rex_error_set(err, REX_ERR_INVALID, "command is not valid UTF-8");
        return REX_ERR_INVALID;
    }

    encoded = (written + 1U) * 8U + 1U;
    result = (char *)malloc(encoded);
    if (result == NULL) {
        pool_put(REX_CP_UTF8, utf8_object, utf8_poolable);
        pool_put(encoding_plan->primary, target_object, target_poolable);
        free(ucs);
        rex_error_set(err, REX_ERR_NOMEM, "input conversion allocation failed");
        return REX_ERR_NOMEM;
    }
    ucs_input = ucs;
    inchars = written;
    output = result;
    outbytes = encoded - 1U;
    substitutions = 0U;
    rc = UniUconvFromUcs(target_object, &ucs_input, &inchars, &output, &outbytes, &substitutions);
    if (rc != ULS_SUCCESS || inchars != 0U || substitutions != 0U) {
        pool_put(REX_CP_UTF8, utf8_object, utf8_poolable);
        pool_put(encoding_plan->primary, target_object, target_poolable);
        free(ucs);
        free(result);
        rex_error_set(err, REX_ERR_INVALID, "command cannot be encoded in the process codepage");
        return REX_ERR_INVALID;
    }
    result[(encoded - 1U) - outbytes] = '\0';
    pool_put(REX_CP_UTF8, utf8_object, utf8_poolable);
    pool_put(encoding_plan->primary, target_object, target_poolable);
    free(ucs);
    *out = result;
    return REX_OK;
}

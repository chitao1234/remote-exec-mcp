#include "rex/rex_random.h"
#include "rex/rex_random_test.h"
#include "native_os2_internal.h"

#include <string.h>

typedef struct {
    rex_u32 state[8];
    rex_u64 bits;
    rex_u8 buffer[64];
    rex_size used;
} sha256_ctx;

static const rex_u32 sha256_k[64] = {
    0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U, 0x3956c25bU, 0x59f111f1U, 0x923f82a4U,
    0xab1c5ed5U, 0xd807aa98U, 0x12835b01U, 0x243185beU, 0x550c7dc3U, 0x72be5d74U, 0x80deb1feU,
    0x9bdc06a7U, 0xc19bf174U, 0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU, 0x2de92c6fU,
    0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU, 0x983e5152U, 0xa831c66dU, 0xb00327c8U, 0xbf597fc7U,
    0xc6e00bf3U, 0xd5a79147U, 0x06ca6351U, 0x14292967U, 0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU,
    0x53380d13U, 0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U, 0xa2bfe8a1U, 0xa81a664bU,
    0xc24b8b70U, 0xc76c51a3U, 0xd192e819U, 0xd6990624U, 0xf40e3585U, 0x106aa070U, 0x19a4c116U,
    0x1e376c08U, 0x2748774cU, 0x34b0bcb5U, 0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU, 0x682e6ff3U,
    0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U, 0x90befffaU, 0xa4506cebU, 0xbef9a3f7U,
    0xc67178f2U
};

static rex_u32 rotr32(rex_u32 value, unsigned bits)
{
    return (value >> bits) | (value << (32U - bits));
}

static rex_u32 rotl32(rex_u32 value, unsigned bits)
{
    return (value << bits) | (value >> (32U - bits));
}

static void sha256_transform(sha256_ctx *ctx, const rex_u8 block[64])
{
    rex_u32 w[64];
    rex_u32 a, b, c, d, e, f, g, h;
    rex_u32 t1, t2, s0, s1, ch, maj;
    unsigned i;

    for (i = 0U; i < 16U; ++i) {
        w[i] = ((rex_u32)block[i * 4U] << 24U) | ((rex_u32)block[i * 4U + 1U] << 16U)
               | ((rex_u32)block[i * 4U + 2U] << 8U) | (rex_u32)block[i * 4U + 3U];
    }
    for (i = 16U; i < 64U; ++i) {
        s0 = rotr32(w[i - 15U], 7U) ^ rotr32(w[i - 15U], 18U) ^ (w[i - 15U] >> 3U);
        s1 = rotr32(w[i - 2U], 17U) ^ rotr32(w[i - 2U], 19U) ^ (w[i - 2U] >> 10U);
        w[i] = w[i - 16U] + s0 + w[i - 7U] + s1;
    }
    a = ctx->state[0];
    b = ctx->state[1];
    c = ctx->state[2];
    d = ctx->state[3];
    e = ctx->state[4];
    f = ctx->state[5];
    g = ctx->state[6];
    h = ctx->state[7];
    for (i = 0U; i < 64U; ++i) {
        s1 = rotr32(e, 6U) ^ rotr32(e, 11U) ^ rotr32(e, 25U);
        ch = (e & f) ^ ((~e) & g);
        t1 = h + s1 + ch + sha256_k[i] + w[i];
        s0 = rotr32(a, 2U) ^ rotr32(a, 13U) ^ rotr32(a, 22U);
        maj = (a & b) ^ (a & c) ^ (b & c);
        t2 = s0 + maj;
        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }
    ctx->state[0] += a;
    ctx->state[1] += b;
    ctx->state[2] += c;
    ctx->state[3] += d;
    ctx->state[4] += e;
    ctx->state[5] += f;
    ctx->state[6] += g;
    ctx->state[7] += h;
}

static void sha256_init(sha256_ctx *ctx)
{
    ctx->state[0] = 0x6a09e667U;
    ctx->state[1] = 0xbb67ae85U;
    ctx->state[2] = 0x3c6ef372U;
    ctx->state[3] = 0xa54ff53aU;
    ctx->state[4] = 0x510e527fU;
    ctx->state[5] = 0x9b05688cU;
    ctx->state[6] = 0x1f83d9abU;
    ctx->state[7] = 0x5be0cd19U;
    ctx->bits = 0U;
    ctx->used = 0U;
}

static void sha256_update(sha256_ctx *ctx, const void *data, rex_size length)
{
    const rex_u8 *bytes = (const rex_u8 *)data;

    ctx->bits += (rex_u64)length * 8U;
    while (length != 0U) {
        rex_size room = sizeof(ctx->buffer) - ctx->used;
        rex_size take = length < room ? length : room;

        memcpy(ctx->buffer + ctx->used, bytes, take);
        ctx->used += take;
        bytes += take;
        length -= take;
        if (ctx->used == sizeof(ctx->buffer)) {
            sha256_transform(ctx, ctx->buffer);
            ctx->used = 0U;
        }
    }
}

static void sha256_final(sha256_ctx *ctx, rex_u8 out[32])
{
    rex_u64 bits = ctx->bits;
    unsigned i;

    ctx->buffer[ctx->used++] = 0x80U;
    if (ctx->used > 56U) {
        while (ctx->used < 64U)
            ctx->buffer[ctx->used++] = 0U;
        sha256_transform(ctx, ctx->buffer);
        ctx->used = 0U;
    }
    while (ctx->used < 56U)
        ctx->buffer[ctx->used++] = 0U;
    for (i = 0U; i < 8U; ++i)
        ctx->buffer[56U + i] = (rex_u8)(bits >> (56U - i * 8U));
    sha256_transform(ctx, ctx->buffer);
    for (i = 0U; i < 8U; ++i) {
        out[i * 4U] = (rex_u8)(ctx->state[i] >> 24U);
        out[i * 4U + 1U] = (rex_u8)(ctx->state[i] >> 16U);
        out[i * 4U + 2U] = (rex_u8)(ctx->state[i] >> 8U);
        out[i * 4U + 3U] = (rex_u8)ctx->state[i];
    }
}

static rex_u32 load_le32(const rex_u8 *data)
{
    return (rex_u32)data[0] | ((rex_u32)data[1] << 8U) | ((rex_u32)data[2] << 16U)
           | ((rex_u32)data[3] << 24U);
}

static void store_le32(rex_u8 *out, rex_u32 value)
{
    out[0] = (rex_u8)value;
    out[1] = (rex_u8)(value >> 8U);
    out[2] = (rex_u8)(value >> 16U);
    out[3] = (rex_u8)(value >> 24U);
}

static void quarter_round(rex_u32 *x, unsigned a, unsigned b, unsigned c, unsigned d)
{
    x[a] += x[b];
    x[d] ^= x[a];
    x[d] = rotl32(x[d], 16U);
    x[c] += x[d];
    x[b] ^= x[c];
    x[b] = rotl32(x[b], 12U);
    x[a] += x[b];
    x[d] ^= x[a];
    x[d] = rotl32(x[d], 8U);
    x[c] += x[d];
    x[b] ^= x[c];
    x[b] = rotl32(x[b], 7U);
}

static void
chacha20_block(const rex_u8 key[32], const rex_u8 nonce[12], rex_u32 counter, rex_u8 out[64])
{
    rex_u32 state[16];
    rex_u32 work[16];
    unsigned i;

    state[0] = 0x61707865U;
    state[1] = 0x3320646eU;
    state[2] = 0x79622d32U;
    state[3] = 0x6b206574U;
    for (i = 0U; i < 8U; ++i)
        state[4U + i] = load_le32(key + i * 4U);
    state[12] = counter;
    for (i = 0U; i < 3U; ++i)
        state[13U + i] = load_le32(nonce + i * 4U);
    memcpy(work, state, sizeof(work));
    for (i = 0U; i < 10U; ++i) {
        quarter_round(work, 0U, 4U, 8U, 12U);
        quarter_round(work, 1U, 5U, 9U, 13U);
        quarter_round(work, 2U, 6U, 10U, 14U);
        quarter_round(work, 3U, 7U, 11U, 15U);
        quarter_round(work, 0U, 5U, 10U, 15U);
        quarter_round(work, 1U, 6U, 11U, 12U);
        quarter_round(work, 2U, 7U, 8U, 13U);
        quarter_round(work, 3U, 4U, 9U, 14U);
    }
    for (i = 0U; i < 16U; ++i)
        store_le32(out + i * 4U, work[i] + state[i]);
}

#define REX_OS2_CMD_KI_RDCNT 0x63U

typedef struct {
    ULONG ulTimeLow;
    ULONG ulTimeHigh;
    ULONG ulIdleLow;
    ULONG ulIdleHigh;
    ULONG ulBusyLow;
    ULONG ulBusyHigh;
    ULONG ulIntrLow;
    ULONG ulIntrHigh;
} rex_os2_cpuutil;

static rex_bool hash_sysinfo(sha256_ctx *hash, ULONG index)
{
    ULONG value = 0U;

    if (DosQuerySysInfo(index, index, &value, (ULONG)sizeof(value)) != NO_ERROR)
        return REX_FALSE;
    sha256_update(hash, &value, sizeof(value));
    return REX_TRUE;
}

static rex_bool gather_entropy(rex_u8 seed[32])
{
    static const rex_u8 domain[] = "c89-os2-random-v1";
    sha256_ctx hash;
    QWORD timer;
    ULONG frequency = 0U;
    PTIB tib = NULL;
    PPIB pib = NULL;
    DATETIME date;
    rex_os2_cpuutil utilization;
    const void *address;
    unsigned index;
    unsigned sources = 0U;

    sha256_init(&hash);
    sha256_update(&hash, domain, sizeof(domain) - 1U);
    for (index = 0U; index < 8U; ++index) {
        if (DosTmrQueryTime(&timer) == NO_ERROR) {
            sha256_update(&hash, &timer.ulLo, sizeof(timer.ulLo));
            sha256_update(&hash, &timer.ulHi, sizeof(timer.ulHi));
            ++sources;
        }
    }
    if (DosTmrQueryFreq(&frequency) == NO_ERROR)
        sha256_update(&hash, &frequency, sizeof(frequency));
    if (hash_sysinfo(&hash, QSV_MS_COUNT))
        ++sources;
    if (hash_sysinfo(&hash, QSV_TIME_LOW))
        ++sources;
    if (hash_sysinfo(&hash, QSV_TIME_HIGH))
        ++sources;
    if (hash_sysinfo(&hash, QSV_TOTPHYSMEM))
        ++sources;
    if (hash_sysinfo(&hash, QSV_TOTAVAILMEM))
        ++sources;
    if (hash_sysinfo(&hash, QSV_FOREGROUND_FS_SESSION))
        ++sources;
    if (hash_sysinfo(&hash, QSV_FOREGROUND_PROCESS))
        ++sources;
    if (hash_sysinfo(&hash, QSV_NUMPROCESSORS))
        ++sources;
    if (DosGetInfoBlocks(&tib, &pib) == NO_ERROR) {
        ++sources;
        sha256_update(&hash, &tib, sizeof(tib));
        sha256_update(&hash, &pib, sizeof(pib));
        if (tib != NULL) {
            sha256_update(&hash, &tib->tib_pexchain, sizeof(tib->tib_pexchain));
            sha256_update(&hash, &tib->tib_pstack, sizeof(tib->tib_pstack));
            sha256_update(&hash, &tib->tib_pstacklimit, sizeof(tib->tib_pstacklimit));
            sha256_update(&hash, &tib->tib_ptib2, sizeof(tib->tib_ptib2));
            sha256_update(&hash, &tib->tib_version, sizeof(tib->tib_version));
            sha256_update(&hash, &tib->tib_ordinal, sizeof(tib->tib_ordinal));
            if (tib->tib_ptib2 != NULL) {
                sha256_update(
                    &hash,
                    &tib->tib_ptib2->tib2_ultid,
                    sizeof(tib->tib_ptib2->tib2_ultid)
                );
                sha256_update(
                    &hash,
                    &tib->tib_ptib2->tib2_ulpri,
                    sizeof(tib->tib_ptib2->tib2_ulpri)
                );
                sha256_update(
                    &hash,
                    &tib->tib_ptib2->tib2_version,
                    sizeof(tib->tib_ptib2->tib2_version)
                );
                sha256_update(
                    &hash,
                    &tib->tib_ptib2->tib2_usMCCount,
                    sizeof(tib->tib_ptib2->tib2_usMCCount)
                );
            }
        }
        if (pib != NULL) {
            sha256_update(&hash, &pib->pib_ulpid, sizeof(pib->pib_ulpid));
            sha256_update(&hash, &pib->pib_ulppid, sizeof(pib->pib_ulppid));
            sha256_update(&hash, &pib->pib_hmte, sizeof(pib->pib_hmte));
            sha256_update(&hash, &pib->pib_pchcmd, sizeof(pib->pib_pchcmd));
            sha256_update(&hash, &pib->pib_pchenv, sizeof(pib->pib_pchenv));
            sha256_update(&hash, &pib->pib_flstatus, sizeof(pib->pib_flstatus));
            sha256_update(&hash, &pib->pib_ultype, sizeof(pib->pib_ultype));
        }
    }
    if (DosGetDateTime(&date) == NO_ERROR) {
        ++sources;
        sha256_update(&hash, &date, sizeof(date));
    }
    if (DosPerfSysCall(REX_OS2_CMD_KI_RDCNT, (ULONG)&utilization, 0UL, 0UL) == NO_ERROR) {
        ++sources;
        sha256_update(&hash, &utilization, sizeof(utilization));
    }
    address = (const void *)&address;
    sha256_update(&hash, &address, sizeof(address));
    address = (const void *)&seed;
    sha256_update(&hash, &address, sizeof(address));
    if (sources == 0U)
        return REX_FALSE;
    sha256_final(&hash, seed);
    return REX_TRUE;
}

static rex_bool drbg_ready;
static rex_u8 drbg_key[32];
static rex_u8 drbg_nonce[12];
static rex_u32 drbg_counter;

#if defined(REX_PORT_TEST)
static int random_test_fail;

void rex_random_test_fail(int enabled)
{
    random_test_fail = enabled;
}
#endif

rex_result rex_random_bytes(void *out, rex_size length, rex_error *err)
{
    rex_u8 *cursor = (rex_u8 *)out;
    rex_size remaining = length;
    rex_u8 block[64];
    rex_u8 seed[32];
    rex_bool need_seed;

    if (length == 0U)
        return REX_OK;
    if (out == NULL) {
        rex_error_set(err, REX_ERR_INVALID, "random output buffer is null");
        return REX_ERR_INVALID;
    }
#if defined(REX_PORT_TEST)
    if (random_test_fail) {
        rex_error_set(err, REX_ERR_IO, "platform random source failed");
        return REX_ERR_IO;
    }
#endif
    DosEnterCritSec();
    need_seed = !drbg_ready;
    DosExitCritSec();
    if (need_seed) {
        if (!gather_entropy(seed)) {
            rex_error_set(err, REX_ERR_IO, "OS/2 entropy sources are unavailable");
            return REX_ERR_IO;
        }
        DosEnterCritSec();
        if (!drbg_ready) {
            memcpy(drbg_key, seed, sizeof(drbg_key));
            memset(drbg_nonce, 0, sizeof(drbg_nonce));
            drbg_counter = 0U;
            drbg_ready = REX_TRUE;
        }
        DosExitCritSec();
        memset(seed, 0, sizeof(seed));
    }
    while (remaining != 0U) {
        rex_size chunk = remaining < sizeof(block) ? remaining : sizeof(block);

        DosEnterCritSec();
        chacha20_block(drbg_key, drbg_nonce, drbg_counter, block);
        ++drbg_counter;
        DosExitCritSec();
        memcpy(cursor, block, chunk);
        cursor += chunk;
        remaining -= chunk;
    }
    memset(block, 0, sizeof(block));
    return REX_OK;
}

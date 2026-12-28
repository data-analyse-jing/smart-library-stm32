#include "hmac_crypto.h"
#include <string.h>

typedef struct
{
    uint32_t state[8];
    uint64_t bitlen;
    uint8_t data[64];
    uint32_t datalen;
} sha256_ctx;

static const uint32_t s_sha256_k[64] = {
    0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U, 0x3956c25bU,
    0x59f111f1U, 0x923f82a4U, 0xab1c5ed5U, 0xd807aa98U, 0x12835b01U,
    0x243185beU, 0x550c7dc3U, 0x72be5d74U, 0x80deb1feU, 0x9bdc06a7U,
    0xc19bf174U, 0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU,
    0x2de92c6fU, 0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU, 0x983e5152U,
    0xa831c66dU, 0xb00327c8U, 0xbf597fc7U, 0xc6e00bf3U, 0xd5a79147U,
    0x06ca6351U, 0x14292967U, 0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU,
    0x53380d13U, 0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U,
    0xa2bfe8a1U, 0xa81a664bU, 0xc24b8b70U, 0xc76c51a3U, 0xd192e819U,
    0xd6990624U, 0xf40e3585U, 0x106aa070U, 0x19a4c116U, 0x1e376c08U,
    0x2748774cU, 0x34b0bcb5U, 0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU,
    0x682e6ff3U, 0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U,
    0x90befffaU, 0xa4506cebU, 0xbef9a3f7U, 0xc67178f2U};

#define ROTR32(x, n) (((x) >> (n)) | ((x) << (32U - (n))))

static void sha256_transform(sha256_ctx *ctx, const uint8_t data[64])
{
    uint32_t m[64];
    uint32_t a, b, c, d, e, f, g, h;
    uint32_t t1, t2;
    uint32_t i, j;

    for (i = 0U, j = 0U; i < 16U; i++, j += 4U)
    {
        m[i] = ((uint32_t)data[j] << 24) | ((uint32_t)data[j + 1U] << 16) |
               ((uint32_t)data[j + 2U] << 8) | (uint32_t)data[j + 3U];
    }
    for (i = 16U; i < 64U; i++)
    {
        uint32_t s0 = ROTR32(m[i - 15U], 7U) ^ ROTR32(m[i - 15U], 18U) ^
                      (m[i - 15U] >> 3U);
        uint32_t s1 = ROTR32(m[i - 2U], 17U) ^ ROTR32(m[i - 2U], 19U) ^
                      (m[i - 2U] >> 10U);
        m[i] = m[i - 16U] + s0 + m[i - 7U] + s1;
    }

    a = ctx->state[0];
    b = ctx->state[1];
    c = ctx->state[2];
    d = ctx->state[3];
    e = ctx->state[4];
    f = ctx->state[5];
    g = ctx->state[6];
    h = ctx->state[7];

    for (i = 0U; i < 64U; i++)
    {
        uint32_t S1 = ROTR32(e, 6U) ^ ROTR32(e, 11U) ^ ROTR32(e, 25U);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t S0 = ROTR32(a, 2U) ^ ROTR32(a, 13U) ^ ROTR32(a, 22U);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);

        t1 = h + S1 + ch + s_sha256_k[i] + m[i];
        t2 = S0 + maj;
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
    ctx->datalen = 0U;
    ctx->bitlen = 0U;
    ctx->state[0] = 0x6a09e667U;
    ctx->state[1] = 0xbb67ae85U;
    ctx->state[2] = 0x3c6ef372U;
    ctx->state[3] = 0xa54ff53aU;
    ctx->state[4] = 0x510e527fU;
    ctx->state[5] = 0x9b05688cU;
    ctx->state[6] = 0x1f83d9abU;
    ctx->state[7] = 0x5be0cd19U;
}

static void sha256_update(sha256_ctx *ctx, const uint8_t *data, uint32_t len)
{
    uint32_t i;

    for (i = 0U; i < len; i++)
    {
        ctx->data[ctx->datalen] = data[i];
        ctx->datalen++;
        if (ctx->datalen == 64U)
        {
            sha256_transform(ctx, ctx->data);
            ctx->bitlen += 512U;
            ctx->datalen = 0U;
        }
    }
}

static void sha256_final(sha256_ctx *ctx, uint8_t hash[32])
{
    uint32_t i;
    uint64_t total_bits;

    total_bits = ctx->bitlen + ((uint64_t)ctx->datalen * 8U);

    i = ctx->datalen;
    if (i < 56U)
    {
        ctx->data[i++] = 0x80U;
        while (i < 56U)
        {
            ctx->data[i++] = 0x00U;
        }
    }
    else
    {
        ctx->data[i++] = 0x80U;
        while (i < 64U)
        {
            ctx->data[i++] = 0x00U;
        }
        sha256_transform(ctx, ctx->data);
        (void)memset(ctx->data, 0, 56U);
    }

    for (i = 0U; i < 8U; i++)
    {
        ctx->data[63U - i] = (uint8_t)((total_bits >> (8U * i)) & 0xFFU);
    }
    sha256_transform(ctx, ctx->data);

    for (i = 0U; i < 4U; i++)
    {
        hash[i] = (uint8_t)((ctx->state[0] >> (24U - i * 8U)) & 0xFFU);
        hash[i + 4U] = (uint8_t)((ctx->state[1] >> (24U - i * 8U)) & 0xFFU);
        hash[i + 8U] = (uint8_t)((ctx->state[2] >> (24U - i * 8U)) & 0xFFU);
        hash[i + 12U] = (uint8_t)((ctx->state[3] >> (24U - i * 8U)) & 0xFFU);
        hash[i + 16U] = (uint8_t)((ctx->state[4] >> (24U - i * 8U)) & 0xFFU);
        hash[i + 20U] = (uint8_t)((ctx->state[5] >> (24U - i * 8U)) & 0xFFU);
        hash[i + 24U] = (uint8_t)((ctx->state[6] >> (24U - i * 8U)) & 0xFFU);
        hash[i + 28U] = (uint8_t)((ctx->state[7] >> (24U - i * 8U)) & 0xFFU);
    }
}

void hmac_sha256(const uint8_t *key, uint32_t key_len, const uint8_t *msg,
                 uint32_t msg_len, uint8_t out[32])
{
    uint8_t k_block[64];
    uint8_t ipad[64];
    uint8_t opad[64];
    uint8_t inner[32];
    uint32_t i;
    sha256_ctx ctx;

    (void)memset(k_block, 0, sizeof(k_block));
    if (key_len > 64U)
    {
        sha256_ctx key_ctx;
        sha256_init(&key_ctx);
        sha256_update(&key_ctx, key, key_len);
        sha256_final(&key_ctx, k_block);
    }
    else
    {
        (void)memcpy(k_block, key, key_len);
    }

    for (i = 0U; i < 64U; i++)
    {
        ipad[i] = (uint8_t)(k_block[i] ^ 0x36U);
        opad[i] = (uint8_t)(k_block[i] ^ 0x5cU);
    }

    sha256_init(&ctx);
    sha256_update(&ctx, ipad, 64U);
    sha256_update(&ctx, msg, msg_len);
    sha256_final(&ctx, inner);

    sha256_init(&ctx);
    sha256_update(&ctx, opad, 64U);
    sha256_update(&ctx, inner, 32U);
    sha256_final(&ctx, out);
}

/* 设备密钥：HMAC-SHA256(key=固定盐, msg=STM32 96 位唯一 ID)，不把主密钥写进源码。 */
static uint8_t s_dev_key[32];
#define DEVICE_SALT "lib-hmac-salt-v1"
#define STM32_UID_ADDRESS 0x1FFFF7E8UL

void hmac_crypto_init(void)
{
    const uint8_t *uid = (const uint8_t *)STM32_UID_ADDRESS;
    hmac_sha256((const uint8_t *)DEVICE_SALT,
                (uint32_t)(sizeof(DEVICE_SALT) - 1U), uid, 12U, s_dev_key);
}

void hmac_crypto_reader_tag(const char *reader_id, char out_hex[17])
{
    static const char hex[] = "0123456789abcdef";
    uint8_t digest[32];
    uint32_t i;

    if ((reader_id == 0) || (out_hex == 0))
    {
        if (out_hex != 0)
        {
            out_hex[0] = '\0';
        }
        return;
    }
    hmac_sha256(s_dev_key, 32U, (const uint8_t *)reader_id,
                (uint32_t)strlen(reader_id), digest);
    for (i = 0U; i < 8U; i++)
    {
        out_hex[i * 2U] = hex[(digest[i] >> 4) & 0x0FU];
        out_hex[i * 2U + 1U] = hex[digest[i] & 0x0FU];
    }
    out_hex[16] = '\0';
}

/* RFC 4231 Test Case 2：key="Jefe", data="what do ya want for nothing?"。 */
uint8_t hmac_crypto_selftest(void)
{
    static const uint8_t key[4] = {'J', 'e', 'f', 'e'};
    static const uint8_t msg[] = "what do ya want for nothing?";
    static const uint8_t expect[32] = {
        0x5b, 0xdc, 0xc1, 0x46, 0xbf, 0x60, 0x75, 0x4e,
        0x6a, 0x04, 0x24, 0x26, 0x08, 0x95, 0x75, 0xc7,
        0x5a, 0x00, 0x3f, 0x08, 0x9d, 0x27, 0x39, 0x83,
        0x9d, 0xec, 0x58, 0xb9, 0x64, 0xec, 0x38, 0x43};
    uint8_t out[32];

    hmac_sha256(key, 4U, msg, (uint32_t)(sizeof(msg) - 1U), out);
    return (memcmp(out, expect, 32U) == 0) ? 1U : 0U;
}
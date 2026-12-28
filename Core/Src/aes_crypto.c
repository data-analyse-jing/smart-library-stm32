#include "aes_crypto.h"
#include "hmac_crypto.h"
#include <string.h>

/* ---------------- AES-128 加密实现（只做加密，CTR 模式解密即再异或一次） ---------------- */
static const uint8_t s_sbox[256] = {
    0x63U, 0x7cU, 0x77U, 0x7bU, 0xf2U, 0x6bU, 0x6fU, 0xc5U, 0x30U, 0x01U, 0x67U, 0x2bU, 0xfeU, 0xd7U, 0xabU, 0x76U,
    0xcaU, 0x82U, 0xc9U, 0x7dU, 0xfaU, 0x59U, 0x47U, 0xf0U, 0xadU, 0xd4U, 0xa2U, 0xafU, 0x9cU, 0xa4U, 0x72U, 0xc0U,
    0xb7U, 0xfdU, 0x93U, 0x26U, 0x36U, 0x3fU, 0xf7U, 0xccU, 0x34U, 0xa5U, 0xe5U, 0xf1U, 0x71U, 0xd8U, 0x31U, 0x15U,
    0x04U, 0xc7U, 0x23U, 0xc3U, 0x18U, 0x96U, 0x05U, 0x9aU, 0x07U, 0x12U, 0x80U, 0xe2U, 0xebU, 0x27U, 0xb2U, 0x75U,
    0x09U, 0x83U, 0x2cU, 0x1aU, 0x1bU, 0x6eU, 0x5aU, 0xa0U, 0x52U, 0x3bU, 0xd6U, 0xb3U, 0x29U, 0xe3U, 0x2fU, 0x84U,
    0x53U, 0xd1U, 0x00U, 0xedU, 0x20U, 0xfcU, 0xb1U, 0x5bU, 0x6aU, 0xcbU, 0xbeU, 0x39U, 0x4aU, 0x4cU, 0x58U, 0xcfU,
    0xd0U, 0xefU, 0xaaU, 0xfbU, 0x43U, 0x4dU, 0x33U, 0x85U, 0x45U, 0xf9U, 0x02U, 0x7fU, 0x50U, 0x3cU, 0x9fU, 0xa8U,
    0x51U, 0xa3U, 0x40U, 0x8fU, 0x92U, 0x9dU, 0x38U, 0xf5U, 0xbcU, 0xb6U, 0xdaU, 0x21U, 0x10U, 0xffU, 0xf3U, 0xd2U,
    0xcdU, 0x0cU, 0x13U, 0xecU, 0x5fU, 0x97U, 0x44U, 0x17U, 0xc4U, 0xa7U, 0x7eU, 0x3dU, 0x64U, 0x5dU, 0x19U, 0x73U,
    0x60U, 0x81U, 0x4fU, 0xdcU, 0x22U, 0x2aU, 0x90U, 0x88U, 0x46U, 0xeeU, 0xb8U, 0x14U, 0xdeU, 0x5eU, 0x0bU, 0xdbU,
    0xe0U, 0x32U, 0x3aU, 0x0aU, 0x49U, 0x06U, 0x24U, 0x5cU, 0xc2U, 0xd3U, 0xacU, 0x62U, 0x91U, 0x95U, 0xe4U, 0x79U,
    0xe7U, 0xc8U, 0x37U, 0x6dU, 0x8dU, 0xd5U, 0x4eU, 0xa9U, 0x6cU, 0x56U, 0xf4U, 0xeaU, 0x65U, 0x7aU, 0xaeU, 0x08U,
    0xbaU, 0x78U, 0x25U, 0x2eU, 0x1cU, 0xa6U, 0xb4U, 0xc6U, 0xe8U, 0xddU, 0x74U, 0x1fU, 0x4bU, 0xbdU, 0x8bU, 0x8aU,
    0x70U, 0x3eU, 0xb5U, 0x66U, 0x48U, 0x03U, 0xf6U, 0x0eU, 0x61U, 0x35U, 0x57U, 0xb9U, 0x86U, 0xc1U, 0x1dU, 0x9eU,
    0xe1U, 0xf8U, 0x98U, 0x11U, 0x69U, 0xd9U, 0x8eU, 0x94U, 0x9bU, 0x1eU, 0x87U, 0xe9U, 0xceU, 0x55U, 0x28U, 0xdfU,
    0x8cU, 0xa1U, 0x89U, 0x0dU, 0xbfU, 0xe6U, 0x42U, 0x68U, 0x41U, 0x99U, 0x2dU, 0x0fU, 0xb0U, 0x54U, 0xbbU, 0x16U};

static const uint8_t s_rcon[11] = {0x00U, 0x01U, 0x02U, 0x04U, 0x08U, 0x10U,
                                   0x20U, 0x40U, 0x80U, 0x1bU, 0x36U};

static uint8_t xtime(uint8_t x)
{
    return (uint8_t)((x << 1) ^ ((x & 0x80U) ? 0x1bU : 0x00U));
}

static void aes_key_expand(const uint8_t key[16], uint8_t rk[176])
{
    uint32_t i;
    uint8_t t[4];

    (void)memcpy(rk, key, 16U);
    for (i = 4U; i < 44U; i++)
    {
        t[0] = rk[(i - 1U) * 4U + 0U];
        t[1] = rk[(i - 1U) * 4U + 1U];
        t[2] = rk[(i - 1U) * 4U + 2U];
        t[3] = rk[(i - 1U) * 4U + 3U];
        if (i >= 44U)
        {
            break;
        }
        if ((i % 4U) == 0U)
        {
            uint8_t tmp = t[0];
            t[0] = (uint8_t)(s_sbox[t[1]] ^ s_rcon[i / 4U]);
            t[1] = s_sbox[t[2]];
            t[2] = s_sbox[t[3]];
            t[3] = s_sbox[tmp];
        }
        rk[i * 4U + 0U] = (uint8_t)(rk[(i - 4U) * 4U + 0U] ^ t[0]);
        rk[i * 4U + 1U] = (uint8_t)(rk[(i - 4U) * 4U + 1U] ^ t[1]);
        rk[i * 4U + 2U] = (uint8_t)(rk[(i - 4U) * 4U + 2U] ^ t[2]);
        rk[i * 4U + 3U] = (uint8_t)(rk[(i - 4U) * 4U + 3U] ^ t[3]);
    }
}

static void add_round_key(uint8_t s[16], const uint8_t *rk)
{
    uint8_t i;
    for (i = 0U; i < 16U; i++)
    {
        s[i] ^= rk[i];
    }
}

static void sub_bytes(uint8_t s[16])
{
    uint8_t i;
    for (i = 0U; i < 16U; i++)
    {
        s[i] = s_sbox[s[i]];
    }
}

/* 状态按列存放：s[c*4 + r] 为第 c 列第 r 行。第 r 行循环左移 r 个字节。 */
static void shift_rows(uint8_t s[16])
{
    uint8_t t[16];
    uint8_t c;
    uint8_t r;

    for (c = 0U; c < 4U; c++)
    {
        for (r = 0U; r < 4U; r++)
        {
            t[c * 4U + r] = s[((c + r) % 4U) * 4U + r];
        }
    }
    (void)memcpy(s, t, 16U);
}

static void mix_columns(uint8_t s[16])
{
    uint8_t c;
    for (c = 0U; c < 4U; c++)
    {
        uint8_t *col = &s[c * 4U];
        uint8_t a0 = col[0];
        uint8_t a1 = col[1];
        uint8_t a2 = col[2];
        uint8_t a3 = col[3];
        uint8_t x0 = xtime(a0);
        uint8_t x1 = xtime(a1);
        uint8_t x2 = xtime(a2);
        uint8_t x3 = xtime(a3);

        col[0] = (uint8_t)(x0 ^ (x1 ^ a1) ^ a2 ^ a3);
        col[1] = (uint8_t)(a0 ^ x1 ^ (x2 ^ a2) ^ a3);
        col[2] = (uint8_t)(a0 ^ a1 ^ x2 ^ (x3 ^ a3));
        col[3] = (uint8_t)((x0 ^ a0) ^ a1 ^ a2 ^ x3);
    }
}

void aes128_encrypt_block(const uint8_t key[16], const uint8_t in[16],
                          uint8_t out[16])
{
    uint8_t rk[176];
    uint8_t s[16];
    uint8_t round;

    aes_key_expand(key, rk);
    (void)memcpy(s, in, 16U);
    add_round_key(s, rk);
    for (round = 1U; round <= 9U; round++)
    {
        sub_bytes(s);
        shift_rows(s);
        mix_columns(s);
        add_round_key(s, &rk[round * 16U]);
    }
    sub_bytes(s);
    shift_rows(s);
    add_round_key(s, &rk[160U]);
    (void)memcpy(out, s, 16U);
}

void aes128_ctr_xor(const uint8_t key[16], const uint8_t nonce[8],
                    uint8_t *data, uint32_t len)
{
    uint8_t rk[176];
    uint8_t ctr[16];
    uint8_t ks[16];
    uint32_t offset = 0U;
    uint32_t block = 0U;

    if ((data == 0) || (len == 0U))
    {
        return;
    }
    aes_key_expand(key, rk);
    (void)memset(ctr, 0, sizeof(ctr));
    (void)memcpy(ctr, nonce, 8U);

    while (offset < len)
    {
        uint32_t i;
        uint32_t n = len - offset;

        ctr[8] = (uint8_t)((block >> 24) & 0xFFU);
        ctr[9] = (uint8_t)((block >> 16) & 0xFFU);
        ctr[10] = (uint8_t)((block >> 8) & 0xFFU);
        ctr[11] = (uint8_t)(block & 0xFFU);
        ctr[12] = 0U;
        ctr[13] = 0U;
        ctr[14] = 0U;
        ctr[15] = 0U;

        /* 用已展开的轮密钥直接加密计数器块（等价 aes128_encrypt_block）。 */
        {
            uint8_t s[16];
            uint8_t round;
            (void)memcpy(s, ctr, 16U);
            add_round_key(s, rk);
            for (round = 1U; round <= 9U; round++)
            {
                sub_bytes(s);
                shift_rows(s);
                mix_columns(s);
                add_round_key(s, &rk[round * 16U]);
            }
            sub_bytes(s);
            shift_rows(s);
            add_round_key(s, &rk[160U]);
            (void)memcpy(ks, s, 16U);
        }

        if (n > 16U)
        {
            n = 16U;
        }
        for (i = 0U; i < n; i++)
        {
            data[offset + i] ^= ks[i];
        }
        offset += n;
        block++;
    }
}

/* ---------------- 业务密钥派生 ---------------- */
#define STM32_UID_ADDRESS 0x1FFFF7E8UL
static uint8_t s_flash_key[16];
static uint8_t s_mqtt_key[16];

void aes_crypto_init(void)
{
    static const char flash_salt[] = "lib-aes-flash-v1";
    static const char mqtt_psk[] = "lib-aes-mqtt-psk-v1";
    static const char mqtt_ctx[] = "stm32lib01|library/event";
    const uint8_t *uid = (const uint8_t *)STM32_UID_ADDRESS;
    uint8_t digest[32];

    /* 存储密钥绑定芯片 UID：同一固件在不同板子上密文互不可解。 */
    hmac_sha256((const uint8_t *)flash_salt, (uint32_t)(sizeof(flash_salt) - 1U),
                uid, 12U, digest);
    (void)memcpy(s_flash_key, digest, 16U);

    /* 上报密钥由预共享口令派生，PC 端监控程序可复算，用于解密 MQTT 事件载荷。 */
    hmac_sha256((const uint8_t *)mqtt_psk, (uint32_t)(sizeof(mqtt_psk) - 1U),
                (const uint8_t *)mqtt_ctx, (uint32_t)(sizeof(mqtt_ctx) - 1U),
                digest);
    (void)memcpy(s_mqtt_key, digest, 16U);
}

const uint8_t *aes_crypto_flash_key(void)
{
    return s_flash_key;
}

const uint8_t *aes_crypto_mqtt_key(void)
{
    return s_mqtt_key;
}

void aes_crypto_flash_nonce(uint32_t sequence, uint8_t nonce[8])
{
    uint32_t inv = ~sequence;
    nonce[0] = (uint8_t)((sequence >> 24) & 0xFFU);
    nonce[1] = (uint8_t)((sequence >> 16) & 0xFFU);
    nonce[2] = (uint8_t)((sequence >> 8) & 0xFFU);
    nonce[3] = (uint8_t)(sequence & 0xFFU);
    nonce[4] = (uint8_t)((inv >> 24) & 0xFFU);
    nonce[5] = (uint8_t)((inv >> 16) & 0xFFU);
    nonce[6] = (uint8_t)((inv >> 8) & 0xFFU);
    nonce[7] = (uint8_t)(inv & 0xFFU);
}

void aes_crypto_mqtt_nonce(uint32_t seq, uint8_t nonce[8])
{
    aes_crypto_flash_nonce(seq, nonce);
}

/* FIPS-197 附录 C.1：key=000102..0f，pt=00112233445566778899aabbccddeeff
 * 期望密文 ct=69c4e0d86a7b0430d8cdb78070b4c55a；再做一次 CTR 回环。 */
uint8_t aes_crypto_selftest(void)
{
    static const uint8_t key[16] = {0x00U, 0x01U, 0x02U, 0x03U, 0x04U, 0x05U,
                                    0x06U, 0x07U, 0x08U, 0x09U, 0x0aU, 0x0bU,
                                    0x0cU, 0x0dU, 0x0eU, 0x0fU};
    static const uint8_t pt[16] = {0x00U, 0x11U, 0x22U, 0x33U, 0x44U, 0x55U,
                                   0x66U, 0x77U, 0x88U, 0x99U, 0xaaU, 0xbbU,
                                   0xccU, 0xddU, 0xeeU, 0xffU};
    static const uint8_t ct[16] = {0x69U, 0xc4U, 0xe0U, 0xd8U, 0x6aU, 0x7bU,
                                   0x04U, 0x30U, 0xd8U, 0xcdU, 0xb7U, 0x80U,
                                   0x70U, 0xb4U, 0xc5U, 0x5aU};
    uint8_t out[16];
    uint8_t buf[23];
    uint8_t nonce[8];
    uint8_t i;

    aes128_encrypt_block(key, pt, out);
    if (memcmp(out, ct, 16U) != 0)
    {
        return 0U;
    }

    for (i = 0U; i < (uint8_t)sizeof(buf); i++)
    {
        buf[i] = (uint8_t)(0xA0U + i);
    }
    aes_crypto_mqtt_nonce(0x0000002AU, nonce);
    aes128_ctr_xor(key, nonce, buf, (uint32_t)sizeof(buf));
    if (buf[0] == 0xA0U)
    {
        /* 非 16 字节对齐长度下，加密后首字节不应仍等于明文。 */
        return 0U;
    }
    aes128_ctr_xor(key, nonce, buf, (uint32_t)sizeof(buf));
    for (i = 0U; i < (uint8_t)sizeof(buf); i++)
    {
        if (buf[i] != (uint8_t)(0xA0U + i))
        {
            return 0U;
        }
    }
    return 1U;
}
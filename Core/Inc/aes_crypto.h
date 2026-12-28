#ifndef __AES_CRYPTO_H
#define __AES_CRYPTO_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>

/*
 * 任务书要求 5：采集数据在传输和存储过程中加密保护。
 * 本模块实现 AES-128 单块加密 + CTR 流模式（无填充，任意长度原地异或），
 * 并派生两把业务密钥：
 *   存储密钥 s_flash_key = HMAC-SHA256(盐 "lib-aes-flash-v1", 芯片 96 位 UID) 前 16 字节
 *                          （每块板子不同，换芯片后旧密文无法解密，属预期）
 *   上报密钥 s_mqtt_key  = HMAC-SHA256(预共享口令 "lib-aes-mqtt-psk-v1",
 *                                     "stm32lib01|library/event") 前 16 字节
 *                          （PC 端监控程序用同一口令复算，用于解密事件载荷）
 * CTR 计数器块：nonce[8] || counter(4B 大端，从 0 起) || 0x00000000。
 * 自检：FIPS-197 附录 C.1 AES-128 标准向量 + CTR 加解密回环。
 */

void aes_crypto_init(void);

const uint8_t *aes_crypto_flash_key(void);
const uint8_t *aes_crypto_mqtt_key(void);

/* Flash 存储 nonce：sequence 大端 + 按位取反，8 字节。 */
void aes_crypto_flash_nonce(uint32_t sequence, uint8_t nonce[8]);
/* 上报 nonce：事件序号 seq 大端 + 按位取反，8 字节。 */
void aes_crypto_mqtt_nonce(uint32_t seq, uint8_t nonce[8]);

void aes128_encrypt_block(const uint8_t key[16], const uint8_t in[16],
                          uint8_t out[16]);

/* 原地对 data[0..len-1] 做 AES-128-CTR 异或（加密与解密同一操作）。 */
void aes128_ctr_xor(const uint8_t key[16], const uint8_t nonce[8],
                    uint8_t *data, uint32_t len);

/* 1=PASS，0=FAIL。 */
uint8_t aes_crypto_selftest(void);

#ifdef __cplusplus
}
#endif

#endif /* __AES_CRYPTO_H */
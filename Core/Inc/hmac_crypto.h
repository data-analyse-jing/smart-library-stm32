#ifndef __HMAC_CRYPTO_H
#define __HMAC_CRYPTO_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>

/*
 * FR-F02 / NFR-S02 裁剪实现：上报报文中的读者标识改为 HMAC-SHA256 截断值。
 * - 主密钥不写死在源码：由 STM32 96 位唯一 ID + 固定盐经 HMAC-SHA256 派生，运行时计算。
 * - 读者标识：HMAC-SHA256(device_key, reader_id) 取前 8 字节 → 16 位小写十六进制定长字符串。
 * 未实现 AES-128-CBC 报文加密（FR-F06/NFR-S01 列为应该做项，后续再补）。
 */

void hmac_crypto_init(void);
void hmac_sha256(const uint8_t *key, uint32_t key_len, const uint8_t *msg,
                 uint32_t msg_len, uint8_t out[32]);
void hmac_crypto_reader_tag(const char *reader_id, char out_hex[17]);
uint8_t hmac_crypto_selftest(void); /* RFC 4231 Test Case 2 向量自检 */

#ifdef __cplusplus
}
#endif

#endif /* __HMAC_CRYPTO_H */
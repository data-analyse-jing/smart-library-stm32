#ifndef __ESP_AT_H
#define __ESP_AT_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>

/*
 * ESP-01S AT 指令最小测试模块（USART3: TX=PB10, RX=PB11, 3.3V TTL）。
 * 仅做阻塞式收发，不接中断、不接 DMA，用于第一阶段“AT 能通”验证。
 */

void esp_at_init(void);
void esp_at_set_baud(uint32_t baud);

/*
 * 发送一条指令并等待响应。
 * 返回值：1=收到 OK，2=收到 ERROR/FAIL，0=超时或无有效响应。
 * resp 中保存清洗后的单行文本：保留可打印 ASCII，换行替换为空格，
 * 其它不可打印字节替换为 '.'，方便 printf 单行打印。
 */
uint8_t esp_at_command(const char *cmd, char *resp, uint16_t resp_size,
                       uint32_t timeout_ms);

/* 直接向 USART3 发送原始字节（用于 MQTT 等二进制报文）。 */
void esp_at_send_bytes(const uint8_t *data, uint16_t len);

/* 等待原始接收日志中出现 tok1 或 tok2（长度各自传入，支持含 0x00 的二进制）。
 * 返回 1=命中 tok1，2=命中 tok2，0=超时。resp 保存清洗后的可打印文本。 */
uint8_t esp_at_wait_token(const char *tok1, uint16_t tok1_len,
                          const char *tok2, uint16_t tok2_len,
                          char *resp, uint16_t resp_size, uint32_t timeout_ms);

/* 清空内部原始接收日志。 */
void esp_at_rx_log_clear(void);

/* 通过 AT+CIPSEND=<len> 发送二进制载荷，返回 1=SEND OK，2=ERROR，0=超时。 */
uint8_t esp_at_cipsend(const uint8_t *data, uint16_t len,
                       char *resp, uint16_t resp_size, uint32_t timeout_ms);

/* 在原始接收日志中查找 "+IPD,<len>:<data>"，把 <data> 拷贝到 out。
 * 返回字节数，未找到返回 -1。 */
int16_t esp_at_parse_ipd(uint8_t *out, uint16_t out_size);

#ifdef __cplusplus
}
#endif

#endif /* __ESP_AT_H */
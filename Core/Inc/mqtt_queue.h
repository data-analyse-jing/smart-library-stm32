#ifndef __MQTT_QUEUE_H
#define __MQTT_QUEUE_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>

/*
 * FR-F03 断网补传的本地事件队列（定长环形 + 内部 Flash 单页持久化）。
 * 每条待上报事件包含：事件序号 seq（终端号 T01 + seq 组成事件号）与已拼好的 JSON 文本。
 * 队列放在借阅存储双页（0x0807F000 / 0x0807F800）下方的一页 0x0807E000，当前固件约 110 KB，不冲突。
 */

#define MQTT_QUEUE_MAX_ENTRIES 8U
/* V12.8：事件载荷改为二进制加密帧（1B 版本 + 8B nonce + 密文），
 * 224 → 232 字节，8 条 + 头 + CRC 约 1948 字节，仍可放入 2KB 队列页。 */
#define MQTT_QUEUE_PAYLOAD_MAX 232U

void mqtt_queue_init(void);

/* 下一条事件将使用的序号（失败重试用，不消费）。 */
uint32_t mqtt_queue_peek_next_seq(void);

/* 入队并落 Flash：成功返回 1，队列满或持久化失败返回 0。 */
uint8_t mqtt_queue_push(const char *payload, uint16_t len);

/* 读队头事件（不删除）：返回 1 表示有事件。 */
uint8_t mqtt_queue_peek_head(uint32_t *seq, char *out, uint16_t out_size,
                             uint16_t *len_out);

/* 按序号读队列中第 index 条（0=队头），用于列表查询。 */
uint8_t mqtt_queue_get(uint16_t index, uint32_t *seq, char *out,
                       uint16_t out_size, uint16_t *len_out);

/* 删除队头事件并落 Flash。 */
uint8_t mqtt_queue_pop_head(void);

uint16_t mqtt_queue_depth(void);

/* 清空队列并落 Flash（测试/维护用）。 */
void mqtt_queue_clear(void);

#ifdef __cplusplus
}
#endif

#endif /* __MQTT_QUEUE_H */
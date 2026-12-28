#ifndef __MQTT_PACK_H
#define __MQTT_PACK_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>

/*
 * 最小 MQTT 3.1.1 报文打包（只做 QoS0 发布，客户端固定为 STM32+ESP-01S）。
 * ESP-AT 1.7.4 不支持 AT+MQTTxxx，所以由 STM32 自己拼报文，
 * 再通过 AT+CIPSEND 以二进制形式交给 ESP 发出的 TCP 连接。
 */

uint16_t mqtt_pack_connect(uint8_t *buf, uint16_t buf_size,
                           const char *client_id, uint16_t keepalive_sec);
uint16_t mqtt_pack_publish(uint8_t *buf, uint16_t buf_size,
                           const char *topic, const uint8_t *payload,
                           uint16_t payload_len);
uint16_t mqtt_pack_pingreq(uint8_t *buf, uint16_t buf_size);

#ifdef __cplusplus
}
#endif

#endif /* __MQTT_PACK_H */
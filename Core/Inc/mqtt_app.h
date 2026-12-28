#ifndef __MQTT_APP_H
#define __MQTT_APP_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>

/*
 * MQTT 应用层：连接管理、事件入队与补传、心跳、退避重连。
 * broker=broker.emqx.io:1883, topic=library/event, clientId=stm32lib01, 终端号=T01。
 *
 * 事件上报流程（FR-F01/F03/F05）：
 *   业务代码调用 mqtt_app_publish_event() → 事件先带事件号入本地 Flash 队列 →
 *   已连接则立即按序补传；未连接则留在队列，等 mqtt_app_poll() 退避重连成功后自动补传。
 */

void mqtt_app_init(void); /* 启动时调用：加载 Flash 里的待补传事件队列 */

void mqtt_app_connect(void); /* 串口命令 MQTT_CONN：连接并开启自动重连 */
uint8_t mqtt_app_is_connected(void);
uint8_t mqtt_app_auto_enabled(void);
uint16_t mqtt_app_queue_depth(void);
uint8_t mqtt_app_consecutive_fail(void);
uint32_t mqtt_app_last_ok_age_ms(void);

/* 发布一条自定义文本（调试用，对应串口命令 MQTT_PUB=<文本>，不入队）。 */
uint8_t mqtt_app_publish_text(const char *text);

/* 发布一条事件：自动拼成 {"dev":"stm32lib01","id":"T01-000123","evt":"<evt>",<fields>}，
 * 入队并落 Flash，已连接时立即按序发送。fields 不含大括号。 */
uint8_t mqtt_app_publish_event(const char *evt, const char *fields);

/* 主循环周期调用：已连接且 30 秒无成功发送则上报 HEARTBEAT；
 * 未连接且开启了自动重连时按 1/2/4/8/16/30 秒退避尝试重连，成功后自动补传队列。 */
void mqtt_app_poll(void);

/* 手动发送 PINGREQ 并等待 PINGRESP（调试用）。 */
void mqtt_app_ping(void);

/* 打印/清空待补传队列（串口命令 MQTT_QUEUE_LIST / MQTT_QUEUE_CLEAR）。 */
void mqtt_app_queue_dump(void);
void mqtt_app_queue_clear(void);

#ifdef __cplusplus
}
#endif

#endif /* __MQTT_APP_H */
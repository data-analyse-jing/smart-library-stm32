#include "mqtt_app.h"
#include "aes_crypto.h"
#include "esp_at.h"
#include "mqtt_pack.h"
#include "mqtt_queue.h"
#include "stm32f1xx_hal.h"
#include <stdio.h>
#include <string.h>

/* 加密事件帧格式（任务书要求 5：传输加密）：
 *   byte0      = 0xE1（帧版本）
 *   byte1..8   = nonce（事件序号大端 + 按位取反）
 *   byte9..    = AES-128-CTR 密文（明文为事件 JSON，长度相同）
 * 密钥 = aes_crypto_mqtt_key()，PC 端监控程序用同一预共享口令复算解密。 */
#define MQTT_ENC_FRAME_MAGIC 0xE1U
#define MQTT_ENC_HEADER_LEN 9U

#define MQTT_BROKER "broker.emqx.io"
#define MQTT_BROKER_PORT 1883U
#define MQTT_TOPIC "library/event"
#define MQTT_CLIENT_ID "stm32lib01"
#define MQTT_TERMINAL_ID "T01"
#define MQTT_KEEPALIVE_SEC 60U
#define MQTT_HEARTBEAT_PERIOD_MS 30000U
#define MQTT_FAIL_ALARM_THRESHOLD 10U
#define MQTT_BACKOFF_STEPS 6U

/* FR-F01：掉线后按 1、2、4、8、16、30 秒退避重连。 */
static const uint32_t s_backoff_ms[MQTT_BACKOFF_STEPS] = {
    1000U, 2000U, 4000U, 8000U, 16000U, 30000U};

static uint8_t s_mqtt_connected = 0U;
static uint8_t s_mqtt_auto = 0U;
static uint8_t s_attempt_index = 0U;
static uint32_t s_last_attempt_tick = 0U;
static uint32_t s_last_ok_tick = 0U;
static uint8_t s_consecutive_fail = 0U;

static void mqtt_record_success(void)
{
    s_consecutive_fail = 0U;
    s_last_ok_tick = HAL_GetTick();
}

/* FR-F05：上报连续失败计数，达到 10 次生成告警日志（只打日志，不影响本地业务）。 */
static void mqtt_record_failure(const char *stage)
{
    if (s_consecutive_fail < 255U)
    {
        s_consecutive_fail++;
    }
    printf("MQTT_FAIL_COUNT stage=%s consecutive=%u\r\n", stage,
           (unsigned int)s_consecutive_fail);
    if (s_consecutive_fail == MQTT_FAIL_ALARM_THRESHOLD)
    {
        printf("MQTT_ALARM_LOG code=CONSECUTIVE_FAIL_10 stage=%s queue_depth=%u tick=%lu\r\n",
               stage, (unsigned)mqtt_queue_depth(),
               (unsigned long)HAL_GetTick());
    }
}

/* 向已建立的 TCP 连接发一条 PUBLISH QoS0 载荷。成功返回 1。 */
static uint8_t mqtt_send_payload(const char *payload, uint16_t payload_len)
{
    static char resp[256];
    static uint8_t pkt[512];
    uint16_t pkt_len;
    uint8_t result;

    pkt_len = mqtt_pack_publish(pkt, (uint16_t)sizeof(pkt), MQTT_TOPIC,
                                (const uint8_t *)payload, payload_len);
    if (pkt_len == 0U)
    {
        return 0U;
    }
    result = esp_at_cipsend(pkt, pkt_len, resp, (uint16_t)sizeof(resp), 5000U);
    return (result == 1U) ? 1U : 0U;
}

/* 建立 TCP + 发送 MQTT CONNECT + 解析 CONNACK。成功返回 1 并置 connected。 */
static uint8_t mqtt_do_connect(void)
{
    static char resp[256];
    static uint8_t pkt[96];
    uint8_t connack[8];
    uint16_t pkt_len;
    uint8_t result;
    int16_t got;

    s_mqtt_connected = 0U;
    s_last_attempt_tick = HAL_GetTick();
    printf("MQTT_CONN_BEGIN client=%s broker=%s port=%u\r\n",
           MQTT_CLIENT_ID, MQTT_BROKER, (unsigned int)MQTT_BROKER_PORT);

    (void)esp_at_command("AT+CIPCLOSE\r\n", resp, (uint16_t)sizeof(resp), 2000U);
    result = esp_at_command("AT+CIPMUX=0\r\n", resp, (uint16_t)sizeof(resp), 2000U);
    printf("MQTT_CIPMUX result=%u resp=\"%s\"\r\n", (unsigned int)result, resp);

    result = esp_at_command("AT+CIPSTART=\"TCP\",\"" MQTT_BROKER "\",1883\r\n",
                            resp, (uint16_t)sizeof(resp), 8000U);
    printf("MQTT_TCP result=%u resp=\"%s\"\r\n", (unsigned int)result, resp);
    if (result != 1U)
    {
        printf("MQTT_CONN_FAIL stage=TCP\r\n");
        return 0U;
    }

    pkt_len = mqtt_pack_connect(pkt, (uint16_t)sizeof(pkt), MQTT_CLIENT_ID,
                                (uint16_t)MQTT_KEEPALIVE_SEC);
    printf("MQTT_CONNECT_PACKET len=%u\r\n", (unsigned int)pkt_len);
    result = esp_at_cipsend(pkt, pkt_len, resp, (uint16_t)sizeof(resp), 5000U);
    printf("MQTT_SEND result=%u resp=\"%s\"\r\n", (unsigned int)result, resp);
    if (result != 1U)
    {
        printf("MQTT_CONN_FAIL stage=SEND\r\n");
        return 0U;
    }

    result = esp_at_wait_token("+IPD,4:", 7U, 0, 0U, resp,
                               (uint16_t)sizeof(resp), 5000U);
    if (result == 1U)
    {
        /* 收到 "+IPD,4:" 头后，4 字节负载可能晚几毫秒才到；轮询补齐再解析。 */
        uint32_t wait_start = HAL_GetTick();
        got = -1;
        while ((HAL_GetTick() - wait_start) < 1500U)
        {
            got = esp_at_parse_ipd(connack, (uint16_t)sizeof(connack));
            if (got == 4)
            {
                break;
            }
            (void)esp_at_wait_token("+IPD,4:", 7U, 0, 0U, resp,
                                    (uint16_t)sizeof(resp), 2U);
        }
        if ((got == 4) && (connack[0] == 0x20U) && (connack[1] == 0x02U) &&
            (connack[3] == 0U))
        {
            printf("MQTT_CONNACK rc=%u session=%u\r\n",
                   (unsigned int)connack[3], (unsigned int)connack[2]);
            s_mqtt_connected = 1U;
            s_attempt_index = 0U;
            mqtt_record_success();
            printf("MQTT_CONN_OK\r\n");
            return 1U;
        }
    }
    printf("MQTT_CONN_FAIL stage=NO_CONNACK got=%d resp=\"%s\"\r\n",
           (int)got, resp);
    return 0U;
}

/* 按事件号顺序把队列里的待传事件全部发出；发送成功后才出队（Flash 同步落盘）。
 * 返回本次成功发送的条数。 */
static uint8_t mqtt_flush_queue(void)
{
    char payload[MQTT_QUEUE_PAYLOAD_MAX];
    uint32_t seq = 0U;
    uint16_t len = 0U;
    uint8_t sent = 0U;

    if (mqtt_queue_depth() == 0U)
    {
        return 0U;
    }

    printf("MQTT_QUEUE_FLUSH_BEGIN depth=%u\r\n",
           (unsigned)mqtt_queue_depth());
    while ((s_mqtt_connected != 0U) &&
           (mqtt_queue_peek_head(&seq, payload, (uint16_t)sizeof(payload),
                                 &len) != 0U))
    {
        printf("MQTT_EVT_TX id=%s-%06lu len=%u enc=AES-128-CTR\r\n", MQTT_TERMINAL_ID,
               (unsigned long)seq, (unsigned int)len);
        if (mqtt_send_payload(payload, len) != 0U)
        {
            mqtt_record_success();
            (void)mqtt_queue_pop_head();
            sent++;
            printf("MQTT_QUEUE_SENT id=%s-%06lu left=%u\r\n", MQTT_TERMINAL_ID,
                   (unsigned long)seq, (unsigned)mqtt_queue_depth());
        }
        else
        {
            s_mqtt_connected = 0U;
            s_last_attempt_tick = HAL_GetTick();
            s_attempt_index = 0U;
            printf("MQTT_EVT_FAIL id=%s-%06lu\r\nMQTT_LINK_LOST\r\n",
                   MQTT_TERMINAL_ID, (unsigned long)seq);
            mqtt_record_failure("PUBLISH");
            break;
        }
    }
    printf("MQTT_QUEUE_FLUSH_DONE sent=%u left=%u\r\n", (unsigned)sent,
           (unsigned)mqtt_queue_depth());
    return sent;
}

void mqtt_app_init(void)
{
    mqtt_queue_init();
    printf("MQTT_QUEUE_LOADED depth=%u next_seq=%lu\r\n",
           (unsigned)mqtt_queue_depth(),
           (unsigned long)mqtt_queue_peek_next_seq());
}

void mqtt_app_connect(void)
{
    s_mqtt_auto = 1U;
    printf("MQTT_AUTO=1\r\n");
    if (mqtt_do_connect() != 0U)
    {
        (void)mqtt_flush_queue();
    }
    else
    {
        mqtt_record_failure("CONNECT");
    }
}

uint8_t mqtt_app_is_connected(void)
{
    return s_mqtt_connected;
}

uint8_t mqtt_app_auto_enabled(void)
{
    return s_mqtt_auto;
}

uint16_t mqtt_app_queue_depth(void)
{
    return mqtt_queue_depth();
}

uint8_t mqtt_app_consecutive_fail(void)
{
    return s_consecutive_fail;
}

uint32_t mqtt_app_last_ok_age_ms(void)
{
    return HAL_GetTick() - s_last_ok_tick;
}

uint8_t mqtt_app_publish_text(const char *text)
{
    uint16_t len = (uint16_t)strlen(text);
    uint8_t ok;

    printf("MQTT_PUB_BEGIN topic=%s payload=%s payload_len=%u\r\n",
           MQTT_TOPIC, text, (unsigned int)len);
    ok = mqtt_send_payload(text, len);
    if (ok != 0U)
    {
        mqtt_record_success();
        printf("MQTT_PUB_OK\r\n");
        return 1U;
    }
    printf("MQTT_PUB_FAIL\r\n");
    if (s_mqtt_connected != 0U)
    {
        s_mqtt_connected = 0U;
        s_last_attempt_tick = HAL_GetTick();
        s_attempt_index = 0U;
        printf("MQTT_LINK_LOST\r\n");
        mqtt_record_failure("PUBLISH");
    }
    return 0U;
}

uint8_t mqtt_app_publish_event(const char *evt, const char *fields)
{
    static char json[240];
    static uint8_t frame[MQTT_QUEUE_PAYLOAD_MAX];
    uint32_t seq = mqtt_queue_peek_next_seq();
    uint16_t total;
    int n;

    if ((fields != 0) && (fields[0] != '\0'))
    {
        n = snprintf(json, sizeof(json),
                     "{\"dev\":\"%s\",\"id\":\"%s-%06lu\",\"evt\":\"%s\",%s}",
                     MQTT_CLIENT_ID, MQTT_TERMINAL_ID, (unsigned long)seq,
                     evt, fields);
    }
    else
    {
        n = snprintf(json, sizeof(json),
                     "{\"dev\":\"%s\",\"id\":\"%s-%06lu\",\"evt\":\"%s\"}",
                     MQTT_CLIENT_ID, MQTT_TERMINAL_ID, (unsigned long)seq, evt);
    }
    if ((n <= 0) || ((uint32_t)n >= (uint32_t)sizeof(json)) ||
        ((uint32_t)n + MQTT_ENC_HEADER_LEN >= (uint32_t)MQTT_QUEUE_PAYLOAD_MAX))
    {
        printf("MQTT_EVT_FAIL evt=%s reason=JSON_TOO_LONG\r\n", evt);
        return 0U;
    }

    /* 组装加密帧：版本 + nonce + AES-128-CTR(JSON)。先入队落 Flash 再发，断网不丢。 */
    frame[0] = (uint8_t)MQTT_ENC_FRAME_MAGIC;
    aes_crypto_mqtt_nonce(seq, &frame[1]);
    (void)memcpy(&frame[MQTT_ENC_HEADER_LEN], json, (size_t)n);
    aes128_ctr_xor(aes_crypto_mqtt_key(), &frame[1], &frame[MQTT_ENC_HEADER_LEN],
                   (uint32_t)n);
    total = (uint16_t)((uint16_t)n + MQTT_ENC_HEADER_LEN);

    if (mqtt_queue_push((const char *)frame, total) == 0U)
    {
        printf("MQTT_EVT_FAIL evt=%s reason=QUEUE_FULL_OR_FLASH\r\n", evt);
        return 0U;
    }
    printf("MQTT_EVT_QUEUED id=%s-%06lu evt=%s enc=AES-128-CTR frame_len=%u depth=%u\r\n",
           MQTT_TERMINAL_ID, (unsigned long)seq, evt, (unsigned int)total,
           (unsigned)mqtt_queue_depth());

    if (s_mqtt_connected != 0U)
    {
        (void)mqtt_flush_queue();
    }
    return 1U;
}

void mqtt_app_poll(void)
{
    uint32_t now = HAL_GetTick();
    char fields[64];

    if (s_mqtt_connected != 0U)
    {
        if ((now - s_last_ok_tick) >= MQTT_HEARTBEAT_PERIOD_MS)
        {
            (void)snprintf(fields, sizeof(fields), "\"uptime_s\":%lu",
                           (unsigned long)(now / 1000U));
            (void)mqtt_app_publish_event("HEARTBEAT", fields);
        }
        return;
    }

    if (s_mqtt_auto == 0U)
    {
        return;
    }

    {
        uint32_t delay =
            s_backoff_ms[(s_attempt_index < MQTT_BACKOFF_STEPS)
                             ? s_attempt_index
                             : (MQTT_BACKOFF_STEPS - 1U)];
        if ((now - s_last_attempt_tick) < delay)
        {
            return;
        }
        printf("MQTT_RECONNECT_TRY attempt=%u backoff_ms=%lu\r\n",
               (unsigned int)(s_attempt_index + 1U), (unsigned long)delay);
        if (s_attempt_index < (MQTT_BACKOFF_STEPS - 1U))
        {
            s_attempt_index++;
        }
        if (mqtt_do_connect() != 0U)
        {
            printf("MQTT_RECONNECT_OK\r\n");
            (void)mqtt_flush_queue();
        }
        else
        {
            mqtt_record_failure("CONNECT");
        }
    }
}

void mqtt_app_ping(void)
{
    static char resp[128];
    static uint8_t pkt[4];
    uint16_t pkt_len = mqtt_pack_pingreq(pkt, (uint16_t)sizeof(pkt));
    uint8_t result;

    printf("MQTT_PING_BEGIN\r\n");
    result = esp_at_cipsend(pkt, pkt_len, resp, (uint16_t)sizeof(resp), 3000U);
    printf("MQTT_PING_SEND result=%u resp=\"%s\"\r\n", (unsigned int)result, resp);
    if (result == 1U)
    {
        result = esp_at_wait_token("+IPD,2:", 7U, 0, 0U, resp,
                                   (uint16_t)sizeof(resp), 2000U);
        printf("MQTT_PING_RESP %s resp=\"%s\"\r\n",
               (result == 1U) ? "OK" : "TIMEOUT", resp);
    }
    else
    {
        printf("MQTT_PING_FAIL\r\n");
    }
}

void mqtt_app_queue_dump(void)
{
    char payload[MQTT_QUEUE_PAYLOAD_MAX];
    uint16_t depth = mqtt_queue_depth();
    uint16_t i;
    uint32_t seq = 0U;
    uint16_t len = 0U;

    printf("MQTT_QUEUE_DUMP depth=%u next_seq=%lu\r\n", (unsigned)depth,
           (unsigned long)mqtt_queue_peek_next_seq());
    for (i = 0U; i < depth; i++)
    {
        if (mqtt_queue_get(i, &seq, payload, (uint16_t)sizeof(payload),
                           &len) != 0U)
        {
            if (((uint8_t)payload[0] == (uint8_t)MQTT_ENC_FRAME_MAGIC) &&
                (len >= MQTT_ENC_HEADER_LEN))
            {
                char hex[25];
                uint16_t j;
                uint16_t show = (uint16_t)(len - MQTT_ENC_HEADER_LEN);
                if (show > 8U)
                {
                    show = 8U;
                }
                for (j = 0U; j < show; j++)
                {
                    (void)snprintf(&hex[j * 3U], 4U, "%02X ",
                                   (unsigned int)((uint8_t)payload[MQTT_ENC_HEADER_LEN + j]));
                }
                hex[show * 3U] = '\0';
                printf("MQTT_QUEUE_ITEM idx=%u id=%s-%06lu len=%u enc=AES-128-CTR ct_head=%s\r\n",
                       (unsigned)i, MQTT_TERMINAL_ID, (unsigned long)seq,
                       (unsigned)len, hex);
            }
            else
            {
                printf("MQTT_QUEUE_ITEM idx=%u id=%s-%06lu len=%u enc=NONE text=%s\r\n",
                       (unsigned)i, MQTT_TERMINAL_ID, (unsigned long)seq,
                       (unsigned)len, payload);
            }
        }
    }
    printf("MQTT_QUEUE_DUMP_END\r\n");
}

void mqtt_app_queue_clear(void)
{
    mqtt_queue_clear();
    printf("MQTT_QUEUE_CLEARED depth=%u next_seq=%lu\r\n",
           (unsigned)mqtt_queue_depth(),
           (unsigned long)mqtt_queue_peek_next_seq());
}
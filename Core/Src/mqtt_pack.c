#include "mqtt_pack.h"
#include <string.h>

/* 把剩余长度编码为 1~4 字节的变长整数（MQTT 3.1.1 规定）。 */
static uint16_t mqtt_encode_remaining(uint8_t *buf, uint16_t value)
{
    uint16_t n = 0U;
    uint8_t digit;
    do
    {
        digit = (uint8_t)(value % 128U);
        value = (uint16_t)(value / 128U);
        if (value > 0U)
        {
            digit |= 0x80U;
        }
        buf[n++] = digit;
    } while ((value > 0U) && (n < 4U));
    return n;
}

uint16_t mqtt_pack_connect(uint8_t *buf, uint16_t buf_size,
                           const char *client_id, uint16_t keepalive_sec)
{
    uint16_t id_len;
    uint16_t rem_len;
    uint16_t pos = 0U;

    if ((buf == 0) || (client_id == 0))
    {
        return 0U;
    }
    id_len = (uint16_t)strlen(client_id);
    /* 可变头 10 字节：协议名 6 + 级别 1 + 标志 1 + keepalive 2；负载 2 + id_len。 */
    rem_len = (uint16_t)(10U + 2U + id_len);
    if ((uint16_t)(2U + rem_len) > buf_size)
    {
        return 0U;
    }

    buf[pos++] = 0x10U; /* CONNECT */
    pos = (uint16_t)(pos + mqtt_encode_remaining(&buf[pos], rem_len));
    buf[pos++] = 0x00U;
    buf[pos++] = 0x04U;
    buf[pos++] = 'M';
    buf[pos++] = 'Q';
    buf[pos++] = 'T';
    buf[pos++] = 'T';
    buf[pos++] = 0x04U; /* MQTT 3.1.1 */
    buf[pos++] = 0x02U; /* Clean Session */
    buf[pos++] = (uint8_t)(keepalive_sec >> 8);
    buf[pos++] = (uint8_t)(keepalive_sec & 0xFFU);
    buf[pos++] = (uint8_t)(id_len >> 8);
    buf[pos++] = (uint8_t)(id_len & 0xFFU);
    (void)memcpy(&buf[pos], client_id, id_len);
    pos = (uint16_t)(pos + id_len);
    return pos;
}

uint16_t mqtt_pack_publish(uint8_t *buf, uint16_t buf_size,
                           const char *topic, const uint8_t *payload,
                           uint16_t payload_len)
{
    uint16_t topic_len;
    uint16_t rem_len;
    uint16_t pos = 0U;

    if ((buf == 0) || (topic == 0))
    {
        return 0U;
    }
    topic_len = (uint16_t)strlen(topic);
    rem_len = (uint16_t)(2U + topic_len + payload_len);
    if ((uint16_t)(1U + 3U + rem_len) > buf_size)
    {
        return 0U;
    }

    buf[pos++] = 0x30U; /* PUBLISH, QoS0 */
    pos = (uint16_t)(pos + mqtt_encode_remaining(&buf[pos], rem_len));
    buf[pos++] = (uint8_t)(topic_len >> 8);
    buf[pos++] = (uint8_t)(topic_len & 0xFFU);
    (void)memcpy(&buf[pos], topic, topic_len);
    pos = (uint16_t)(pos + topic_len);
    if ((payload != 0) && (payload_len > 0U))
    {
        (void)memcpy(&buf[pos], payload, payload_len);
        pos = (uint16_t)(pos + payload_len);
    }
    return pos;
}

uint16_t mqtt_pack_pingreq(uint8_t *buf, uint16_t buf_size)
{
    if ((buf == 0) || (buf_size < 2U))
    {
        return 0U;
    }
    buf[0] = 0xC0U;
    buf[1] = 0x00U;
    return 2U;
}
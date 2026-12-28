#include "mqtt_queue.h"
#include "stm32f1xx_hal.h"
#include <stddef.h>
#include <string.h>

#define MQTT_QUEUE_MAGIC 0x4D515531U /* "MQU1" */
#define MQTT_QUEUE_VERSION 1U
#define MQTT_QUEUE_PAGE_ADDRESS 0x0807E000U

typedef struct
{
    uint32_t seq;
    uint16_t len;
    uint16_t reserved;
    char payload[MQTT_QUEUE_PAYLOAD_MAX];
} mqtt_queue_entry_t;

typedef struct
{
    uint32_t magic;
    uint32_t version;
    uint32_t sequence;
    uint32_t head;
    uint32_t count;
    uint32_t next_seq;
    mqtt_queue_entry_t entries[MQTT_QUEUE_MAX_ENTRIES];
    uint32_t crc32;
} mqtt_queue_blob_t;

_Static_assert(sizeof(mqtt_queue_blob_t) <= FLASH_PAGE_SIZE,
               "mqtt queue blob must fit in one STM32 flash page");

static mqtt_queue_blob_t s_q;
static uint8_t s_q_loaded = 0U;

static uint32_t crc32_update(uint32_t crc, const uint8_t *data, uint32_t length)
{
    uint32_t index;
    uint8_t bit;

    crc = ~crc;
    for (index = 0U; index < length; index++)
    {
        crc ^= data[index];
        for (bit = 0U; bit < 8U; bit++)
        {
            if ((crc & 1U) != 0U)
            {
                crc = (crc >> 1) ^ 0xEDB88320U;
            }
            else
            {
                crc >>= 1;
            }
        }
    }
    return ~crc;
}

static uint32_t blob_crc(const mqtt_queue_blob_t *blob)
{
    return crc32_update(0U, (const uint8_t *)blob,
                        (uint32_t)offsetof(mqtt_queue_blob_t, crc32));
}

static uint8_t blob_is_valid(const mqtt_queue_blob_t *blob)
{
    if ((blob->magic != MQTT_QUEUE_MAGIC) ||
        (blob->version != MQTT_QUEUE_VERSION) ||
        (blob->head >= MQTT_QUEUE_MAX_ENTRIES) ||
        (blob->count > MQTT_QUEUE_MAX_ENTRIES) ||
        (blob->next_seq == 0U))
    {
        return 0U;
    }
    if (blob->crc32 != blob_crc(blob))
    {
        return 0U;
    }
    return 1U;
}

static void blob_reset(void)
{
    (void)memset(&s_q, 0, sizeof(s_q));
    s_q.magic = MQTT_QUEUE_MAGIC;
    s_q.version = MQTT_QUEUE_VERSION;
    s_q.sequence = 0U;
    s_q.head = 0U;
    s_q.count = 0U;
    s_q.next_seq = 1U;
    s_q.crc32 = blob_crc(&s_q);
}

void mqtt_queue_init(void)
{
    mqtt_queue_blob_t loaded;

    (void)memcpy(&loaded, (const void *)MQTT_QUEUE_PAGE_ADDRESS, sizeof(loaded));
    if (blob_is_valid(&loaded) != 0U)
    {
        s_q = loaded;
    }
    else
    {
        blob_reset();
    }
    s_q_loaded = 1U;
}

static uint8_t erase_page(uint32_t address)
{
    FLASH_EraseInitTypeDef erase_init;
    uint32_t page_error = 0U;
    HAL_StatusTypeDef hal_status;

    erase_init.TypeErase = FLASH_TYPEERASE_PAGES;
    erase_init.Banks = FLASH_BANK_1;
    erase_init.PageAddress = address;
    erase_init.NbPages = 1U;

    HAL_FLASH_Unlock();
    hal_status = HAL_FLASHEx_Erase(&erase_init, &page_error);
    HAL_FLASH_Lock();
    return (hal_status == HAL_OK) ? 1U : 0U;
}

static uint8_t program_blob(uint32_t address, const mqtt_queue_blob_t *blob)
{
    const uint8_t *bytes = (const uint8_t *)blob;
    uint32_t offset;
    HAL_StatusTypeDef hal_status = HAL_OK;

    HAL_FLASH_Unlock();
    for (offset = 0U; offset < sizeof(mqtt_queue_blob_t); offset += 2U)
    {
        uint16_t half_word;

        (void)memcpy(&half_word, &bytes[offset], sizeof(half_word));
        hal_status = HAL_FLASH_Program(FLASH_TYPEPROGRAM_HALFWORD,
                                        address + offset,
                                        (uint64_t)half_word);
        if (hal_status != HAL_OK)
        {
            break;
        }
    }
    HAL_FLASH_Lock();

    if (hal_status != HAL_OK)
    {
        return 0U;
    }
    return (memcmp((const void *)address, blob, sizeof(mqtt_queue_blob_t)) == 0U)
               ? 1U
               : 0U;
}

static uint8_t queue_persist(void)
{
    s_q.sequence++;
    s_q.crc32 = blob_crc(&s_q);
    if (erase_page(MQTT_QUEUE_PAGE_ADDRESS) == 0U)
    {
        return 0U;
    }
    return program_blob(MQTT_QUEUE_PAGE_ADDRESS, &s_q);
}

uint32_t mqtt_queue_peek_next_seq(void)
{
    return s_q.next_seq;
}

uint8_t mqtt_queue_push(const char *payload, uint16_t len)
{
    uint32_t slot;
    mqtt_queue_entry_t *entry;

    if ((payload == 0) || (len == 0U) || (len >= MQTT_QUEUE_PAYLOAD_MAX))
    {
        return 0U;
    }
    if (s_q.count >= MQTT_QUEUE_MAX_ENTRIES)
    {
        return 0U;
    }

    slot = (s_q.head + s_q.count) % MQTT_QUEUE_MAX_ENTRIES;
    entry = &s_q.entries[slot];
    (void)memset(entry, 0, sizeof(*entry));
    entry->seq = s_q.next_seq;
    entry->len = len;
    (void)memcpy(entry->payload, payload, len);
    entry->payload[len] = '\0';

    s_q.next_seq++;
    s_q.count++;
    return queue_persist();
}

uint8_t mqtt_queue_peek_head(uint32_t *seq, char *out, uint16_t out_size,
                             uint16_t *len_out)
{
    const mqtt_queue_entry_t *entry;
    uint16_t copy_len;

    if (s_q.count == 0U)
    {
        return 0U;
    }
    entry = &s_q.entries[s_q.head];
    if (seq != 0)
    {
        *seq = entry->seq;
    }
    if (len_out != 0)
    {
        *len_out = entry->len;
    }
    if ((out != 0) && (out_size > 0U))
    {
        copy_len = (entry->len < (uint16_t)(out_size - 1U))
                       ? entry->len
                       : (uint16_t)(out_size - 1U);
        (void)memcpy(out, entry->payload, copy_len);
        out[copy_len] = '\0';
    }
    return 1U;
}

uint8_t mqtt_queue_get(uint16_t index, uint32_t *seq, char *out,
                       uint16_t out_size, uint16_t *len_out)
{
    const mqtt_queue_entry_t *entry;
    uint16_t copy_len;

    if (index >= s_q.count)
    {
        return 0U;
    }
    entry = &s_q.entries[(s_q.head + index) % MQTT_QUEUE_MAX_ENTRIES];
    if (seq != 0)
    {
        *seq = entry->seq;
    }
    if (len_out != 0)
    {
        *len_out = entry->len;
    }
    if ((out != 0) && (out_size > 0U))
    {
        copy_len = (entry->len < (uint16_t)(out_size - 1U))
                       ? entry->len
                       : (uint16_t)(out_size - 1U);
        (void)memcpy(out, entry->payload, copy_len);
        out[copy_len] = '\0';
    }
    return 1U;
}

uint8_t mqtt_queue_pop_head(void)
{
    if (s_q.count == 0U)
    {
        return 0U;
    }
    (void)memset(&s_q.entries[s_q.head], 0, sizeof(s_q.entries[0]));
    s_q.head = (s_q.head + 1U) % MQTT_QUEUE_MAX_ENTRIES;
    s_q.count--;
    return queue_persist();
}

uint16_t mqtt_queue_depth(void)
{
    return (uint16_t)s_q.count;
}

void mqtt_queue_clear(void)
{
    uint32_t next_seq = s_q.next_seq;

    blob_reset();
    s_q.next_seq = next_seq; /* 事件号保持单调递增，不复用旧序号 */
    (void)queue_persist();
}
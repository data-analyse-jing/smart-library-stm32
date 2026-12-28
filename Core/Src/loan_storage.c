#include "loan_storage.h"
#include "aes_crypto.h"
#include <stdio.h>
#include <string.h>
#include <stddef.h>

#define LOAN_BLOB_MAGIC 0x4C494252U /* "LBBR"，仅用于区分本工程存储块。 */
/*
 * V3：借阅记录增加 due_epoch。
 * V4：LOAN_MAX_RECORDS 从 8 扩到 10，blob 定长数组长度变化。
 * V5：增加读者欠款定长表，支持还书罚金累计与欠款冻结。
 * V6：借阅记录增加 renew_count，支持每本书续借一次的次数持久化。
 * V7：增加预约 FIFO/48 小时保留定长表。
 * V8：增加 FR-B07 图书特殊状态档案定长表。
 * V9：借阅记录增加催还/承诺归还跟进字段。
 * V10：增加最近 16 条演示级审计事件定长表。
 * V11：安全加固（任务书要求 5）——count 起至 audits 结束的载荷段用
 *      AES-128-CTR 加密存储，magic/version/sequence/crc32 保留明文用于选页与校验；
 *      存储密钥由芯片 UID 派生（aes_crypto.c），CRC 按明文计算后再加密载荷。
 */
#define LOAN_BLOB_VERSION 11U

#define LOAN_PAGE_SIZE ((uint32_t)FLASH_PAGE_SIZE)
#define LOAN_PAGE_B_END ((uint32_t)FLASH_BANK1_END)
#define LOAN_PAGE_B_ADDRESS (LOAN_PAGE_B_END - LOAN_PAGE_SIZE + 1U)
#define LOAN_PAGE_A_ADDRESS (LOAN_PAGE_B_ADDRESS - LOAN_PAGE_SIZE)

typedef struct
{
    uint32_t magic;
    uint32_t version;
    uint32_t sequence;
    uint32_t count;
    loan_persist_record_t records[LOAN_MAX_RECORDS];
    uint32_t debt_count;
    loan_debt_record_t debts[LOAN_DEBT_MAX_READERS];
    uint32_t reserve_count;
    loan_reserve_record_t reservations[LOAN_RESERVE_MAX_ENTRIES];
    uint32_t book_status_count;
    loan_book_status_record_t book_statuses[LOAN_BOOK_STATUS_MAX_ENTRIES];
    uint32_t audit_count;
    uint32_t audit_next_seq;
    loan_audit_record_t audits[LOAN_AUDIT_MAX_ENTRIES];
    uint32_t crc32;
} loan_blob_t;

_Static_assert(sizeof(loan_blob_t) <= LOAN_PAGE_SIZE,
               "loan storage blob must fit in one STM32 flash page");

static uint32_t s_active_address = 0U;
static uint32_t s_active_sequence = 0U;
static uint8_t s_has_active = 0U;
/* 页健康状态：0=擦除态（空页），1=校验通过，2=内容损坏/写入中断。 */
static uint8_t s_page_a_state = 0U;
static uint8_t s_page_b_state = 0U;
static uint8_t s_fallback_used = 0U;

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

static uint32_t blob_crc(const loan_blob_t *blob)
{
    return crc32_update(0U,
                        (const uint8_t *)blob,
                        (uint32_t)offsetof(loan_blob_t, crc32));
}

/* 对 Blob 载荷段做 AES-128-CTR 原地加/解密（同一操作）：从 count 到 crc32 之前。 */
static void blob_crypt_payload(loan_blob_t *blob)
{
    uint8_t nonce[8];
    uint32_t offset = (uint32_t)offsetof(loan_blob_t, count);
    uint32_t length = (uint32_t)offsetof(loan_blob_t, crc32) - offset;

    aes_crypto_flash_nonce(blob->sequence, nonce);
    aes128_ctr_xor(aes_crypto_flash_key(), nonce,
                   ((uint8_t *)blob) + offset, length);
}

static uint8_t page_is_valid(uint32_t address, loan_blob_t *blob)
{
    loan_blob_t tmp;

    /* 先把整页拷进 RAM：只有 magic/version/sequence 明文头，其余为密文。 */
    (void)memcpy(&tmp, (const void *)address, sizeof(tmp));

    if ((tmp.magic != LOAN_BLOB_MAGIC) || (tmp.version != LOAN_BLOB_VERSION))
    {
        return 0U;
    }

    /* 用明文头里的 sequence 重算 nonce 并解密载荷；密钥错或密文损坏都会导致校验失败。 */
    blob_crypt_payload(&tmp);

    if ((tmp.count > LOAN_MAX_RECORDS) ||
        (tmp.debt_count > LOAN_DEBT_MAX_READERS) ||
        (tmp.reserve_count > LOAN_RESERVE_MAX_ENTRIES) ||
        (tmp.book_status_count > LOAN_BOOK_STATUS_MAX_ENTRIES) ||
        (tmp.audit_count > LOAN_AUDIT_MAX_ENTRIES))
    {
        return 0U;
    }

    if (tmp.crc32 != blob_crc(&tmp))
    {
        return 0U;
    }

    if (blob != 0)
    {
        (void)memcpy(blob, &tmp, sizeof(tmp));
    }

    return 1U;
}

static uint8_t page_is_erased(uint32_t address)
{
    const uint32_t *words = (const uint32_t *)address;
    uint32_t index;

    /* 整页擦除后为全 0xFF；用前 16 个字判断，避免误把空白页当损坏页。 */
    for (index = 0U; index < 16U; index++)
    {
        if (words[index] != 0xFFFFFFFFU)
        {
            return 0U;
        }
    }

    return 1U;
}

static void scan_active_page(void)
{
    loan_blob_t blob_a;
    loan_blob_t blob_b;
    uint8_t a_valid;
    uint8_t b_valid;

    if (s_has_active != 0U)
    {
        return;
    }

    a_valid = page_is_valid(LOAN_PAGE_A_ADDRESS, &blob_a);
    b_valid = page_is_valid(LOAN_PAGE_B_ADDRESS, &blob_b);
    s_page_a_state = (a_valid != 0U) ? 1U
                      : ((page_is_erased(LOAN_PAGE_A_ADDRESS) != 0U) ? 0U : 2U);
    s_page_b_state = (b_valid != 0U) ? 1U
                      : ((page_is_erased(LOAN_PAGE_B_ADDRESS) != 0U) ? 0U : 2U);
    /*
     * 一页有效、另一页既非有效也非擦除态：视为上次擦写中途掉电留下的坏页，
     * 已回退到上一份完整版本（A/B 双页冗余的作用）。
     */
    s_fallback_used =
        (((s_page_a_state == 1U) && (s_page_b_state == 2U)) ||
         ((s_page_b_state == 1U) && (s_page_a_state == 2U)))
            ? 1U
            : 0U;

    if ((a_valid != 0U) && (b_valid != 0U))
    {
        if (blob_b.sequence > blob_a.sequence)
        {
            s_active_address = LOAN_PAGE_B_ADDRESS;
            s_active_sequence = blob_b.sequence;
        }
        else
        {
            s_active_address = LOAN_PAGE_A_ADDRESS;
            s_active_sequence = blob_a.sequence;
        }
        s_has_active = 1U;
    }
    else if (b_valid != 0U)
    {
        s_active_address = LOAN_PAGE_B_ADDRESS;
        s_active_sequence = blob_b.sequence;
        s_has_active = 1U;
    }
    else if (a_valid != 0U)
    {
        s_active_address = LOAN_PAGE_A_ADDRESS;
        s_active_sequence = blob_a.sequence;
        s_has_active = 1U;
    }
    else
    {
        s_active_address = 0U;
        s_active_sequence = 0U;
        s_has_active = 0U;
    }
}

uint8_t loan_storage_load_all(loan_persist_record_t *records,
                              uint8_t max_count,
                              loan_debt_record_t *debts,
                              uint8_t max_debt_count,
                              loan_reserve_record_t *reservations,
                              uint8_t max_reserve_count,
                              loan_book_status_record_t *book_statuses,
                              uint8_t max_book_status_count,
                              uint32_t *sequence,
                              uint8_t *debt_count,
                              uint8_t *reserve_count,
                              uint8_t *book_status_count)
{
    loan_blob_t blob;
    uint32_t address;
    uint8_t copy_count;
    uint8_t debt_copy_count = 0U;
    uint8_t reserve_copy_count = 0U;
    uint8_t book_status_copy_count = 0U;

    if (debt_count != 0)
    {
        *debt_count = 0U;
    }

    if (reserve_count != 0)
    {
        *reserve_count = 0U;
    }

    if (book_status_count != 0)
    {
        *book_status_count = 0U;
    }

    if ((records == 0) || (max_count == 0U))
    {
        if (sequence != 0)
        {
            *sequence = 0U;
        }
        return 0U;
    }

    scan_active_page();

    if (s_has_active == 0U)
    {
        if (sequence != 0)
        {
            *sequence = 0U;
        }
        return 0U;
    }

    address = s_active_address;
    if (page_is_valid(address, &blob) == 0U)
    {
        if (sequence != 0)
        {
            *sequence = 0U;
        }
        return 0U;
    }

    copy_count = (blob.count < max_count) ? (uint8_t)blob.count : max_count;
    (void)memcpy(records, blob.records, copy_count * sizeof(records[0]));

    if ((debts != 0) && (max_debt_count > 0U))
    {
        debt_copy_count = (blob.debt_count < max_debt_count)
                              ? (uint8_t)blob.debt_count
                              : max_debt_count;
        (void)memcpy(debts, blob.debts,
                     debt_copy_count * sizeof(debts[0]));
        if (debt_count != 0)
        {
            *debt_count = debt_copy_count;
        }
    }

    if ((reservations != 0) && (max_reserve_count > 0U))
    {
        reserve_copy_count = (blob.reserve_count < max_reserve_count)
                                 ? (uint8_t)blob.reserve_count
                                 : max_reserve_count;
        (void)memcpy(reservations, blob.reservations,
                     reserve_copy_count * sizeof(reservations[0]));
        if (reserve_count != 0)
        {
            *reserve_count = reserve_copy_count;
        }
    }

    if ((book_statuses != 0) && (max_book_status_count > 0U))
    {
        book_status_copy_count =
            (blob.book_status_count < max_book_status_count)
                ? (uint8_t)blob.book_status_count
                : max_book_status_count;
        (void)memcpy(book_statuses, blob.book_statuses,
                     book_status_copy_count * sizeof(book_statuses[0]));
        if (book_status_count != 0)
        {
            *book_status_count = book_status_copy_count;
        }
    }

    if (sequence != 0)
    {
        *sequence = blob.sequence;
    }

    return copy_count;
}

uint8_t loan_storage_get_health(uint8_t *a_state,
                                uint8_t *b_state,
                                uint8_t *fallback_used,
                                uint8_t *source_page)
{
    scan_active_page();

    if (a_state != 0)
    {
        *a_state = s_page_a_state;
    }
    if (b_state != 0)
    {
        *b_state = s_page_b_state;
    }
    if (fallback_used != 0)
    {
        *fallback_used = s_fallback_used;
    }
    if (source_page != 0)
    {
        if ((s_has_active != 0U) && (s_active_address == LOAN_PAGE_B_ADDRESS))
        {
            *source_page = 1U; /* B 页 */
        }
        else if ((s_has_active != 0U) && (s_active_address == LOAN_PAGE_A_ADDRESS))
        {
            *source_page = 0U; /* A 页 */
        }
        else
        {
            *source_page = 2U; /* 无有效页 */
        }
    }

    return (s_has_active != 0U) ? 1U : 0U;
}

uint8_t loan_storage_replay_audits(void)
{
    loan_blob_t blob;

    if ((s_has_active == 0U) || (s_active_address == 0U))
    {
        loan_service_import_audits(0, 0U, 0U);
        return 0U;
    }

    if (page_is_valid(s_active_address, &blob) == 0U)
    {
        loan_service_import_audits(0, 0U, 0U);
        return 0U;
    }

    loan_service_import_audits(blob.audits,
                               (uint8_t)blob.audit_count,
                               blob.audit_next_seq);
    return (uint8_t)blob.audit_count;
}

uint8_t loan_storage_load_with_debts(loan_persist_record_t *records,
                                     uint8_t max_count,
                                     loan_debt_record_t *debts,
                                     uint8_t max_debt_count,
                                     uint32_t *sequence,
                                     uint8_t *debt_count)
{
    return loan_storage_load_all(records,
                                 max_count,
                                 debts,
                                 max_debt_count,
                                 0,
                                 0U,
                                 0,
                                 0U,
                                 sequence,
                                 debt_count,
                                 0,
                                 0);
}

uint8_t loan_storage_load(loan_persist_record_t *records,
                          uint8_t max_count,
                          uint32_t *sequence)
{
    return loan_storage_load_with_debts(records, max_count, 0, 0U,
                                        sequence, 0);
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
    if (hal_status != HAL_OK)
    {
        HAL_FLASH_Lock();
        return 0U;
    }

    HAL_FLASH_Lock();
    return 1U;
}

static uint8_t program_blob(uint32_t address, const loan_blob_t *blob)
{
    const uint8_t *bytes = (const uint8_t *)blob;
    uint32_t offset;
    HAL_StatusTypeDef hal_status = HAL_OK;

    HAL_FLASH_Unlock();

    for (offset = 0U; offset < sizeof(loan_blob_t); offset += 2U)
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

    return (memcmp((const void *)address, blob, sizeof(loan_blob_t)) == 0) ? 1U : 0U;
}

uint8_t loan_storage_save_all(const loan_persist_record_t *records,
                             uint8_t count,
                             const loan_debt_record_t *debts,
                             uint8_t debt_count,
                             const loan_reserve_record_t *reservations,
                             uint8_t reserve_count,
                             const loan_book_status_record_t *book_statuses,
                             uint8_t book_status_count)
{
    loan_blob_t blob;
    uint8_t audit_count;
    uint32_t target_address;

    if ((count > LOAN_MAX_RECORDS) ||
        (debt_count > LOAN_DEBT_MAX_READERS) ||
        (reserve_count > LOAN_RESERVE_MAX_ENTRIES) ||
        (book_status_count > LOAN_BOOK_STATUS_MAX_ENTRIES) ||
        ((count > 0U) && (records == 0)) ||
        ((debt_count > 0U) && (debts == 0)) ||
        ((reserve_count > 0U) && (reservations == 0)) ||
        ((book_status_count > 0U) && (book_statuses == 0)))
    {
        return 0U;
    }

    scan_active_page();

    if ((s_has_active == 0U) || (s_active_address == LOAN_PAGE_A_ADDRESS))
    {
        target_address = LOAN_PAGE_B_ADDRESS;
    }
    else
    {
        target_address = LOAN_PAGE_A_ADDRESS;
    }

    (void)memset(&blob, 0, sizeof(blob));
    blob.magic = LOAN_BLOB_MAGIC;
    blob.version = LOAN_BLOB_VERSION;
    blob.sequence = s_active_sequence + 1U;
    blob.count = count;
    blob.debt_count = debt_count;
    blob.reserve_count = reserve_count;
    blob.book_status_count = book_status_count;
    audit_count = loan_service_export_audits(blob.audits,
                                             LOAN_AUDIT_MAX_ENTRIES);
    if (count > 0U)
    {
        (void)memcpy(blob.records, records, count * sizeof(records[0]));
    }
    if (debt_count > 0U)
    {
        (void)memcpy(blob.debts, debts,
                     debt_count * sizeof(debts[0]));
    }
    if (reserve_count > 0U)
    {
        (void)memcpy(blob.reservations, reservations,
                     reserve_count * sizeof(reservations[0]));
    }
    if (book_status_count > 0U)
    {
        (void)memcpy(blob.book_statuses, book_statuses,
                     book_status_count * sizeof(book_statuses[0]));
    }

    blob.audit_count = audit_count;
    blob.audit_next_seq = 1U;
    if (audit_count > 0U)
    {
        uint8_t audit_index;
        uint32_t max_seq = 0U;

        for (audit_index = 0U; audit_index < audit_count; audit_index++)
        {
            if (blob.audits[audit_index].seq > max_seq)
            {
                max_seq = blob.audits[audit_index].seq;
            }
        }
        blob.audit_next_seq = max_seq + 1U;
    }

    blob.crc32 = blob_crc(&blob);
    /* 先按明文算好 CRC 并写入字段，再加密载荷段后写 Flash。 */
    blob_crypt_payload(&blob);

    if (erase_page(target_address) == 0U)
    {
        return 0U;
    }

    if (program_blob(target_address, &blob) == 0U)
    {
        return 0U;
    }

    s_active_address = target_address;
    s_active_sequence = blob.sequence;
    s_has_active = 1U;
    if (target_address == LOAN_PAGE_A_ADDRESS)
    {
        s_page_a_state = 1U;
        /* 写 A 成功仍保留旧 B（有效或坏页），是否回退由下次上电扫描判定。 */
    }
    else
    {
        s_page_b_state = 1U;
    }
    return 1U;
}

uint8_t loan_storage_save_with_debts(const loan_persist_record_t *records,
                                     uint8_t count,
                                     const loan_debt_record_t *debts,
                                     uint8_t debt_count)
{
    return loan_storage_save_all(records,
                                 count,
                                 debts,
                                 debt_count,
                                 0,
                                 0U,
                                 0,
                                 0U);
}

uint8_t loan_storage_save(const loan_persist_record_t *records, uint8_t count)
{
    /* 兼容旧调用；新业务应使用 save_all，避免把欠款、预约和图书状态写成空表。 */
    return loan_storage_save_all(records, count, 0, 0U, 0, 0U, 0, 0U);
}

/* 串口命令 FLASH_RAW 的证据输出：打印当前有效页原始密文前 48 字节。 */
void loan_storage_dump_raw(void)
{
    uint8_t a_state = 0U;
    uint8_t b_state = 0U;
    uint8_t fallback = 0U;
    uint8_t source = 0U;
    uint32_t address;
    const uint8_t *raw;
    uint32_t i;

    (void)loan_storage_get_health(&a_state, &b_state, &fallback, &source);
    printf("FLASH_ENC algo=AES-128-CTR blob_version=%u page_a=%u page_b=%u source=%u fallback=%u seq=%lu\r\n",
           (unsigned int)LOAN_BLOB_VERSION,
           (unsigned int)a_state,
           (unsigned int)b_state,
           (unsigned int)source,
           (unsigned int)fallback,
           (unsigned long)s_active_sequence);
    if (s_has_active == 0U)
    {
        printf("FLASH_RAW page=NONE\r\n");
        return;
    }
    address = s_active_address;
    raw = (const uint8_t *)address;
    printf("FLASH_RAW addr=0x%08lX bytes=", (unsigned long)address);
    for (i = 0U; i < 48U; i++)
    {
        printf("%02X", (unsigned int)raw[i]);
    }
    printf("\r\n");
}

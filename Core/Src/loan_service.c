#include "loan_service.h"
#include <string.h>

typedef struct
{
    uint8_t uid[LOAN_UID_LEN];
    const char *book_id;
    uint16_t price_x10;
} book_record_t;

typedef struct
{
    uint8_t used;
    uint8_t book_uid[LOAN_UID_LEN];
    const char *book_id;
    char owner_id[LOAN_READER_ID_LEN];
    uint32_t borrow_tick;
    uint32_t borrow_epoch;
    uint32_t due_epoch;
    uint32_t last_contact_epoch;
    uint32_t promised_return_epoch;
    uint32_t next_followup_epoch;
    uint8_t renew_count;
    uint8_t followup_state;
    uint8_t contact_count;
} loan_record_t;

/*
 * 演示用图书 UID 表：B000001 为前期已实测卡，B000002-B000006 为 2026-12-25 新采集白卡。
 * 后续应替换为 SD/Flash 中的书目表，并增加 AFI/应用族字节区分卡类型。
 */
static const book_record_t s_book_table[] =
{
    {
        {0x23U, 0xFBU, 0x27U, 0x6BU},
        "B000001",
        420U
    },
    {
        {0xC3U, 0xA7U, 0xDCU, 0xC4U},
        "B000002",
        455U
    },
    {
        {0xC1U, 0x59U, 0x7DU, 0x9CU},
        "B000003",
        380U
    },
    {
        {0x45U, 0x2AU, 0x7EU, 0xF3U},
        "B000004",
        520U
    },
    {
        {0x8DU, 0x71U, 0xB5U, 0xE1U},
        "B000005",
        365U
    },
    {
        {0xFEU, 0x45U, 0x1EU, 0x33U},
        "B000006",
        480U
    }
};

static loan_record_t s_loan_records[LOAN_MAX_RECORDS];
static loan_debt_record_t s_debt_records[LOAN_DEBT_MAX_READERS];
static loan_reserve_record_t s_reserve_records[LOAN_RESERVE_MAX_ENTRIES];
static loan_book_status_record_t s_book_status_records[LOAN_BOOK_STATUS_MAX_ENTRIES];
static loan_audit_record_t s_audit_records[LOAN_AUDIT_MAX_ENTRIES];
static uint8_t s_audit_count = 0U;
static uint32_t s_audit_next_seq = 1U;
static char s_last_cancel_readers[LOAN_RESERVE_MAX_ENTRIES][LOAN_READER_ID_LEN];
static uint8_t s_last_cancel_status[LOAN_RESERVE_MAX_ENTRIES];
static uint8_t s_last_cancel_count = 0U;

/*
 * 兼容模块尚未实现完整 HALT/移卡检测。
 * 一次借还成功后的短时间内，同一 UID 若被 RF 会话恢复重复读到，不重复改账。
 * 该时间是射频演示去抖阈值，不是任务书要求的 30 秒业务误操作确认。[参考值-非验收线]
 */
#define LOAN_RF_RETRY_GUARD_MS 2500U
static uint8_t s_last_mutation_uid[LOAN_UID_LEN] = {0U};
static uint32_t s_last_mutation_tick = 0U;
static uint8_t s_has_mutation_guard = 0U;

static uint8_t s_renew_pending = 0U;
static uint8_t s_renew_uid[LOAN_UID_LEN] = {0U};
static char s_renew_reader_id[LOAN_READER_ID_LEN] = {0};
static uint32_t s_renew_start_tick = 0U;

static uint8_t s_reserve_pending = 0U;
static uint8_t s_reserve_uid[LOAN_UID_LEN] = {0U};
static char s_reserve_reader_id[LOAN_READER_ID_LEN] = {0};
static uint32_t s_reserve_start_tick = 0U;

static uint8_t uid_equal(const uint8_t *uid_a, const uint8_t *uid_b)
{
    uint8_t index;

    for (index = 0U; index < LOAN_UID_LEN; index++)
    {
        if (uid_a[index] != uid_b[index])
        {
            return 0U;
        }
    }

    return 1U;
}

static uint8_t reader_id_equal(const char *reader_a, const char *reader_b)
{
    if ((reader_a == 0) || (reader_b == 0))
    {
        return 0U;
    }

    return (strncmp(reader_a, reader_b, LOAN_READER_ID_LEN) == 0) ? 1U : 0U;
}

static int32_t find_book_index(const uint8_t uid[LOAN_UID_LEN])
{
    uint32_t index;

    if (uid == 0)
    {
        return -1;
    }

    for (index = 0U;
         index < (sizeof(s_book_table) / sizeof(s_book_table[0]));
         index++)
    {
        if (uid_equal(uid, s_book_table[index].uid) != 0U)
        {
            return (int32_t)index;
        }
    }

    return -1;
}

static int32_t find_book_index_by_id(const char *book_id)
{
    uint32_t index;

    if (book_id == 0)
    {
        return -1;
    }

    for (index = 0U;
         index < (sizeof(s_book_table) / sizeof(s_book_table[0]));
         index++)
    {
        if (strncmp(s_book_table[index].book_id,
                    book_id,
                    LOAN_BOOK_ID_LEN) == 0)
        {
            return (int32_t)index;
        }
    }

    return -1;
}

static int32_t find_loan_slot_by_uid(const uint8_t uid[LOAN_UID_LEN])
{
    uint8_t index;

    for (index = 0U; index < LOAN_MAX_RECORDS; index++)
    {
        if ((s_loan_records[index].used != 0U) &&
            (uid_equal(uid, s_loan_records[index].book_uid) != 0U))
        {
            return (int32_t)index;
        }
    }

    return -1;
}

static int32_t find_active_loan_slot_by_book_id(const char *book_id)
{
    uint8_t index;

    if (book_id == 0)
    {
        return -1;
    }

    for (index = 0U; index < LOAN_MAX_RECORDS; index++)
    {
        if ((s_loan_records[index].used != 0U) &&
            (strncmp(s_loan_records[index].book_id,
                     book_id,
                     LOAN_BOOK_ID_LEN) == 0))
        {
            return (int32_t)index;
        }
    }

    return -1;
}

static uint8_t rf_guard_blocks(const uint8_t uid[LOAN_UID_LEN], uint32_t now_ms)
{
    if ((s_has_mutation_guard != 0U) &&
        (uid_equal(uid, s_last_mutation_uid) != 0U) &&
        ((now_ms - s_last_mutation_tick) < LOAN_RF_RETRY_GUARD_MS))
    {
        return 1U;
    }

    return 0U;
}

static void remember_mutation(const uint8_t uid[LOAN_UID_LEN], uint32_t now_ms)
{
    uint8_t index;

    for (index = 0U; index < LOAN_UID_LEN; index++)
    {
        s_last_mutation_uid[index] = uid[index];
    }
    s_last_mutation_tick = now_ms;
    s_has_mutation_guard = 1U;
}

static void copy_id(char *destination, uint32_t capacity, const char *source);

static void clear_renew_confirm(void)
{
    s_renew_pending = 0U;
    (void)memset(s_renew_uid, 0, sizeof(s_renew_uid));
    s_renew_reader_id[0] = '\0';
    s_renew_start_tick = 0U;
}

static void arm_renew_confirm(const uint8_t uid[LOAN_UID_LEN],
                             const char *reader_id,
                             uint32_t now_ms)
{
    uint8_t index;

    s_renew_pending = 1U;
    for (index = 0U; index < LOAN_UID_LEN; index++)
    {
        s_renew_uid[index] = uid[index];
    }
    copy_id(s_renew_reader_id, sizeof(s_renew_reader_id), reader_id);
    s_renew_start_tick = now_ms;
}

static uint8_t renew_confirm_matches(const uint8_t uid[LOAN_UID_LEN],
                                     const char *reader_id,
                                     uint32_t now_ms)
{
    uint32_t elapsed_ms;

    if ((s_renew_pending == 0U) || (uid == 0) || (reader_id == 0))
    {
        return 0U;
    }

    elapsed_ms = now_ms - s_renew_start_tick;
    if (elapsed_ms > LOAN_RENEW_CONFIRM_MS)
    {
        clear_renew_confirm();
        return 0U;
    }

    if ((uid_equal(uid, s_renew_uid) == 0U) ||
        (strncmp(reader_id,
                 s_renew_reader_id,
                 LOAN_READER_ID_LEN) != 0))
    {
        return 0U;
    }

    return 1U;
}

static uint32_t calc_due_epoch(uint32_t borrow_epoch);
static uint8_t effective_book_state(int32_t book_index);

static void copy_id(char *destination, uint32_t capacity, const char *source)
{
    if ((destination == 0) || (capacity == 0U))
    {
        return;
    }

    if (source == 0)
    {
        destination[0] = '\0';
        return;
    }

    (void)strncpy(destination, source, capacity - 1U);
    destination[capacity - 1U] = '\0';
}

static loan_result_t make_result(loan_result_code_t code,
                                 const char *book_id,
                                 const char *reader_id,
                                 const char *owner_id,
                                 uint32_t borrow_tick,
                                 uint32_t borrow_epoch)
{
    loan_result_t result;

    (void)memset(&result, 0, sizeof(result));
    result.code = code;
    copy_id(result.book_id, sizeof(result.book_id), book_id);
    copy_id(result.reader_id, sizeof(result.reader_id), reader_id);
    copy_id(result.owner_id, sizeof(result.owner_id), owner_id);
    result.borrow_tick = borrow_tick;
    result.borrow_epoch = borrow_epoch;
    result.due_epoch = calc_due_epoch(borrow_epoch);
    return result;
}

static void audit_append(uint32_t epoch,
                         uint8_t audit_type,
                         uint8_t action_code,
                         uint8_t result_code,
                         const char *book_id,
                         const char *reader_id,
                         uint32_t amount_x10,
                         uint8_t extra)
{
    uint8_t slot;

    if (s_audit_count < LOAN_AUDIT_MAX_ENTRIES)
    {
        slot = s_audit_count;
        s_audit_count++;
    }
    else
    {
        /* 定长环形表：容量满后覆盖最旧一条；业务层仍不提供单条修改/删除 API。 */
        slot = (uint8_t)((s_audit_next_seq - 1U) % LOAN_AUDIT_MAX_ENTRIES);
    }

    (void)memset(&s_audit_records[slot], 0, sizeof(s_audit_records[slot]));
    s_audit_records[slot].seq = s_audit_next_seq;
    s_audit_records[slot].epoch = epoch;
    s_audit_records[slot].amount_x10 = amount_x10;
    s_audit_records[slot].audit_type = audit_type;
    s_audit_records[slot].action_code = action_code;
    s_audit_records[slot].result_code = result_code;
    s_audit_records[slot].extra = extra;
    copy_id(s_audit_records[slot].book_id,
            sizeof(s_audit_records[slot].book_id), book_id);
    copy_id(s_audit_records[slot].reader_id,
            sizeof(s_audit_records[slot].reader_id), reader_id);

    s_audit_next_seq++;
}

static uint32_t calc_due_epoch_with_days(uint32_t borrow_epoch,
                                         uint16_t loan_days)
{
    if ((borrow_epoch == 0U) || (loan_days == 0U))
    {
        return 0U;
    }

    return borrow_epoch +
           ((uint32_t)loan_days * LOAN_SECONDS_PER_DAY);
}

static uint32_t calc_due_epoch(uint32_t borrow_epoch)
{
    /* 仅用于旧记录缺少 due_epoch 时的兼容补算，按学生 30 天处理。 */
    return calc_due_epoch_with_days(borrow_epoch,
                                    LOAN_STUDENT_LOAN_DAYS);
}

static uint8_t max_count_for_reader_type(uint8_t reader_type)
{
    if (reader_type == LOAN_READER_TEACHER)
    {
        return LOAN_TEACHER_MAX_COUNT;
    }

    return LOAN_STUDENT_MAX_COUNT;
}

static uint16_t loan_days_for_reader_type(uint8_t reader_type)
{
    if (reader_type == LOAN_READER_TEACHER)
    {
        return LOAN_TEACHER_LOAN_DAYS;
    }

    return LOAN_STUDENT_LOAN_DAYS;
}

static uint32_t calendar_day_index(uint32_t epoch_value)
{
    return epoch_value / LOAN_SECONDS_PER_DAY;
}

/*
 * 图书馆按“应还日期”计超期天数：应还当天归还不算超期，
 * 跨到下一个本地日期计 1 天。这里的 epoch 与 RTC 格式化使用同一套本地秒基准。
 */
static uint8_t is_calendar_overdue(uint32_t due_epoch, uint32_t now_epoch)
{
    if ((due_epoch == 0U) || (now_epoch == 0U))
    {
        return 0U;
    }

    return (calendar_day_index(now_epoch) >
            calendar_day_index(due_epoch)) ? 1U : 0U;
}

static uint16_t calc_overdue_days(uint32_t due_epoch, uint32_t return_epoch)
{
    uint32_t due_day;
    uint32_t return_day;
    uint32_t days;

    if (is_calendar_overdue(due_epoch, return_epoch) == 0U)
    {
        return 0U;
    }

    due_day = calendar_day_index(due_epoch);
    return_day = calendar_day_index(return_epoch);
    days = return_day - due_day;

    if (days > 65535U)
    {
        days = 65535U;
    }

    return (uint16_t)days;
}

static uint8_t count_active_for_reader(const char *reader_id)
{
    uint8_t index;
    uint8_t count = 0U;

    for (index = 0U; index < LOAN_MAX_RECORDS; index++)
    {
        if ((s_loan_records[index].used != 0U) &&
            (strncmp(s_loan_records[index].owner_id,
                     reader_id,
                     LOAN_READER_ID_LEN) == 0))
        {
            count++;
        }
    }

    return count;
}

static int32_t find_debt_index(const char *reader_id)
{
    uint8_t index;

    if ((reader_id == 0) || (reader_id[0] == '\0'))
    {
        return -1;
    }

    for (index = 0U; index < LOAN_DEBT_MAX_READERS; index++)
    {
        if ((s_debt_records[index].used != 0U) &&
            (strncmp(s_debt_records[index].reader_id,
                     reader_id,
                     LOAN_READER_ID_LEN) == 0))
        {
            return (int32_t)index;
        }
    }

    return -1;
}

static int32_t get_or_create_debt_index(const char *reader_id)
{
    int32_t debt_index;
    uint8_t index;

    debt_index = find_debt_index(reader_id);
    if (debt_index >= 0)
    {
        return debt_index;
    }

    for (index = 0U; index < LOAN_DEBT_MAX_READERS; index++)
    {
        if (s_debt_records[index].used == 0U)
        {
            (void)memset(&s_debt_records[index], 0,
                         sizeof(s_debt_records[index]));
            s_debt_records[index].used = 1U;
            copy_id(s_debt_records[index].reader_id,
                    sizeof(s_debt_records[index].reader_id),
                    reader_id);
            s_debt_records[index].debt_x10 = 0U;
            return (int32_t)index;
        }
    }

    return -1;
}

static uint32_t add_reader_fine(const char *reader_id, uint32_t fine_x10)
{
    int32_t debt_index;

    if ((reader_id == 0) || (fine_x10 == 0U))
    {
        return loan_service_get_debt(reader_id);
    }

    debt_index = get_or_create_debt_index(reader_id);
    if (debt_index < 0)
    {
        /* 演示白名单只有两名读者；表满时不丢本次罚金，返回值由上层打印告警。 */
        return UINT32_MAX;
    }

    if (s_debt_records[debt_index].debt_x10 >
        (UINT32_MAX - fine_x10))
    {
        s_debt_records[debt_index].debt_x10 = UINT32_MAX;
    }
    else
    {
        s_debt_records[debt_index].debt_x10 += fine_x10;
    }

    return s_debt_records[debt_index].debt_x10;
}

static int32_t find_reader_overdue(const char *reader_id, uint32_t now_epoch)
{
    uint8_t index;

    if ((reader_id == 0) || (now_epoch == 0U))
    {
        return -1;
    }

    for (index = 0U; index < LOAN_MAX_RECORDS; index++)
    {
        uint32_t due_epoch = s_loan_records[index].due_epoch;

        if ((s_loan_records[index].used != 0U) &&
            (strncmp(s_loan_records[index].owner_id,
                     reader_id,
                     LOAN_READER_ID_LEN) == 0) &&
            (is_calendar_overdue(due_epoch, now_epoch) != 0U))
        {
            return (int32_t)index;
        }
    }

    return -1;
}

static int32_t find_reserve_index(const uint8_t uid[LOAN_UID_LEN],
                                  const char *reader_id,
                                  uint8_t status)
{
    uint8_t index;

    for (index = 0U; index < LOAN_RESERVE_MAX_ENTRIES; index++)
    {
        if ((s_reserve_records[index].used == 0U) ||
            (!uid_equal(s_reserve_records[index].book_uid, uid)) ||
            (!reader_id_equal(s_reserve_records[index].reader_id, reader_id)))
        {
            continue;
        }

        if ((status == 0U) || (s_reserve_records[index].status == status))
        {
            return (int32_t)index;
        }
    }

    return -1;
}

static int32_t find_book_reserve_index(const uint8_t uid[LOAN_UID_LEN],
                                       uint8_t status)
{
    uint8_t index;

    /* 数组按预约先后写入，取第一个匹配项即可形成 FIFO。 */
    for (index = 0U; index < LOAN_RESERVE_MAX_ENTRIES; index++)
    {
        if ((s_reserve_records[index].used != 0U) &&
            uid_equal(s_reserve_records[index].book_uid, uid) &&
            (s_reserve_records[index].status == status))
        {
            return (int32_t)index;
        }
    }

    return -1;
}

static int32_t find_free_reserve_index(void)
{
    uint8_t index;

    for (index = 0U; index < LOAN_RESERVE_MAX_ENTRIES; index++)
    {
        if (s_reserve_records[index].used == 0U)
        {
            return (int32_t)index;
        }
    }

    return -1;
}

static void remove_reservation_at(uint8_t index)
{
    uint8_t next_index;

    /* 删除后整体前移，保证数组顺序就是预约 FIFO 顺序。 */
    for (next_index = index;
         next_index < (LOAN_RESERVE_MAX_ENTRIES - 1U);
         next_index++)
    {
        s_reserve_records[next_index] =
            s_reserve_records[next_index + 1U];
    }

    (void)memset(&s_reserve_records[LOAN_RESERVE_MAX_ENTRIES - 1U],
                 0,
                 sizeof(s_reserve_records[0]));
}

static uint8_t count_queued_reservations(const uint8_t uid[LOAN_UID_LEN])
{
    uint8_t index;
    uint8_t count = 0U;

    for (index = 0U; index < LOAN_RESERVE_MAX_ENTRIES; index++)
    {
        if ((s_reserve_records[index].used != 0U) &&
            uid_equal(s_reserve_records[index].book_uid, uid) &&
            (s_reserve_records[index].status == LOAN_RESERVE_STATUS_QUEUED))
        {
            count++;
        }
    }

    return count;
}

static void clear_reserve_confirm(void)
{
    s_reserve_pending = 0U;
    (void)memset(s_reserve_uid, 0, sizeof(s_reserve_uid));
    s_reserve_reader_id[0] = '\0';
    s_reserve_start_tick = 0U;
}

static uint8_t reserve_confirm_matches(const uint8_t uid[LOAN_UID_LEN],
                                       const char *reader_id,
                                       uint32_t now_ms)
{
    if ((s_reserve_pending == 0U) ||
        (!uid_equal(s_reserve_uid, uid)) ||
        (!reader_id_equal(s_reserve_reader_id, reader_id)))
    {
        return 0U;
    }

    if ((now_ms - s_reserve_start_tick) > LOAN_RESERVE_CONFIRM_MS)
    {
        clear_reserve_confirm();
        return 0U;
    }

    return 1U;
}

static void arm_reserve_confirm(const uint8_t uid[LOAN_UID_LEN],
                                const char *reader_id,
                                uint32_t now_ms)
{
    s_reserve_pending = 1U;
    (void)memcpy(s_reserve_uid, uid, LOAN_UID_LEN);
    copy_id(s_reserve_reader_id,
            sizeof(s_reserve_reader_id),
            reader_id);
    s_reserve_start_tick = now_ms;
}

static int32_t promote_next_reservation(const uint8_t uid[LOAN_UID_LEN],
                                        uint32_t now_epoch)
{
    int32_t reserve_index;

    if (find_book_reserve_index(uid, LOAN_RESERVE_STATUS_HELD) >= 0)
    {
        return -1;
    }

    reserve_index = find_book_reserve_index(uid, LOAN_RESERVE_STATUS_QUEUED);
    if (reserve_index < 0)
    {
        return -1;
    }

    s_reserve_records[reserve_index].status = LOAN_RESERVE_STATUS_HELD;
    s_reserve_records[reserve_index].hold_epoch = now_epoch;
    s_reserve_records[reserve_index].expire_epoch =
        (now_epoch != 0U) ? (now_epoch + LOAN_RESERVE_HOLD_SECONDS) : 0U;
    return reserve_index;
}

uint8_t loan_service_refresh_reservations(uint32_t now_epoch)
{
    uint8_t changed = 0U;
    uint8_t index;
    uint8_t uid[LOAN_UID_LEN];
    int32_t book_index;
    int32_t loan_index;
    int32_t promoted_index;
    uint8_t current_state;
    uint8_t restart;

    if (now_epoch == 0U)
    {
        return 0U;
    }

    /* 超时 HELD：删除当前保留，并把同一本书的下一位 QUEUED 提升为 HELD。 */
    do
    {
        restart = 0U;
        for (index = 0U; index < LOAN_RESERVE_MAX_ENTRIES; index++)
        {
            if ((s_reserve_records[index].used == 0U) ||
                (s_reserve_records[index].status != LOAN_RESERVE_STATUS_HELD) ||
                (s_reserve_records[index].expire_epoch == 0U) ||
                (now_epoch < s_reserve_records[index].expire_epoch))
            {
                continue;
            }

            (void)memcpy(uid, s_reserve_records[index].book_uid, LOAN_UID_LEN);
            remove_reservation_at(index);
            (void)promote_next_reservation(uid, now_epoch);
            changed++;
            restart = 1U;
            break;
        }
    } while (restart != 0U);

    /*
     * 异常恢复：若 QUEUED 对应的书已无在借记录，且当前不存在 HELD，
     * 让队首进入 48 小时保留。该分支只把 QUEUED 改成 HELD，不删除或移动
     * 数组元素，因此单次顺序扫描即可。若已有 HELD，后续 QUEUED 必须继续排队，
     * 不能无条件 restart，否则同一 QUEUED 会让刷新函数永久循环。
     */
    for (index = 0U; index < LOAN_RESERVE_MAX_ENTRIES; index++)
    {
        if ((s_reserve_records[index].used == 0U) ||
            (s_reserve_records[index].status != LOAN_RESERVE_STATUS_QUEUED))
        {
            continue;
        }

        (void)memcpy(uid, s_reserve_records[index].book_uid, LOAN_UID_LEN);
        book_index = find_book_index(uid);
        current_state = effective_book_state(book_index);
        if ((current_state == LOAN_BOOK_STATE_DAMAGED) ||
            (current_state == LOAN_BOOK_STATE_LOST) ||
            (current_state == LOAN_BOOK_STATE_WITHDRAWN))
        {
            continue;
        }

        loan_index = find_loan_slot_by_uid(uid);
        if (loan_index >= 0)
        {
            continue;
        }

        promoted_index = promote_next_reservation(uid, now_epoch);
        if (promoted_index >= 0)
        {
            changed++;
        }
    }

    return changed;
}

void loan_service_init(void)
{
    (void)memset(s_loan_records, 0, sizeof(s_loan_records));
    (void)memset(s_debt_records, 0, sizeof(s_debt_records));
    (void)memset(s_reserve_records, 0, sizeof(s_reserve_records));
    (void)memset(s_book_status_records, 0, sizeof(s_book_status_records));
    (void)memset(s_audit_records, 0, sizeof(s_audit_records));
    s_audit_count = 0U;
    s_audit_next_seq = 1U;
    (void)memset(s_last_cancel_readers, 0, sizeof(s_last_cancel_readers));
    (void)memset(s_last_cancel_status, 0, sizeof(s_last_cancel_status));
    s_last_cancel_count = 0U;
    (void)memset(s_last_mutation_uid, 0, sizeof(s_last_mutation_uid));
    s_last_mutation_tick = 0U;
    s_has_mutation_guard = 0U;
    clear_renew_confirm();
    clear_reserve_confirm();
}

uint8_t loan_service_is_book_uid(const uint8_t uid[LOAN_UID_LEN])
{
    return (find_book_index(uid) >= 0) ? 1U : 0U;
}

uint8_t loan_service_get_known_book_count(void)
{
    return (uint8_t)(sizeof(s_book_table) / sizeof(s_book_table[0]));
}

const char *loan_service_get_known_book_id(uint8_t index)
{
    if (index >= (sizeof(s_book_table) / sizeof(s_book_table[0])))
    {
        return "--";
    }

    return s_book_table[index].book_id;
}

uint16_t loan_service_get_book_price_x10(const char *book_id)
{
    int32_t book_index = find_book_index_by_id(book_id);

    if (book_index < 0)
    {
        return 0U;
    }

    return s_book_table[book_index].price_x10;
}

static int32_t find_book_status_index_by_uid(const uint8_t uid[LOAN_UID_LEN])
{
    uint8_t index;

    for (index = 0U; index < LOAN_BOOK_STATUS_MAX_ENTRIES; index++)
    {
        if ((s_book_status_records[index].used != 0U) &&
            uid_equal(s_book_status_records[index].book_uid, uid) != 0U)
        {
            return (int32_t)index;
        }
    }

    return -1;
}

/*
 * 遗失/报废是终态处置：不能再把 QUEUED 提升成 HELD。
 * 倒序删除并记录被取消读者，供应用层输出“预约因图书处置被取消”。
 */
static uint8_t cancel_all_reservations_for_uid(const uint8_t uid[LOAN_UID_LEN])
{
    int16_t index;
    uint8_t canceled = 0U;

    s_last_cancel_count = 0U;
    (void)memset(s_last_cancel_readers, 0, sizeof(s_last_cancel_readers));
    (void)memset(s_last_cancel_status, 0, sizeof(s_last_cancel_status));

    for (index = (int16_t)(LOAN_RESERVE_MAX_ENTRIES - 1U); index >= 0; index--)
    {
        uint8_t removed_status;

        if ((s_reserve_records[index].used == 0U) ||
            (uid_equal(s_reserve_records[index].book_uid, uid) == 0U))
        {
            continue;
        }

        removed_status = s_reserve_records[index].status;
        if (s_last_cancel_count < LOAN_RESERVE_MAX_ENTRIES)
        {
            copy_id(s_last_cancel_readers[s_last_cancel_count],
                    LOAN_READER_ID_LEN,
                    s_reserve_records[index].reader_id);
            s_last_cancel_status[s_last_cancel_count] = removed_status;
            s_last_cancel_count++;
        }

        if ((s_reserve_pending != 0U) &&
            uid_equal(s_reserve_uid, uid) &&
            reader_id_equal(s_reserve_reader_id,
                            s_reserve_records[index].reader_id))
        {
            clear_reserve_confirm();
        }

        remove_reservation_at((uint8_t)index);
        canceled++;
    }

    return canceled;
}

uint8_t loan_service_get_last_cancel_count(void)
{
    return s_last_cancel_count;
}

const char *loan_service_get_last_cancel_reader(uint8_t index)
{
    if (index >= s_last_cancel_count)
    {
        return "--";
    }

    return s_last_cancel_readers[index];
}

uint8_t loan_service_get_last_cancel_status(uint8_t index)
{
    if (index >= s_last_cancel_count)
    {
        return 0U;
    }

    return s_last_cancel_status[index];
}

static uint8_t effective_book_state(int32_t book_index)
{
    int32_t status_index;
    const uint8_t *uid;

    if ((book_index < 0) ||
        (book_index >= (int32_t)(sizeof(s_book_table) /
                                 sizeof(s_book_table[0]))))
    {
        return 0U;
    }

    uid = s_book_table[book_index].uid;
    status_index = find_book_status_index_by_uid(uid);
    if (status_index >= 0)
    {
        uint8_t stored_state = s_book_status_records[status_index].state;

        if ((stored_state == LOAN_BOOK_STATE_LOST) ||
            (stored_state == LOAN_BOOK_STATE_DAMAGED) ||
            (stored_state == LOAN_BOOK_STATE_WITHDRAWN))
        {
            return stored_state;
        }
    }

    if (find_loan_slot_by_uid(uid) >= 0)
    {
        return LOAN_BOOK_STATE_BORROWED;
    }

    if (find_book_reserve_index(uid, LOAN_RESERVE_STATUS_HELD) >= 0)
    {
        return LOAN_BOOK_STATE_HELD;
    }

    return LOAN_BOOK_STATE_AVAILABLE;
}

uint8_t loan_service_get_book_state_by_uid(const uint8_t uid[LOAN_UID_LEN],
                                           uint8_t *state)
{
    int32_t book_index;

    if ((uid == 0) || (state == 0))
    {
        return 0U;
    }

    book_index = find_book_index(uid);
    if (book_index < 0)
    {
        return 0U;
    }

    *state = effective_book_state(book_index);
    return 1U;
}

uint8_t loan_service_get_book_state_by_id(const char *book_id,
                                          uint8_t *state)
{
    int32_t book_index;

    if ((book_id == 0) || (state == 0))
    {
        return 0U;
    }

    book_index = find_book_index_by_id(book_id);
    if (book_index < 0)
    {
        return 0U;
    }

    *state = effective_book_state(book_index);
    return 1U;
}

loan_result_t loan_service_borrow(const uint8_t uid[LOAN_UID_LEN],
                                 const char *reader_id,
                                 uint8_t reader_type,
                                 uint32_t now_ms,
                                 uint32_t now_epoch)
{
    int32_t book_index;
    int32_t loan_index;
    int32_t overdue_index;
    uint8_t slot_index;
    uint8_t active_count;
    uint8_t max_count;
    uint16_t loan_days;
    uint32_t current_debt;
    int32_t held_index;
    uint8_t holder_pickup;
    loan_result_t rule_result;

    if ((uid == 0) || (reader_id == 0) || (reader_id[0] == '\0'))
    {
        return make_result(LOAN_RESULT_READER_REQUIRED, "--", reader_id, "--", 0U, 0U);
    }

    max_count = max_count_for_reader_type(reader_type);
    loan_days = loan_days_for_reader_type(reader_type);
    holder_pickup = 0U;

    book_index = find_book_index(uid);
    if (book_index < 0)
    {
        return make_result(LOAN_RESULT_BOOK_NOT_FOUND, "--", reader_id, "--", 0U, 0U);
    }

    if (rf_guard_blocks(uid, now_ms) != 0U)
    {
        return make_result(LOAN_RESULT_RF_GUARD,
                           s_book_table[book_index].book_id,
                           reader_id,
                           "--",
                           0U,
                           0U);
    }

    {
        uint8_t book_state = effective_book_state(book_index);

        if ((book_state == LOAN_BOOK_STATE_LOST) ||
            (book_state == LOAN_BOOK_STATE_DAMAGED) ||
            (book_state == LOAN_BOOK_STATE_WITHDRAWN))
        {
            loan_result_t blocked_result =
                make_result(LOAN_RESULT_BOOK_STATE_BLOCKED,
                            s_book_table[book_index].book_id,
                            reader_id,
                            "--",
                            0U,
                            now_epoch);
            blocked_result.new_book_state = book_state;
            return blocked_result;
        }
    }

    loan_index = find_loan_slot_by_uid(uid);
    if (loan_index >= 0)
    {
        loan_result_t already_result =
            make_result(LOAN_RESULT_ALREADY_LOANED,
                        s_book_table[book_index].book_id,
                        reader_id,
                        s_loan_records[loan_index].owner_id,
                        s_loan_records[loan_index].borrow_tick,
                        s_loan_records[loan_index].borrow_epoch);
        already_result.due_epoch = s_loan_records[loan_index].due_epoch;
        return already_result;
    }

    /* 书已在馆时，HELD 是还书后为首位预约人锁定的取书保留。 */
    held_index = find_book_reserve_index(uid, LOAN_RESERVE_STATUS_HELD);
    if (held_index >= 0)
    {
        if (!reader_id_equal(s_reserve_records[held_index].reader_id,
                             reader_id))
        {
            loan_result_t held_result =
                make_result(LOAN_RESULT_RESERVE_HELD,
                            s_book_table[book_index].book_id,
                            reader_id,
                            s_reserve_records[held_index].reader_id,
                            0U,
                            now_epoch);
            copy_id(held_result.reserve_reader_id,
                    sizeof(held_result.reserve_reader_id),
                    s_reserve_records[held_index].reader_id);
            held_result.hold_epoch = s_reserve_records[held_index].hold_epoch;
            held_result.hold_expire_epoch =
                s_reserve_records[held_index].expire_epoch;
            held_result.reservation_status = LOAN_RESERVE_STATUS_HELD;
            return held_result;
        }

        holder_pickup = 1U;
    }

    current_debt = loan_service_get_debt(reader_id);
    if (current_debt > LOAN_DEBT_BLOCK_X10)
    {
        rule_result = make_result(LOAN_RESULT_READER_DEBT,
                                  s_book_table[book_index].book_id,
                                  reader_id,
                                  reader_id,
                                  0U,
                                  0U);
        rule_result.debt_x10 = current_debt;
        return rule_result;
    }

    overdue_index = find_reader_overdue(reader_id, now_epoch);
    if (overdue_index >= 0)
    {
        uint16_t overdue_days =
            calc_overdue_days(s_loan_records[overdue_index].due_epoch,
                              now_epoch);

        rule_result = make_result(LOAN_RESULT_READER_OVERDUE,
                                  s_book_table[book_index].book_id,
                                  reader_id,
                                  s_loan_records[overdue_index].owner_id,
                                  s_loan_records[overdue_index].borrow_tick,
                                  s_loan_records[overdue_index].borrow_epoch);
        rule_result.due_epoch = s_loan_records[overdue_index].due_epoch;
        rule_result.return_epoch = now_epoch;
        rule_result.overdue_days = overdue_days;
        rule_result.fine_x10 =
            (uint32_t)overdue_days * LOAN_FINE_X10_PER_DAY;
        return rule_result;
    }

    active_count = count_active_for_reader(reader_id);
    if (active_count >= max_count)
    {
        rule_result = make_result(LOAN_RESULT_QUOTA_EXCEEDED,
                                  s_book_table[book_index].book_id,
                                  reader_id,
                                  reader_id,
                                  0U,
                                  0U);
        return rule_result;
    }

    for (slot_index = 0U; slot_index < LOAN_MAX_RECORDS; slot_index++)
    {
        if (s_loan_records[slot_index].used == 0U)
        {
            s_loan_records[slot_index].used = 1U;
            (void)memcpy(s_loan_records[slot_index].book_uid, uid, LOAN_UID_LEN);
            s_loan_records[slot_index].book_id = s_book_table[book_index].book_id;
            copy_id(s_loan_records[slot_index].owner_id,
                    sizeof(s_loan_records[slot_index].owner_id),
                    reader_id);
            s_loan_records[slot_index].borrow_tick = now_ms;
            s_loan_records[slot_index].borrow_epoch = now_epoch;
            s_loan_records[slot_index].due_epoch =
                calc_due_epoch_with_days(now_epoch, loan_days);
            s_loan_records[slot_index].last_contact_epoch = 0U;
            s_loan_records[slot_index].promised_return_epoch = 0U;
            s_loan_records[slot_index].next_followup_epoch = 0U;
            s_loan_records[slot_index].renew_count = 0U;
            s_loan_records[slot_index].followup_state = LOAN_FOLLOWUP_NONE;
            s_loan_records[slot_index].contact_count = 0U;
            remember_mutation(uid, now_ms);
            clear_renew_confirm();
            clear_reserve_confirm();

            {
                loan_result_t borrow_result =
                    make_result(LOAN_RESULT_BORROW_OK,
                                s_book_table[book_index].book_id,
                                reader_id,
                                reader_id,
                                now_ms,
                                now_epoch);
                borrow_result.due_epoch = s_loan_records[slot_index].due_epoch;
                borrow_result.renew_count = 0U;

                if ((holder_pickup != 0U) && (held_index >= 0))
                {
                    borrow_result.reservation_consumed = 1U;
                    borrow_result.reservation_status =
                        LOAN_RESERVE_STATUS_HELD;
                    borrow_result.hold_expire_epoch =
                        s_reserve_records[held_index].expire_epoch;
                    remove_reservation_at((uint8_t)held_index);
                }

                return borrow_result;
            }
        }
    }

    return make_result(LOAN_RESULT_STORE_FULL,
                       s_book_table[book_index].book_id,
                       reader_id,
                       "--",
                       0U,
                       0U);
}

loan_result_t loan_service_return_book(const uint8_t uid[LOAN_UID_LEN],
                                       uint32_t now_ms,
                                       uint32_t now_epoch)
{
    int32_t book_index;
    int32_t loan_index;
    uint32_t due_epoch;
    uint32_t debt_after;
    loan_result_t result;

    book_index = find_book_index(uid);
    if (book_index < 0)
    {
        return make_result(LOAN_RESULT_BOOK_NOT_FOUND, "--", 0, "--", 0U, 0U);
    }

    if (rf_guard_blocks(uid, now_ms) != 0U)
    {
        return make_result(LOAN_RESULT_RF_GUARD,
                           s_book_table[book_index].book_id,
                           0,
                           "--",
                           0U,
                           0U);
    }

    loan_index = find_loan_slot_by_uid(uid);
    if (loan_index < 0)
    {
        return make_result(LOAN_RESULT_NOT_LOANED,
                           s_book_table[book_index].book_id,
                           0,
                           "--",
                           0U,
                           0U);
    }

    due_epoch = s_loan_records[loan_index].due_epoch;
    if (due_epoch == 0U)
    {
        /* 兼容旧 RAM 数据：没有应还时间时按借书时间 +30 天补算。 */
        due_epoch = calc_due_epoch(s_loan_records[loan_index].borrow_epoch);
    }

    /* make_result 会把 owner 和借阅时间复制到返回值，必须在清空借阅槽位前构造。 */
    result = make_result(LOAN_RESULT_RETURN_OK,
                         s_book_table[book_index].book_id,
                         0,
                         s_loan_records[loan_index].owner_id,
                         s_loan_records[loan_index].borrow_tick,
                         s_loan_records[loan_index].borrow_epoch);
    result.due_epoch = due_epoch;
    result.return_epoch = now_epoch;
    result.overdue_days = calc_overdue_days(due_epoch, now_epoch);
    result.fine_x10 =
        (uint32_t)result.overdue_days * LOAN_FINE_X10_PER_DAY;

    debt_after = add_reader_fine(
        s_loan_records[loan_index].owner_id, result.fine_x10);
    result.debt_x10 = debt_after;

    s_loan_records[loan_index].used = 0U;
    s_loan_records[loan_index].book_id = 0;
    s_loan_records[loan_index].owner_id[0] = '\0';
    s_loan_records[loan_index].borrow_tick = 0U;
    s_loan_records[loan_index].borrow_epoch = 0U;
    s_loan_records[loan_index].due_epoch = 0U;
    s_loan_records[loan_index].last_contact_epoch = 0U;
    s_loan_records[loan_index].promised_return_epoch = 0U;
    s_loan_records[loan_index].next_followup_epoch = 0U;
    s_loan_records[loan_index].renew_count = 0U;
    s_loan_records[loan_index].followup_state = LOAN_FOLLOWUP_NONE;
    s_loan_records[loan_index].contact_count = 0U;
    (void)memset(s_loan_records[loan_index].book_uid, 0, LOAN_UID_LEN);
    remember_mutation(uid, now_ms);
    clear_renew_confirm();
    clear_reserve_confirm();

    {
        int32_t promoted_index = promote_next_reservation(uid, now_epoch);
        if (promoted_index >= 0)
        {
            copy_id(result.reserve_reader_id,
                    sizeof(result.reserve_reader_id),
                    s_reserve_records[promoted_index].reader_id);
            result.hold_epoch = s_reserve_records[promoted_index].hold_epoch;
            result.hold_expire_epoch =
                s_reserve_records[promoted_index].expire_epoch;
            result.reservation_status = LOAN_RESERVE_STATUS_HELD;
            result.queue_position = 1U;
        }
    }

    return result;
}

loan_result_t loan_service_request_renew(const uint8_t uid[LOAN_UID_LEN],
                                         const char *reader_id,
                                         uint32_t now_ms,
                                         uint32_t now_epoch)
{
    int32_t book_index;
    int32_t loan_index;
    int32_t overdue_index;
    int32_t reserve_index;
    uint8_t confirmed;
    uint32_t current_debt;
    uint32_t old_due_epoch;
    uint32_t extend_seconds;
    loan_result_t result;

    if ((uid == 0) || (reader_id == 0) || (reader_id[0] == '\0'))
    {
        return make_result(LOAN_RESULT_READER_REQUIRED,
                           "--", reader_id, "--", 0U, 0U);
    }

    book_index = find_book_index(uid);
    if (book_index < 0)
    {
        return make_result(LOAN_RESULT_BOOK_NOT_FOUND,
                           "--", reader_id, "--", 0U, 0U);
    }

    if (rf_guard_blocks(uid, now_ms) != 0U)
    {
        return make_result(LOAN_RESULT_RF_GUARD,
                           s_book_table[book_index].book_id,
                           reader_id,
                           "--",
                           0U,
                           0U);
    }

    {
        uint8_t book_state = effective_book_state(book_index);

        if ((book_state == LOAN_BOOK_STATE_LOST) ||
            (book_state == LOAN_BOOK_STATE_DAMAGED) ||
            (book_state == LOAN_BOOK_STATE_WITHDRAWN))
        {
            result = make_result(LOAN_RESULT_BOOK_STATE_BLOCKED,
                                 s_book_table[book_index].book_id,
                                 reader_id,
                                 "--",
                                 0U,
                                 now_epoch);
            result.new_book_state = book_state;
            return result;
        }
    }

    loan_index = find_loan_slot_by_uid(uid);
    if (loan_index < 0)
    {
        return make_result(LOAN_RESULT_NOT_LOANED,
                           s_book_table[book_index].book_id,
                           reader_id,
                           "--",
                           0U,
                           0U);
    }

    if (strncmp(s_loan_records[loan_index].owner_id,
                reader_id,
                LOAN_READER_ID_LEN) != 0)
    {
        loan_result_t owner_result =
            make_result(LOAN_RESULT_ALREADY_LOANED,
                        s_book_table[book_index].book_id,
                        reader_id,
                        s_loan_records[loan_index].owner_id,
                        s_loan_records[loan_index].borrow_tick,
                        s_loan_records[loan_index].borrow_epoch);
        owner_result.due_epoch = s_loan_records[loan_index].due_epoch;
        owner_result.renew_count = s_loan_records[loan_index].renew_count;
        return owner_result;
    }

    confirmed = renew_confirm_matches(uid, reader_id, now_ms);

    current_debt = loan_service_get_debt(reader_id);
    if (current_debt > LOAN_DEBT_BLOCK_X10)
    {
        clear_renew_confirm();
        result = make_result(LOAN_RESULT_RENEW_DEBT,
                             s_book_table[book_index].book_id,
                             reader_id,
                             reader_id,
                             s_loan_records[loan_index].borrow_tick,
                             s_loan_records[loan_index].borrow_epoch);
        result.due_epoch = s_loan_records[loan_index].due_epoch;
        result.renew_count = s_loan_records[loan_index].renew_count;
        result.debt_x10 = current_debt;
        return result;
    }

    overdue_index = find_reader_overdue(reader_id, now_epoch);
    if (overdue_index >= 0)
    {
        uint16_t overdue_days =
            calc_overdue_days(s_loan_records[overdue_index].due_epoch,
                              now_epoch);

        clear_renew_confirm();
        result = make_result(LOAN_RESULT_RENEW_OVERDUE,
                             s_book_table[book_index].book_id,
                             reader_id,
                             s_loan_records[overdue_index].owner_id,
                             s_loan_records[overdue_index].borrow_tick,
                             s_loan_records[overdue_index].borrow_epoch);
        result.due_epoch = s_loan_records[overdue_index].due_epoch;
        result.return_epoch = now_epoch;
        result.overdue_days = overdue_days;
        result.fine_x10 =
            (uint32_t)overdue_days * LOAN_FINE_X10_PER_DAY;
        result.renew_count = s_loan_records[loan_index].renew_count;
        return result;
    }

    reserve_index = find_book_reserve_index(uid, LOAN_RESERVE_STATUS_QUEUED);
    if ((reserve_index >= 0) &&
        (!reader_id_equal(s_reserve_records[reserve_index].reader_id,
                          reader_id)))
    {
        clear_renew_confirm();
        result = make_result(LOAN_RESULT_RENEW_RESERVED,
                             s_book_table[book_index].book_id,
                             reader_id,
                             s_loan_records[loan_index].owner_id,
                             s_loan_records[loan_index].borrow_tick,
                             s_loan_records[loan_index].borrow_epoch);
        result.due_epoch = s_loan_records[loan_index].due_epoch;
        result.renew_count = s_loan_records[loan_index].renew_count;
        copy_id(result.reserve_reader_id,
                sizeof(result.reserve_reader_id),
                s_reserve_records[reserve_index].reader_id);
        return result;
    }

    if (s_loan_records[loan_index].renew_count >= LOAN_RENEW_MAX_COUNT)
    {
        clear_renew_confirm();
        result = make_result(LOAN_RESULT_RENEW_LIMIT,
                             s_book_table[book_index].book_id,
                             reader_id,
                             reader_id,
                             s_loan_records[loan_index].borrow_tick,
                             s_loan_records[loan_index].borrow_epoch);
        result.due_epoch = s_loan_records[loan_index].due_epoch;
        result.renew_count = s_loan_records[loan_index].renew_count;
        return result;
    }

    if (confirmed == 0U)
    {
        arm_renew_confirm(uid, reader_id, now_ms);
        result = make_result(LOAN_RESULT_RENEW_CONFIRM_REQUIRED,
                             s_book_table[book_index].book_id,
                             reader_id,
                             reader_id,
                             s_loan_records[loan_index].borrow_tick,
                             s_loan_records[loan_index].borrow_epoch);
        result.due_epoch = s_loan_records[loan_index].due_epoch;
        result.renew_count = s_loan_records[loan_index].renew_count;
        return result;
    }

    old_due_epoch = s_loan_records[loan_index].due_epoch;
    if (old_due_epoch == 0U)
    {
        old_due_epoch =
            calc_due_epoch(s_loan_records[loan_index].borrow_epoch);
    }

    extend_seconds =
        (uint32_t)LOAN_RENEW_EXTEND_DAYS * LOAN_SECONDS_PER_DAY;
    if (old_due_epoch > (UINT32_MAX - extend_seconds))
    {
        s_loan_records[loan_index].due_epoch = UINT32_MAX;
    }
    else
    {
        s_loan_records[loan_index].due_epoch =
            old_due_epoch + extend_seconds;
    }

    s_loan_records[loan_index].renew_count++;
    remember_mutation(uid, now_ms);
    clear_renew_confirm();
    clear_reserve_confirm();

    result = make_result(LOAN_RESULT_RENEW_OK,
                         s_book_table[book_index].book_id,
                         reader_id,
                         reader_id,
                         s_loan_records[loan_index].borrow_tick,
                         s_loan_records[loan_index].borrow_epoch);
    result.previous_due_epoch = old_due_epoch;
    result.due_epoch = s_loan_records[loan_index].due_epoch;
    result.renew_count = s_loan_records[loan_index].renew_count;
    return result;
}

loan_result_t loan_service_request_reserve(const uint8_t uid[LOAN_UID_LEN],
                                           const char *reader_id,
                                           uint32_t now_ms,
                                           uint32_t now_epoch)
{
    int32_t book_index;
    int32_t loan_index;
    int32_t overdue_index;
    int32_t existing_index;
    int32_t free_index;
    uint8_t confirmed;
    uint8_t queue_position;
    uint32_t current_debt;
    loan_result_t result;

    if ((uid == 0) || (reader_id == 0) || (reader_id[0] == '\0'))
    {
        return make_result(LOAN_RESULT_READER_REQUIRED,
                           "--", reader_id, "--", 0U, 0U);
    }

    book_index = find_book_index(uid);
    if (book_index < 0)
    {
        return make_result(LOAN_RESULT_BOOK_NOT_FOUND,
                           "--", reader_id, "--", 0U, 0U);
    }

    if (rf_guard_blocks(uid, now_ms) != 0U)
    {
        return make_result(LOAN_RESULT_RF_GUARD,
                           s_book_table[book_index].book_id,
                           reader_id,
                           "--",
                           0U,
                           0U);
    }

    {
        uint8_t book_state = effective_book_state(book_index);

        if ((book_state == LOAN_BOOK_STATE_LOST) ||
            (book_state == LOAN_BOOK_STATE_DAMAGED) ||
            (book_state == LOAN_BOOK_STATE_WITHDRAWN))
        {
            result = make_result(LOAN_RESULT_BOOK_STATE_BLOCKED,
                                 s_book_table[book_index].book_id,
                                 reader_id,
                                 "--",
                                 0U,
                                 now_epoch);
            result.new_book_state = book_state;
            return result;
        }
    }

    loan_index = find_loan_slot_by_uid(uid);
    if (loan_index < 0)
    {
        return make_result(LOAN_RESULT_NOT_LOANED,
                           s_book_table[book_index].book_id,
                           reader_id,
                           "--",
                           0U,
                           0U);
    }

    if (reader_id_equal(s_loan_records[loan_index].owner_id, reader_id) != 0U)
    {
        result = make_result(LOAN_RESULT_ALREADY_LOANED,
                             s_book_table[book_index].book_id,
                             reader_id,
                             s_loan_records[loan_index].owner_id,
                             s_loan_records[loan_index].borrow_tick,
                             s_loan_records[loan_index].borrow_epoch);
        result.due_epoch = s_loan_records[loan_index].due_epoch;
        return result;
    }

    current_debt = loan_service_get_debt(reader_id);
    if (current_debt > LOAN_DEBT_BLOCK_X10)
    {
        clear_reserve_confirm();
        result = make_result(LOAN_RESULT_READER_DEBT,
                             s_book_table[book_index].book_id,
                             reader_id,
                             reader_id,
                             0U,
                             0U);
        result.debt_x10 = current_debt;
        return result;
    }

    overdue_index = find_reader_overdue(reader_id, now_epoch);
    if (overdue_index >= 0)
    {
        uint16_t overdue_days =
            calc_overdue_days(s_loan_records[overdue_index].due_epoch,
                              now_epoch);

        clear_reserve_confirm();
        result = make_result(LOAN_RESULT_READER_OVERDUE,
                             s_book_table[book_index].book_id,
                             reader_id,
                             s_loan_records[overdue_index].owner_id,
                             s_loan_records[overdue_index].borrow_tick,
                             s_loan_records[overdue_index].borrow_epoch);
        result.due_epoch = s_loan_records[overdue_index].due_epoch;
        result.return_epoch = now_epoch;
        result.overdue_days = overdue_days;
        result.fine_x10 =
            (uint32_t)overdue_days * LOAN_FINE_X10_PER_DAY;
        return result;
    }

    existing_index = find_reserve_index(uid, reader_id, 0U);
    if (existing_index >= 0)
    {
        result = make_result(
            (s_reserve_records[existing_index].status ==
             LOAN_RESERVE_STATUS_HELD)
                ? LOAN_RESULT_RESERVE_HELD
                : LOAN_RESULT_RESERVE_DUPLICATE,
            s_book_table[book_index].book_id,
            reader_id,
            s_loan_records[loan_index].owner_id,
            0U,
            now_epoch);
        result.reservation_status =
            s_reserve_records[existing_index].status;
        result.reserve_request_epoch =
            s_reserve_records[existing_index].request_epoch;
        result.hold_epoch = s_reserve_records[existing_index].hold_epoch;
        result.hold_expire_epoch =
            s_reserve_records[existing_index].expire_epoch;
        if (s_reserve_records[existing_index].status ==
            LOAN_RESERVE_STATUS_QUEUED)
        {
            result.queue_position = count_queued_reservations(uid);
        }
        else
        {
            result.queue_position = 1U;
        }
        return result;
    }

    confirmed = reserve_confirm_matches(uid, reader_id, now_ms);
    if (confirmed == 0U)
    {
        arm_reserve_confirm(uid, reader_id, now_ms);
        result = make_result(LOAN_RESULT_RESERVE_CONFIRM_REQUIRED,
                             s_book_table[book_index].book_id,
                             reader_id,
                             s_loan_records[loan_index].owner_id,
                             0U,
                             now_epoch);
        result.queue_position =
            (uint8_t)(count_queued_reservations(uid) + 1U);
        return result;
    }

    free_index = find_free_reserve_index();
    if (free_index < 0)
    {
        clear_reserve_confirm();
        return make_result(LOAN_RESULT_RESERVE_DENIED,
                           s_book_table[book_index].book_id,
                           reader_id,
                           s_loan_records[loan_index].owner_id,
                           0U,
                           now_epoch);
    }

    queue_position = (uint8_t)(count_queued_reservations(uid) + 1U);
    (void)memset(&s_reserve_records[free_index], 0,
                 sizeof(s_reserve_records[free_index]));
    s_reserve_records[free_index].used = 1U;
    (void)memcpy(s_reserve_records[free_index].book_uid,
                 uid,
                 LOAN_UID_LEN);
    copy_id(s_reserve_records[free_index].book_id,
            sizeof(s_reserve_records[free_index].book_id),
            s_book_table[book_index].book_id);
    copy_id(s_reserve_records[free_index].reader_id,
            sizeof(s_reserve_records[free_index].reader_id),
            reader_id);
    s_reserve_records[free_index].status = LOAN_RESERVE_STATUS_QUEUED;
    s_reserve_records[free_index].request_epoch = now_epoch;
    s_reserve_records[free_index].hold_epoch = 0U;
    s_reserve_records[free_index].expire_epoch = 0U;

    remember_mutation(uid, now_ms);
    clear_reserve_confirm();

    result = make_result(LOAN_RESULT_RESERVE_QUEUED,
                         s_book_table[book_index].book_id,
                         reader_id,
                         s_loan_records[loan_index].owner_id,
                         0U,
                         now_epoch);
    result.reservation_status = LOAN_RESERVE_STATUS_QUEUED;
    result.reserve_request_epoch = now_epoch;
    result.queue_position = queue_position;
    return result;
}

uint8_t loan_service_export_records(loan_persist_record_t *output,
                                    uint8_t max_count)
{
    uint8_t source_index;
    uint8_t output_count = 0U;

    if ((output == 0) || (max_count == 0U))
    {
        return 0U;
    }

    for (source_index = 0U;
         (source_index < LOAN_MAX_RECORDS) && (output_count < max_count);
         source_index++)
    {
        if (s_loan_records[source_index].used == 0U)
        {
            continue;
        }

        (void)memset(&output[output_count], 0, sizeof(output[output_count]));
        output[output_count].used = 1U;
        (void)memcpy(output[output_count].book_uid,
                     s_loan_records[source_index].book_uid,
                     LOAN_UID_LEN);
        copy_id(output[output_count].book_id,
                sizeof(output[output_count].book_id),
                s_loan_records[source_index].book_id);
        copy_id(output[output_count].owner_id,
                sizeof(output[output_count].owner_id),
                s_loan_records[source_index].owner_id);
        output[output_count].borrow_tick =
            s_loan_records[source_index].borrow_tick;
        output[output_count].borrow_epoch =
            s_loan_records[source_index].borrow_epoch;
        output[output_count].due_epoch =
            s_loan_records[source_index].due_epoch;
        output[output_count].last_contact_epoch =
            s_loan_records[source_index].last_contact_epoch;
        output[output_count].promised_return_epoch =
            s_loan_records[source_index].promised_return_epoch;
        output[output_count].next_followup_epoch =
            s_loan_records[source_index].next_followup_epoch;
        output[output_count].renew_count =
            s_loan_records[source_index].renew_count;
        output[output_count].followup_state =
            s_loan_records[source_index].followup_state;
        output[output_count].contact_count =
            s_loan_records[source_index].contact_count;
        output_count++;
    }

    return output_count;
}

void loan_service_import_records(const loan_persist_record_t *input,
                                 uint8_t count)
{
    uint8_t input_index;

    loan_service_init();

    if ((input == 0) || (count == 0U))
    {
        return;
    }

    for (input_index = 0U;
         (input_index < count) && (input_index < LOAN_MAX_RECORDS);
         input_index++)
    {
        int32_t book_index;

        if ((input[input_index].used == 0U) ||
            (input[input_index].owner_id[0] == '\0'))
        {
            continue;
        }

        book_index = find_book_index(input[input_index].book_uid);
        if (book_index < 0)
        {
            continue;
        }

        s_loan_records[input_index].used = 1U;
        (void)memcpy(s_loan_records[input_index].book_uid,
                      input[input_index].book_uid,
                      LOAN_UID_LEN);
        s_loan_records[input_index].book_id = s_book_table[book_index].book_id;
        copy_id(s_loan_records[input_index].owner_id,
                sizeof(s_loan_records[input_index].owner_id),
                input[input_index].owner_id);
        s_loan_records[input_index].borrow_tick =
            input[input_index].borrow_tick;
        s_loan_records[input_index].borrow_epoch =
            input[input_index].borrow_epoch;
        s_loan_records[input_index].due_epoch =
            (input[input_index].due_epoch != 0U)
                ? input[input_index].due_epoch
                : calc_due_epoch(input[input_index].borrow_epoch);
        s_loan_records[input_index].last_contact_epoch =
            input[input_index].last_contact_epoch;
        s_loan_records[input_index].promised_return_epoch =
            input[input_index].promised_return_epoch;
        s_loan_records[input_index].next_followup_epoch =
            input[input_index].next_followup_epoch;
        s_loan_records[input_index].renew_count =
            (input[input_index].renew_count <= LOAN_RENEW_MAX_COUNT)
                ? input[input_index].renew_count
                : LOAN_RENEW_MAX_COUNT;
        s_loan_records[input_index].followup_state =
            (input[input_index].followup_state <= LOAN_FOLLOWUP_UNREACHABLE)
                ? input[input_index].followup_state
                : LOAN_FOLLOWUP_NONE;
        s_loan_records[input_index].contact_count =
            input[input_index].contact_count;
    }
}

uint8_t loan_service_collect_lost_suspects(uint32_t now_epoch,
                                           loan_lost_suspect_t *output,
                                           uint8_t max_count)
{
    uint8_t index;
    uint8_t count = 0U;

    if ((output == 0) || (max_count == 0U) || (now_epoch == 0U))
    {
        return 0U;
    }

    for (index = 0U;
         (index < LOAN_MAX_RECORDS) && (count < max_count);
         index++)
    {
        uint32_t due_epoch;
        uint16_t overdue_days;

        if (s_loan_records[index].used == 0U)
        {
            continue;
        }

        due_epoch = s_loan_records[index].due_epoch;
        if (due_epoch == 0U)
        {
            due_epoch = calc_due_epoch(s_loan_records[index].borrow_epoch);
        }

        overdue_days = calc_overdue_days(due_epoch, now_epoch);
        if (overdue_days < LOAN_LOST_SUSPECT_DAYS)
        {
            continue;
        }

        (void)memset(&output[count], 0, sizeof(output[count]));
        copy_id(output[count].book_id,
                LOAN_BOOK_ID_LEN,
                s_loan_records[index].book_id);
        copy_id(output[count].reader_id,
                LOAN_READER_ID_LEN,
                s_loan_records[index].owner_id);
        output[count].overdue_days = overdue_days;
        output[count].due_epoch = due_epoch;
        output[count].followup_state = s_loan_records[index].followup_state;
        output[count].contact_count = s_loan_records[index].contact_count;
        output[count].last_contact_epoch =
            s_loan_records[index].last_contact_epoch;
        output[count].promised_return_epoch =
            s_loan_records[index].promised_return_epoch;
        output[count].next_followup_epoch =
            s_loan_records[index].next_followup_epoch;
        count++;
    }

    return count;
}

loan_result_t loan_service_update_overdue_followup(const char *book_id,
                                                    uint8_t action,
                                                    uint16_t promise_days,
                                                    uint32_t now_epoch)
{
    int32_t book_index;
    int32_t loan_index;
    uint32_t due_epoch;
    uint16_t overdue_days;
    loan_result_t result;

    book_index = find_book_index_by_id(book_id);
    if (book_index < 0)
    {
        return make_result(LOAN_RESULT_BOOK_NOT_FOUND, "--", 0, "--", 0U,
                           now_epoch);
    }

    loan_index = find_active_loan_slot_by_book_id(book_id);
    if (loan_index < 0)
    {
        return make_result(LOAN_RESULT_NOT_LOANED,
                           s_book_table[book_index].book_id, 0, "--", 0U,
                           now_epoch);
    }

    due_epoch = s_loan_records[loan_index].due_epoch;
    if (due_epoch == 0U)
    {
        due_epoch = calc_due_epoch(s_loan_records[loan_index].borrow_epoch);
    }

    overdue_days = calc_overdue_days(due_epoch, now_epoch);
    if ((now_epoch == 0U) || (overdue_days == 0U))
    {
        result = make_result(LOAN_RESULT_FOLLOWUP_INVALID,
                             s_book_table[book_index].book_id,
                             s_loan_records[loan_index].owner_id,
                             s_loan_records[loan_index].owner_id,
                             s_loan_records[loan_index].borrow_tick,
                             now_epoch);
        result.due_epoch = due_epoch;
        result.overdue_days = overdue_days;
        return result;
    }

    if ((action == LOAN_FOLLOWUP_ACTION_REMIND) ||
        (action == LOAN_FOLLOWUP_ACTION_UNREACHABLE))
    {
        s_loan_records[loan_index].last_contact_epoch = now_epoch;
        s_loan_records[loan_index].promised_return_epoch = 0U;
        s_loan_records[loan_index].next_followup_epoch =
            calc_due_epoch_with_days(now_epoch,
                                     LOAN_FOLLOWUP_RECHECK_DAYS);
        s_loan_records[loan_index].followup_state =
            (action == LOAN_FOLLOWUP_ACTION_REMIND)
                ? LOAN_FOLLOWUP_REMINDING
                : LOAN_FOLLOWUP_UNREACHABLE;
    }
    else if (action == LOAN_FOLLOWUP_ACTION_PROMISE)
    {
        if ((promise_days != LOAN_FOLLOWUP_PROMISE_DAYS_3) &&
            (promise_days != LOAN_FOLLOWUP_PROMISE_DAYS_7) &&
            (promise_days != LOAN_FOLLOWUP_PROMISE_DAYS_15))
        {
            result = make_result(LOAN_RESULT_FOLLOWUP_INVALID,
                                 s_book_table[book_index].book_id,
                                 s_loan_records[loan_index].owner_id,
                                 s_loan_records[loan_index].owner_id,
                                 s_loan_records[loan_index].borrow_tick,
                                 now_epoch);
            result.due_epoch = due_epoch;
            result.overdue_days = overdue_days;
            return result;
        }

        s_loan_records[loan_index].last_contact_epoch = now_epoch;
        s_loan_records[loan_index].promised_return_epoch =
            calc_due_epoch_with_days(now_epoch, promise_days);
        s_loan_records[loan_index].next_followup_epoch =
            s_loan_records[loan_index].promised_return_epoch;
        s_loan_records[loan_index].followup_state = LOAN_FOLLOWUP_PROMISED;
    }
    else
    {
        result = make_result(LOAN_RESULT_FOLLOWUP_INVALID,
                             s_book_table[book_index].book_id,
                             s_loan_records[loan_index].owner_id,
                             s_loan_records[loan_index].owner_id,
                             s_loan_records[loan_index].borrow_tick,
                             now_epoch);
        result.due_epoch = due_epoch;
        result.overdue_days = overdue_days;
        return result;
    }

    if (s_loan_records[loan_index].contact_count < 0xFFU)
    {
        s_loan_records[loan_index].contact_count++;
    }

    result = make_result(LOAN_RESULT_FOLLOWUP_UPDATED,
                         s_book_table[book_index].book_id,
                         s_loan_records[loan_index].owner_id,
                         s_loan_records[loan_index].owner_id,
                         s_loan_records[loan_index].borrow_tick,
                         now_epoch);
    result.due_epoch = due_epoch;
    result.overdue_days = overdue_days;
    result.followup_state = s_loan_records[loan_index].followup_state;
    result.promised_return_epoch =
        s_loan_records[loan_index].promised_return_epoch;
    result.next_followup_epoch =
        s_loan_records[loan_index].next_followup_epoch;

    audit_append(now_epoch,
                 LOAN_AUDIT_FOLLOWUP,
                 action,
                 (uint8_t)result.code,
                 result.book_id,
                 result.reader_id,
                 0U,
                 s_loan_records[loan_index].contact_count);
    return result;
}

uint32_t loan_service_get_debt(const char *reader_id)
{
    int32_t debt_index = find_debt_index(reader_id);

    if (debt_index < 0)
    {
        return 0U;
    }

    return s_debt_records[debt_index].debt_x10;
}

uint8_t loan_service_clear_debt(const char *reader_id, uint32_t now_epoch)
{
    int32_t debt_index;
    uint32_t cleared_amount_x10 = 0U;

    if ((reader_id == 0) || (reader_id[0] == '\0'))
    {
        audit_append(now_epoch, LOAN_AUDIT_FINE_CLEAR, 0U, 0U,
                     "--", "--", 0U, 0U);
        return 0U;
    }

    debt_index = find_debt_index(reader_id);
    if (debt_index < 0)
    {
        audit_append(now_epoch, LOAN_AUDIT_FINE_CLEAR, 0U, 1U,
                     "--", reader_id, 0U, 0U);
        return 1U;
    }

    cleared_amount_x10 = s_debt_records[debt_index].debt_x10;
    (void)memset(&s_debt_records[debt_index], 0,
                 sizeof(s_debt_records[debt_index]));
    audit_append(now_epoch, LOAN_AUDIT_FINE_CLEAR, 0U, 1U,
                 "--", reader_id, cleared_amount_x10, 0U);
    return 1U;
}

uint8_t loan_service_export_debts(loan_debt_record_t *output,
                                  uint8_t max_count)
{
    uint8_t source_index;
    uint8_t output_count = 0U;

    if ((output == 0) || (max_count == 0U))
    {
        return 0U;
    }

    for (source_index = 0U;
         (source_index < LOAN_DEBT_MAX_READERS) &&
         (output_count < max_count);
         source_index++)
    {
        if (s_debt_records[source_index].used == 0U)
        {
            continue;
        }

        (void)memset(&output[output_count], 0, sizeof(output[output_count]));
        output[output_count].used = 1U;
        copy_id(output[output_count].reader_id,
                sizeof(output[output_count].reader_id),
                s_debt_records[source_index].reader_id);
        output[output_count].debt_x10 =
            s_debt_records[source_index].debt_x10;
        output_count++;
    }

    return output_count;
}

void loan_service_import_debts(const loan_debt_record_t *input,
                               uint8_t count)
{
    uint8_t input_index;

    (void)memset(s_debt_records, 0, sizeof(s_debt_records));

    if ((input == 0) || (count == 0U))
    {
        return;
    }

    for (input_index = 0U;
         (input_index < count) &&
         (input_index < LOAN_DEBT_MAX_READERS);
         input_index++)
    {
        if ((input[input_index].used == 0U) ||
            (input[input_index].reader_id[0] == '\0'))
        {
            continue;
        }

        s_debt_records[input_index].used = 1U;
        copy_id(s_debt_records[input_index].reader_id,
                sizeof(s_debt_records[input_index].reader_id),
                input[input_index].reader_id);
        s_debt_records[input_index].debt_x10 = input[input_index].debt_x10;
    }
}

uint8_t loan_service_cancel_reservation(const char *reader_id,
                                       const char *book_id,
                                       uint32_t now_epoch,
                                       uint8_t *canceled_status)
{
    int32_t book_index;
    uint8_t index;
    uint8_t book_uid[LOAN_UID_LEN];
    uint8_t removed_status;

    if ((reader_id == 0) || (book_id == 0) || (reader_id[0] == '\0') ||
        (book_id[0] == '\0'))
    {
        return 0U;
    }

    book_index = find_book_index_by_id(book_id);
    if (book_index < 0)
    {
        return 0U;
    }

    for (index = 0U; index < LOAN_RESERVE_MAX_ENTRIES; index++)
    {
        if ((s_reserve_records[index].used == 0U) ||
            (!uid_equal(s_reserve_records[index].book_uid,
                        s_book_table[book_index].uid)) ||
            (!reader_id_equal(s_reserve_records[index].reader_id,
                              reader_id)))
        {
            continue;
        }

        (void)memcpy(book_uid,
                     s_reserve_records[index].book_uid,
                     LOAN_UID_LEN);
        removed_status = s_reserve_records[index].status;

        remove_reservation_at(index);

        /* 取消当前 HELD 后，书已在馆，应立即让下一位排队者进入保留状态。 */
        if (removed_status == LOAN_RESERVE_STATUS_HELD)
        {
            (void)promote_next_reservation(book_uid, now_epoch);
        }

        if ((s_reserve_pending != 0U) &&
            uid_equal(s_reserve_uid, book_uid) &&
            reader_id_equal(s_reserve_reader_id, reader_id))
        {
            clear_reserve_confirm();
        }

        if (canceled_status != 0)
        {
            *canceled_status = removed_status;
        }

        return 1U;
    }

    return 0U;
}

loan_result_t loan_service_admin_change_book_state(const char *book_id,
                                                   uint8_t event,
                                                   uint32_t now_ms,
                                                   uint32_t now_epoch)
{
    int32_t book_index;
    int32_t status_index;
    int32_t loan_index;
    uint8_t old_state;
    uint8_t target_state = 0U;
    uint8_t close_loan = 0U;
    uint8_t charge_compensation = 0U;
    uint8_t cascade_reservations = 0U;
    uint8_t canceled_count = 0U;
    uint16_t price_x10;
    uint32_t due_epoch;
    uint16_t overdue_days;
    uint32_t fine_x10 = 0U;
    uint32_t compensation_x10 = 0U;
    uint32_t debt_after;
    loan_result_t result;
    uint32_t prior_payout_x10 = 0U;
    char prior_payout_reader[LOAN_READER_ID_LEN];
    uint8_t prior_payout_found = 0U;

    (void)strcpy(prior_payout_reader, "--");
    if ((book_id == 0) || (book_id[0] == '\0'))
    {
        return make_result(LOAN_RESULT_BOOK_NOT_FOUND, "--", 0, "--", 0U,
                           now_epoch);
    }

    book_index = find_book_index_by_id(book_id);
    if (book_index < 0)
    {
        return make_result(LOAN_RESULT_BOOK_NOT_FOUND, book_id, 0, "--", 0U,
                           now_epoch);
    }

    old_state = effective_book_state(book_index);
    price_x10 = s_book_table[book_index].price_x10;

    switch (event)
    {
    case LOAN_BOOK_EVENT_LOST:
        /* HELD（预约保留在架）视同在馆可登记遗失，并级联取消保留中的预约。 */
        if ((old_state != LOAN_BOOK_STATE_AVAILABLE) &&
            (old_state != LOAN_BOOK_STATE_BORROWED) &&
            (old_state != LOAN_BOOK_STATE_HELD))
        {
            target_state = 0U;
        }
        else
        {
            target_state = LOAN_BOOK_STATE_LOST;
            cascade_reservations = 1U;
            if (old_state == LOAN_BOOK_STATE_BORROWED)
            {
                close_loan = 1U;
                charge_compensation = 1U;
            }
        }
        break;

    case LOAN_BOOK_EVENT_DAMAGE:
        /* HELD 在架保留时发现破损：取消保留通知读者（reason=ITEM_DAMAGED），进入 DAMAGED。 */
        if ((old_state != LOAN_BOOK_STATE_AVAILABLE) &&
            (old_state != LOAN_BOOK_STATE_BORROWED) &&
            (old_state != LOAN_BOOK_STATE_HELD))
        {
            target_state = 0U;
        }
        else
        {
            /* 可修复破损不取消 QUEUED；特殊状态会阻止后续 HELD 自动晋升。 */
            target_state = LOAN_BOOK_STATE_DAMAGED;
            if (old_state == LOAN_BOOK_STATE_HELD)
            {
                cascade_reservations = 1U;
            }
        }
        break;

    case LOAN_BOOK_EVENT_DAMAGE_RETURN:
        if (old_state != LOAN_BOOK_STATE_BORROWED)
        {
            target_state = 0U;
        }
        else
        {
            target_state = LOAN_BOOK_STATE_DAMAGED;
            close_loan = 1U;
            charge_compensation = 1U;
        }
        break;

    case LOAN_BOOK_EVENT_REPAIR:
        target_state = (old_state == LOAN_BOOK_STATE_DAMAGED)
                           ? LOAN_BOOK_STATE_AVAILABLE
                           : 0U;
        break;

    case LOAN_BOOK_EVENT_SCRAP:
        if (old_state != LOAN_BOOK_STATE_DAMAGED)
        {
            target_state = 0U;
        }
        else
        {
            target_state = LOAN_BOOK_STATE_WITHDRAWN;
            cascade_reservations = 1U;
            loan_index = find_loan_slot_by_uid(s_book_table[book_index].uid);
            if (loan_index >= 0)
            {
                close_loan = 1U;
                charge_compensation = 1U;
            }
        }
        break;

    case LOAN_BOOK_EVENT_RELIST:
        target_state = (old_state == LOAN_BOOK_STATE_WITHDRAWN)
                           ? LOAN_BOOK_STATE_AVAILABLE
                           : 0U;
        break;

    case LOAN_BOOK_EVENT_FOUND:
        target_state = (old_state == LOAN_BOOK_STATE_LOST)
                           ? LOAN_BOOK_STATE_AVAILABLE
                           : 0U;
        if (target_state != 0U)
        {
            /* 找回不自动退款：从审计表里找这本书最近一次“已计费”的 LOST 记录作为赔偿标记。 */
            uint8_t ai;
            uint32_t best_seq = 0U;

            for (ai = 0U; ai < LOAN_AUDIT_MAX_ENTRIES; ai++)
            {
                if ((s_audit_records[ai].audit_type != LOAN_AUDIT_BOOK_EVENT) ||
                    (s_audit_records[ai].action_code != LOAN_BOOK_EVENT_LOST) ||
                    (s_audit_records[ai].amount_x10 == 0U))
                {
                    continue;
                }
                if (strncmp(s_audit_records[ai].book_id, book_id,
                            LOAN_AUDIT_BOOK_ID_LEN - 1U) != 0)
                {
                    continue;
                }
                if (s_audit_records[ai].seq >= best_seq)
                {
                    best_seq = s_audit_records[ai].seq;
                    prior_payout_x10 = s_audit_records[ai].amount_x10;
                    prior_payout_found = 1U;
                    copy_id(prior_payout_reader,
                            sizeof(prior_payout_reader),
                            s_audit_records[ai].reader_id);
                }
            }
        }
        break;

    default:
        target_state = 0U;
        break;
    }

    if (target_state == 0U)
    {
        result = make_result(LOAN_RESULT_BOOK_STATE_INVALID,
                             s_book_table[book_index].book_id, 0, "--", 0U,
                             now_epoch);
        result.old_book_state = old_state;
        result.new_book_state = old_state;
        audit_append(now_epoch, LOAN_AUDIT_BOOK_EVENT, event,
                     (uint8_t)result.code, result.book_id, "--", 0U,
                     old_state);
        return result;
    }

    /*
     * 异常结算：遗失/报废按演示书价赔偿，验损归还按书价 30% 赔偿；
     * 若已逾期，逾期费与赔偿分别累计。这里仍是校内演示挂账，不代表真实收款。
     */
    loan_index = find_loan_slot_by_uid(s_book_table[book_index].uid);
    if ((close_loan != 0U) && (loan_index >= 0))
    {
        due_epoch = s_loan_records[loan_index].due_epoch;
        if (due_epoch == 0U)
        {
            due_epoch = calc_due_epoch(s_loan_records[loan_index].borrow_epoch);
        }

        overdue_days = calc_overdue_days(due_epoch, now_epoch);
        fine_x10 = (uint32_t)overdue_days * LOAN_FINE_X10_PER_DAY;

        if (charge_compensation != 0U)
        {
            if (event == LOAN_BOOK_EVENT_DAMAGE_RETURN)
            {
                compensation_x10 =
                    ((uint32_t)price_x10 * LOAN_DAMAGE_REPAIR_RATIO_NUM) /
                    LOAN_DAMAGE_RATIO_DEN;
            }
            else
            {
                compensation_x10 = price_x10;
            }
        }

        debt_after = add_reader_fine(s_loan_records[loan_index].owner_id,
                                     fine_x10);
        if (compensation_x10 != 0U)
        {
            debt_after = add_reader_fine(s_loan_records[loan_index].owner_id,
                                         compensation_x10);
        }

        result = make_result(LOAN_RESULT_BOOK_STATE_CHANGED,
                             s_book_table[book_index].book_id,
                             0,
                             s_loan_records[loan_index].owner_id,
                             s_loan_records[loan_index].borrow_tick,
                             s_loan_records[loan_index].borrow_epoch);
        result.due_epoch = due_epoch;
        result.return_epoch = now_epoch;
        result.overdue_days = overdue_days;
        result.fine_x10 = fine_x10;
        result.compensation_x10 = compensation_x10;
        result.debt_x10 = debt_after;

        s_loan_records[loan_index].used = 0U;
        s_loan_records[loan_index].book_id = 0;
        s_loan_records[loan_index].owner_id[0] = '\0';
        s_loan_records[loan_index].borrow_tick = 0U;
        s_loan_records[loan_index].borrow_epoch = 0U;
        s_loan_records[loan_index].due_epoch = 0U;
        s_loan_records[loan_index].last_contact_epoch = 0U;
        s_loan_records[loan_index].promised_return_epoch = 0U;
        s_loan_records[loan_index].next_followup_epoch = 0U;
        s_loan_records[loan_index].renew_count = 0U;
        s_loan_records[loan_index].followup_state = LOAN_FOLLOWUP_NONE;
        s_loan_records[loan_index].contact_count = 0U;
        (void)memset(s_loan_records[loan_index].book_uid, 0, LOAN_UID_LEN);
        remember_mutation(s_book_table[book_index].uid, now_ms);
        clear_renew_confirm();
        clear_reserve_confirm();
    }
    else
    {
        result = make_result(LOAN_RESULT_BOOK_STATE_CHANGED,
                             s_book_table[book_index].book_id, 0, "--", 0U,
                             now_epoch);
        result.compensation_x10 = 0U;
    }

    if (cascade_reservations != 0U)
    {
        canceled_count =
            cancel_all_reservations_for_uid(s_book_table[book_index].uid);
        result.canceled_reservation_count = canceled_count;
    }

    status_index = find_book_status_index_by_uid(s_book_table[book_index].uid);
    if (status_index < 0)
    {
        uint8_t status_slot;

        for (status_slot = 0U;
             status_slot < LOAN_BOOK_STATUS_MAX_ENTRIES;
             status_slot++)
        {
            if (s_book_status_records[status_slot].used == 0U)
            {
                status_index = (int32_t)status_slot;
                break;
            }
        }
    }

    if (status_index < 0)
    {
        return make_result(LOAN_RESULT_STORE_FULL,
                           s_book_table[book_index].book_id, 0, "--", 0U,
                           now_epoch);
    }

    s_book_status_records[status_index].used = 1U;
    (void)memcpy(s_book_status_records[status_index].book_uid,
                 s_book_table[book_index].uid,
                 LOAN_UID_LEN);
    (void)strncpy(s_book_status_records[status_index].book_id,
                  s_book_table[book_index].book_id,
                  LOAN_BOOK_ID_LEN - 1U);
    s_book_status_records[status_index].book_id[LOAN_BOOK_ID_LEN - 1U] = '\0';
    s_book_status_records[status_index].state = target_state;
    s_book_status_records[status_index].last_event = event;
    s_book_status_records[status_index].update_epoch = now_epoch;

    result.old_book_state = old_state;
    result.new_book_state = target_state;

    if (event == LOAN_BOOK_EVENT_FOUND)
    {
        result.prior_payout_x10 = prior_payout_x10;
        result.recovery_mark = prior_payout_found;
        if (prior_payout_found != 0U)
        {
            copy_id(result.owner_id, sizeof(result.owner_id),
                    prior_payout_reader);
        }
    }

    /*
     * 找回留痕：amount_x10 记“原已挂账金额（待复核），不自动退款”，
     * extra=1 表示该书记录带有赔偿标记；其余事件 extra 仍为级联取消预约数。
     */
    audit_append(now_epoch,
                 LOAN_AUDIT_BOOK_EVENT,
                 event,
                 (uint8_t)result.code,
                 result.book_id,
                 (event == LOAN_BOOK_EVENT_FOUND) ? prior_payout_reader
                                                  : result.owner_id,
                 (event == LOAN_BOOK_EVENT_FOUND) ? prior_payout_x10
                                                  : (fine_x10 + compensation_x10),
                 (event == LOAN_BOOK_EVENT_FOUND) ? prior_payout_found
                                                  : canceled_count);
    return result;
}

uint8_t loan_service_export_book_status(loan_book_status_record_t *output,
                                        uint8_t max_count)
{
    uint8_t source_index;
    uint8_t output_count = 0U;

    if ((output == 0) || (max_count == 0U))
    {
        return 0U;
    }

    for (source_index = 0U;
         (source_index < LOAN_BOOK_STATUS_MAX_ENTRIES) &&
         (output_count < max_count);
         source_index++)
    {
        if (s_book_status_records[source_index].used == 0U)
        {
            continue;
        }

        (void)memset(&output[output_count], 0, sizeof(output[output_count]));
        output[output_count] = s_book_status_records[source_index];
        output_count++;
    }

    return output_count;
}

void loan_service_import_book_status(const loan_book_status_record_t *input,
                                     uint8_t count)
{
    uint8_t input_index;
    uint8_t output_index = 0U;

    (void)memset(s_book_status_records, 0, sizeof(s_book_status_records));

    if ((input == 0) || (count == 0U))
    {
        return;
    }

    for (input_index = 0U;
         (input_index < count) &&
         (input_index < LOAN_BOOK_STATUS_MAX_ENTRIES) &&
         (output_index < LOAN_BOOK_STATUS_MAX_ENTRIES);
         input_index++)
    {
        if (input[input_index].used == 0U)
        {
            continue;
        }

        s_book_status_records[output_index] = input[input_index];
        output_index++;
    }
}

uint8_t loan_service_export_reservations(loan_reserve_record_t *output,
                                         uint8_t max_count)
{
    uint8_t source_index;
    uint8_t output_count = 0U;

    if ((output == 0) || (max_count == 0U))
    {
        return 0U;
    }

    for (source_index = 0U;
         (source_index < LOAN_RESERVE_MAX_ENTRIES) &&
         (output_count < max_count);
         source_index++)
    {
        if (s_reserve_records[source_index].used == 0U)
        {
            continue;
        }

        (void)memset(&output[output_count], 0, sizeof(output[output_count]));
        output[output_count] = s_reserve_records[source_index];
        output_count++;
    }

    return output_count;
}

void loan_service_import_reservations(const loan_reserve_record_t *input,
                                      uint8_t count)
{
    uint8_t input_index;
    uint8_t output_index = 0U;

    (void)memset(s_reserve_records, 0, sizeof(s_reserve_records));

    if ((input == 0) || (count == 0U))
    {
        return;
    }

    for (input_index = 0U;
         (input_index < count) &&
         (input_index < LOAN_RESERVE_MAX_ENTRIES) &&
         (output_index < LOAN_RESERVE_MAX_ENTRIES);
         input_index++)
    {
        int32_t book_index;

        if ((input[input_index].used == 0U) ||
            (input[input_index].reader_id[0] == '\0'))
        {
            continue;
        }

        book_index = find_book_index(input[input_index].book_uid);
        if (book_index < 0)
        {
            continue;
        }

        if ((input[input_index].status != LOAN_RESERVE_STATUS_QUEUED) &&
            (input[input_index].status != LOAN_RESERVE_STATUS_HELD))
        {
            continue;
        }

        s_reserve_records[output_index] = input[input_index];
        s_reserve_records[output_index].used = 1U;
        copy_id(s_reserve_records[output_index].book_id,
                sizeof(s_reserve_records[output_index].book_id),
                s_book_table[book_index].book_id);
        output_index++;
    }
}

uint8_t loan_service_export_audits(loan_audit_record_t *output,
                                    uint8_t max_count)
{
    uint8_t output_count = 0U;
    uint8_t start_slot = 0U;
    uint8_t index;

    if ((output == 0) || (max_count == 0U))
    {
        return 0U;
    }

    if ((s_audit_count == LOAN_AUDIT_MAX_ENTRIES) &&
        (s_audit_next_seq > (uint32_t)LOAN_AUDIT_MAX_ENTRIES))
    {
        uint32_t oldest_seq = s_audit_next_seq -
                              (uint32_t)LOAN_AUDIT_MAX_ENTRIES;
        start_slot = (uint8_t)((oldest_seq - 1U) %
                               LOAN_AUDIT_MAX_ENTRIES);
    }

    for (index = 0U;
         (index < s_audit_count) && (output_count < max_count);
         index++)
    {
        uint8_t source_slot =
            (uint8_t)((start_slot + index) % LOAN_AUDIT_MAX_ENTRIES);

        (void)memset(&output[output_count], 0, sizeof(output[output_count]));
        output[output_count] = s_audit_records[source_slot];
        output_count++;
    }

    return output_count;
}

void loan_service_import_audits(const loan_audit_record_t *input,
                                 uint8_t count,
                                 uint32_t next_seq)
{
    uint8_t index;
    uint32_t max_seq = 0U;

    (void)memset(s_audit_records, 0, sizeof(s_audit_records));
    s_audit_count = 0U;
    s_audit_next_seq = 1U;

    if ((input == 0) || (count == 0U))
    {
        return;
    }

    if (count > LOAN_AUDIT_MAX_ENTRIES)
    {
        count = LOAN_AUDIT_MAX_ENTRIES;
    }

    for (index = 0U; index < count; index++)
    {
        s_audit_records[index] = input[index];
        if (s_audit_records[index].seq > max_seq)
        {
            max_seq = s_audit_records[index].seq;
        }
    }

    s_audit_count = count;
    s_audit_next_seq = max_seq + 1U;
    if ((next_seq > s_audit_next_seq) && (next_seq != 0U))
    {
        s_audit_next_seq = next_seq;
    }
}

void loan_service_record_audit_query(uint32_t now_epoch,
                                     uint8_t returned_count)
{
    audit_append(now_epoch,
                 LOAN_AUDIT_QUERY,
                 1U,
                 (uint8_t)LOAN_RESULT_AUDIT_QUERIED,
                 "AUDIT",
                 "--",
                 0U,
                 returned_count);
}

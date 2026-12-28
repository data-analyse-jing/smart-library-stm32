#ifndef __LOAN_SERVICE_H
#define __LOAN_SERVICE_H

#ifdef __cplusplus
extern "C" {
#endif

#include "main.h"

#define LOAN_UID_LEN 4U
#define LOAN_BOOK_ID_LEN 12U
#define LOAN_READER_ID_LEN 12U
#define LOAN_MAX_RECORDS 10U
#define LOAN_DEBT_MAX_READERS 8U
#define LOAN_RESERVE_MAX_ENTRIES 10U
#define LOAN_BOOK_STATUS_MAX_ENTRIES 8U
#define LOAN_AUDIT_MAX_ENTRIES 16U
#define LOAN_AUDIT_BOOK_ID_LEN 8U
#define LOAN_AUDIT_READER_ID_LEN 10U

#define LOAN_STUDENT_MAX_COUNT 5U
#define LOAN_STUDENT_LOAN_DAYS 30U
#define LOAN_TEACHER_MAX_COUNT 10U
#define LOAN_TEACHER_LOAN_DAYS 60U
#define LOAN_SECONDS_PER_DAY 86400U
#define LOAN_RENEW_MAX_COUNT 1U
#define LOAN_RENEW_EXTEND_DAYS 15U
#define LOAN_RENEW_CONFIRM_MS 30000U
#define LOAN_RESERVE_CONFIRM_MS 30000U
/* 任务书口径为保留 48 小时，即 2 个自然日对应的秒数；不能再乘 24。 */
#define LOAN_RESERVE_HOLD_SECONDS (2U * LOAN_SECONDS_PER_DAY)

typedef enum
{
    LOAN_READER_STUDENT = 0,
    LOAN_READER_TEACHER = 1
} loan_reader_type_t;
/* 滞纳金以“角”为整数单位保存：0.1 元/天 = 1 个 tenth-yuan。 */
#define LOAN_FINE_X10_PER_DAY 1U
/* 任务书口径为欠款“超过 5 元”拒绝借书；50 个 0.1 元等于 5.0 元，等于阈值不冻结。 */
#define LOAN_DEBT_BLOCK_X10 50U
/* 课程演示赔偿口径：遗失/报废按演示书价，可修复破损按书价 30%。 */
#define LOAN_DAMAGE_REPAIR_RATIO_NUM 30U
#define LOAN_DAMAGE_RATIO_DEN 100U
/* 逾期满 60 天只进入“疑似遗失”清单，不自动改状态。 */
#define LOAN_LOST_SUSPECT_DAYS 60U
/* 催还后默认 7 天再次跟进；承诺归还只允许板端/串口选择固定宽限期。 */
#define LOAN_FOLLOWUP_RECHECK_DAYS 7U
#define LOAN_FOLLOWUP_PROMISE_DAYS_3 3U
#define LOAN_FOLLOWUP_PROMISE_DAYS_7 7U
#define LOAN_FOLLOWUP_PROMISE_DAYS_15 15U

/*
 * 演示级借还结果。
 * borrow_tick 是 HAL 毫秒时间戳，仅用于 RF 去抖；borrow_epoch 是 RTC 本地秒时间戳。
 */
typedef enum
{
    LOAN_RESULT_NONE = 0,
    LOAN_RESULT_BORROW_OK,
    LOAN_RESULT_RETURN_OK,
    LOAN_RESULT_BOOK_NOT_FOUND,
    LOAN_RESULT_READER_REQUIRED,
    LOAN_RESULT_ALREADY_LOANED,
    LOAN_RESULT_NOT_LOANED,
    LOAN_RESULT_STORE_FULL,
    LOAN_RESULT_RF_GUARD,
    LOAN_RESULT_QUOTA_EXCEEDED,
    LOAN_RESULT_READER_OVERDUE,
    LOAN_RESULT_READER_DEBT,
    LOAN_RESULT_RENEW_CONFIRM_REQUIRED,
    LOAN_RESULT_RENEW_OK,
    LOAN_RESULT_RENEW_LIMIT,
    LOAN_RESULT_RENEW_OVERDUE,
    LOAN_RESULT_RENEW_DEBT,
    LOAN_RESULT_RENEW_RESERVED,
    LOAN_RESULT_RESERVE_CONFIRM_REQUIRED,
    LOAN_RESULT_RESERVE_QUEUED,
    LOAN_RESULT_RESERVE_DUPLICATE,
    LOAN_RESULT_RESERVE_HELD,
    LOAN_RESULT_RESERVE_DENIED,
    LOAN_RESULT_BOOK_STATE_CHANGED,
    LOAN_RESULT_BOOK_STATE_INVALID,
    LOAN_RESULT_BOOK_HAS_RESERVATION,
    LOAN_RESULT_BOOK_STATE_BLOCKED,
    LOAN_RESULT_FOLLOWUP_UPDATED,
    LOAN_RESULT_FOLLOWUP_INVALID,
    LOAN_RESULT_AUDIT_QUERIED
} loan_result_code_t;

typedef struct
{
    loan_result_code_t code;
    char book_id[LOAN_BOOK_ID_LEN];
    char reader_id[LOAN_READER_ID_LEN];
    char owner_id[LOAN_READER_ID_LEN];
    char reserve_reader_id[LOAN_READER_ID_LEN];
    uint32_t borrow_tick;
    uint32_t borrow_epoch;
    uint32_t due_epoch;
    uint32_t return_epoch;
    uint32_t previous_due_epoch;
    uint32_t reserve_request_epoch;
    uint32_t hold_epoch;
    uint32_t hold_expire_epoch;
    uint16_t overdue_days;
    uint8_t renew_count;
    uint8_t queue_position;
    uint8_t reservation_status;
    uint8_t reservation_consumed;
    uint32_t fine_x10;
    uint32_t compensation_x10;
    uint32_t debt_x10;
    /* FOUND（遗失后找回）：原遗失事件已计的赔偿+逾期费金额，不自动退款，标记待管理员复核。 */
    uint32_t prior_payout_x10;
    uint8_t recovery_mark;
    uint8_t old_book_state;
    uint8_t new_book_state;
    uint8_t canceled_reservation_count;
    uint8_t followup_state;
    uint32_t promised_return_epoch;
    uint32_t next_followup_epoch;
} loan_result_t;

/* 落盘记录使用定长字段，避免 RAM 结构体指针和对齐变化直接写入 Flash。 */
typedef struct
{
    uint8_t used;
    uint8_t book_uid[LOAN_UID_LEN];
    char book_id[LOAN_BOOK_ID_LEN];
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
} loan_persist_record_t;

typedef struct
{
    uint8_t used;
    char reader_id[LOAN_READER_ID_LEN];
    uint32_t debt_x10;
} loan_debt_record_t;

typedef enum
{
    LOAN_RESERVE_STATUS_QUEUED = 1,
    LOAN_RESERVE_STATUS_HELD = 2
} loan_reserve_status_t;

/* 预约按数组顺序形成 FIFO；QUEUED 为排队中，HELD 为还书后 48 小时取书保留。 */
typedef struct
{
    uint8_t used;
    uint8_t book_uid[LOAN_UID_LEN];
    char book_id[LOAN_BOOK_ID_LEN];
    char reader_id[LOAN_READER_ID_LEN];
    uint8_t status;
    uint32_t request_epoch;
    uint32_t hold_epoch;
    uint32_t expire_epoch;
} loan_reserve_record_t;

/* 逾期催还跟进状态：这是借阅跟进维度，不改变图书 BORROWED 物理状态。 */
typedef enum
{
    LOAN_FOLLOWUP_NONE = 0,
    LOAN_FOLLOWUP_REMINDING = 1,
    LOAN_FOLLOWUP_PROMISED = 2,
    LOAN_FOLLOWUP_UNREACHABLE = 3
} loan_followup_state_t;

/* 管理员催还动作。 */
typedef enum
{
    LOAN_FOLLOWUP_ACTION_REMIND = 1,
    LOAN_FOLLOWUP_ACTION_PROMISE = 2,
    LOAN_FOLLOWUP_ACTION_UNREACHABLE = 3
} loan_followup_action_t;

typedef struct
{
    char book_id[LOAN_BOOK_ID_LEN];
    char reader_id[LOAN_READER_ID_LEN];
    uint16_t overdue_days;
    uint32_t due_epoch;
    uint8_t followup_state;
    uint8_t contact_count;
    uint32_t last_contact_epoch;
    uint32_t promised_return_epoch;
    uint32_t next_followup_epoch;
} loan_lost_suspect_t;

/* FR-B07 六态：在馆/借出/预约保留由借阅与预约记录推导，特殊档案态显式落盘。 */
typedef enum
{
    LOAN_BOOK_STATE_AVAILABLE = 1,
    LOAN_BOOK_STATE_BORROWED = 2,
    LOAN_BOOK_STATE_HELD = 3,
    LOAN_BOOK_STATE_LOST = 4,
    LOAN_BOOK_STATE_DAMAGED = 5,
    LOAN_BOOK_STATE_WITHDRAWN = 6
} loan_book_state_t;

/* 管理员状态迁移事件，对应任务书附录 B 表 B-2。 */
typedef enum
{
    LOAN_BOOK_EVENT_LOST = 1,
    LOAN_BOOK_EVENT_DAMAGE = 2,
    LOAN_BOOK_EVENT_REPAIR = 3,
    LOAN_BOOK_EVENT_SCRAP = 4,
    LOAN_BOOK_EVENT_RELIST = 5,
    LOAN_BOOK_EVENT_FOUND = 6,
    LOAN_BOOK_EVENT_DAMAGE_RETURN = 7
} loan_book_admin_event_t;

/*
 * 每本特殊状态图书保留一条档案。修复/找回/重新上架后不删除该记录，
 * 只把 state 更新为 AVAILABLE 并保留最后一次事件和时间。
 */
typedef struct
{
    uint8_t used;
    uint8_t book_uid[LOAN_UID_LEN];
    char book_id[LOAN_BOOK_ID_LEN];
    uint8_t state;
    uint8_t last_event;
    uint32_t update_epoch;
} loan_book_status_record_t;

/*
 * 演示级审计事件。V10 只在业务层提供追加/导出，不提供修改和删除单条记录的 API。
 * 定长环形表只保留最近 LOAN_AUDIT_MAX_ENTRIES 条，不是物理 append-only 日志。
 */
typedef enum
{
    LOAN_AUDIT_FOLLOWUP = 1,
    LOAN_AUDIT_FINE_CLEAR = 2,
    LOAN_AUDIT_BOOK_EVENT = 3,
    LOAN_AUDIT_QUERY = 4
} loan_audit_type_t;

typedef struct
{
    uint32_t seq;
    uint32_t epoch;
    uint32_t amount_x10;
    char book_id[LOAN_AUDIT_BOOK_ID_LEN];
    char reader_id[LOAN_AUDIT_READER_ID_LEN];
    uint8_t audit_type;
    uint8_t action_code;
    uint8_t result_code;
    uint8_t extra;
} loan_audit_record_t;

void loan_service_init(void);

uint8_t loan_service_is_book_uid(const uint8_t uid[LOAN_UID_LEN]);
uint8_t loan_service_get_known_book_count(void);
const char *loan_service_get_known_book_id(uint8_t index);

/* 读者会话存在时调用：尝试把图书借给该读者。 */
loan_result_t loan_service_borrow(const uint8_t uid[LOAN_UID_LEN],
                                 const char *reader_id,
                                 uint8_t reader_type,
                                 uint32_t now_ms,
                                 uint32_t now_epoch);

/* 无读者会话时调用：按任务书“还书不需刷读者卡”的口径直接归还。 */
loan_result_t loan_service_return_book(const uint8_t uid[LOAN_UID_LEN],
                                       uint32_t now_ms,
                                       uint32_t now_epoch);

/* 读者会话内对本人已借图书发起续借；第一次调用要求二次刷卡确认。 */
loan_result_t loan_service_request_renew(const uint8_t uid[LOAN_UID_LEN],
                                         const char *reader_id,
                                         uint32_t now_ms,
                                         uint32_t now_epoch);

/* 对他人已借图书发起预约；第一次调用只建立 30 秒确认窗口。 */
loan_result_t loan_service_request_reserve(const uint8_t uid[LOAN_UID_LEN],
                                           const char *reader_id,
                                           uint32_t now_ms,
                                           uint32_t now_epoch);

/* 懒处理超时 HELD 并提升下一位；返回本次发生状态变化的预约数量。 */
uint8_t loan_service_refresh_reservations(uint32_t now_epoch);

/*
 * 按读者号和图书编号取消一条 QUEUED/HELD 预约。
 * 返回 1 表示找到并删除；canceled_status 可空，输出被删除记录的原状态。
 * 删除 HELD 后若存在下一位 QUEUED，会立即将其提升为 HELD。
 */
uint8_t loan_service_cancel_reservation(const char *reader_id,
                                       const char *book_id,
                                       uint32_t now_epoch,
                                       uint8_t *canceled_status);

/* 查询图书当前有效六态；UID/书号不存在返回 0。 */
uint8_t loan_service_get_book_state_by_uid(const uint8_t uid[LOAN_UID_LEN],
                                           uint8_t *state);
uint8_t loan_service_get_book_state_by_id(const char *book_id,
                                          uint8_t *state);

/*
 * 管理员登记遗失/破损/修复/报废/重新上架/赔偿找回。
 * 借出状态登记遗失时按还书相同口径结算逾期罚金并释放借阅槽位；
 * 若该书仍有预约队列，为避免状态与预约不一致，要求先取消预约。
 */
loan_result_t loan_service_admin_change_book_state(const char *book_id,
                                                   uint8_t event,
                                                   uint32_t now_ms,
                                                   uint32_t now_epoch);

uint16_t loan_service_get_book_price_x10(const char *book_id);

uint8_t loan_service_collect_lost_suspects(uint32_t now_epoch,
                                           loan_lost_suspect_t *output,
                                           uint8_t max_count);

/*
 * 管理员对逾期借阅记录做催还跟进。
 * action 取 REMIND/PROMISE/UNREACHABLE；promise_days 仅 PROMISE 使用，
 * 只接受 3/7/15 天。该操作不关闭借阅、不改变欠款，也不停止逾期费。
 */
loan_result_t loan_service_update_overdue_followup(const char *book_id,
                                                    uint8_t action,
                                                    uint16_t promise_days,
                                                    uint32_t now_epoch);

/* 最近一次遗失/报废级联取消的预约读者，供应用层逐条打印通知。 */
uint8_t loan_service_get_last_cancel_count(void);
const char *loan_service_get_last_cancel_reader(uint8_t index);
uint8_t loan_service_get_last_cancel_status(uint8_t index);

uint8_t loan_service_export_book_status(loan_book_status_record_t *output,
                                        uint8_t max_count);

void loan_service_import_book_status(const loan_book_status_record_t *input,
                                     uint8_t count);

uint8_t loan_service_export_records(loan_persist_record_t *output,
                                    uint8_t max_count);

void loan_service_import_records(const loan_persist_record_t *input,
                                 uint8_t count);

uint32_t loan_service_get_debt(const char *reader_id);

/* 演示/管理员清零：只用于课程演示恢复测试状态，不代表真实收款或减免流水。 */
uint8_t loan_service_clear_debt(const char *reader_id, uint32_t now_epoch);

uint8_t loan_service_export_debts(loan_debt_record_t *output,
                                  uint8_t max_count);

void loan_service_import_debts(const loan_debt_record_t *input,
                               uint8_t count);

uint8_t loan_service_export_reservations(loan_reserve_record_t *output,
                                         uint8_t max_count);

void loan_service_import_reservations(const loan_reserve_record_t *input,
                                      uint8_t count);

uint8_t loan_service_export_audits(loan_audit_record_t *output,
                                    uint8_t max_count);

void loan_service_import_audits(const loan_audit_record_t *input,
                                 uint8_t count,
                                 uint32_t next_seq);

void loan_service_record_audit_query(uint32_t now_epoch,
                                     uint8_t returned_count);

#ifdef __cplusplus
}
#endif

#endif /* __LOAN_SERVICE_H */

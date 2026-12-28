#ifndef __LOAN_STORAGE_H
#define __LOAN_STORAGE_H

#ifdef __cplusplus
extern "C" {
#endif

#include "main.h"
#include "loan_service.h"

/*
 * 内部 Flash 双页冗余存储。
 * 这是课程演示级 A/B 版本方案，不是完整 WAL：擦写瞬间掉电仍可能丢失当前页，
 * 但另一页保留上一完整版本；尚未实现借阅、图书状态、额度三表原子事务。
 */
uint8_t loan_storage_load(loan_persist_record_t *records,
                          uint8_t max_count,
                          uint32_t *sequence);

uint8_t loan_storage_load_with_debts(loan_persist_record_t *records,
                                     uint8_t max_count,
                                     loan_debt_record_t *debts,
                                     uint8_t max_debt_count,
                                     uint32_t *sequence,
                                     uint8_t *debt_count);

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
                              uint8_t *book_status_count);

/* 在 main 完成各业务表 import 后调用，避免 import_records() 的全量初始化清空审计。 */
uint8_t loan_storage_replay_audits(void);

/*
 * 读 A/B 双页健康状态（写中断检测）：
 * a_state/b_state：0=擦除空页，1=校验通过，2=内容损坏（疑似擦写中途掉电）；
 * fallback_used：1=有一页损坏、已自动回退到另一页的上一份完整版本；
 * source_page：0=A 页，1=B 页，2=无有效页。返回值 1=加载到有效数据。
 */
uint8_t loan_storage_get_health(uint8_t *a_state,
                                uint8_t *b_state,
                                uint8_t *fallback_used,
                                uint8_t *source_page);

uint8_t loan_storage_save(const loan_persist_record_t *records,
                          uint8_t count);

/* 调试用：打印当前有效页地址与原始密文前 48 字节（验证存储已加密）。 */
void loan_storage_dump_raw(void);

uint8_t loan_storage_save_with_debts(const loan_persist_record_t *records,
                                     uint8_t count,
                                     const loan_debt_record_t *debts,
                                     uint8_t debt_count);

uint8_t loan_storage_save_all(const loan_persist_record_t *records,
                              uint8_t count,
                              const loan_debt_record_t *debts,
                              uint8_t debt_count,
                              const loan_reserve_record_t *reservations,
                              uint8_t reserve_count,
                              const loan_book_status_record_t *book_statuses,
                              uint8_t book_status_count);

#ifdef __cplusplus
}
#endif

#endif /* __LOAN_STORAGE_H */
